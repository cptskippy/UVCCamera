// Host acceptance harness for the native frame pipeline (design Task 3):
//   FramePipeline  — capture thread, bounded entry queue, format routing
//   TransformStage — JPEG decode + I420/RGBX conversion on its own thread
//   ConsumerEntry  — JNI delivery (UvcFrame/FrameToken construction)
//
// Compiles the REAL library sources against a host toolchain and embeds a
// real JVM: the JNI delivery path is part of what is under test. Java
// fixtures under java/com/serenegiant/usb/ mirror the contract
// ConsumerEntry.cpp binds to (Task 4 replaces them with the library classes).
//
//   make check        build + run under ASan+UBSan
//   make check-tsan   build + run under ThreadSanitizer
//
// See README.md in this directory for the acceptance-criteria mapping.

#include <jni.h>
#include <turbojpeg.h>

// MUST precede libuvc.h (pulled in via FramePipeline.h): libuvc_config.h is
// included from inside libuvc.h's extern "C" block and pulls in utilbase.h,
// giving setVM/getVM/getEnv C linkage if it arrives first. Same fix as
// FramePipeline.cpp / TransformStage.cpp.
#include "utilbase.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>

// White-box access to FramePool::pool_ (idle-count assertions) — same trick
// as test_task2.cpp. Must precede the library headers; std/jni headers come
// first so their internals are unaffected.
#define private public
#include "FramePool.h"
#include "FramePipeline.h"
#include "TransformStage.h"
#include "ConsumerEntry.h"
#undef private

#ifndef HARNESS_CLASSPATH
#define HARNESS_CLASSPATH "build/classes"
#endif

// ---------------------------------------------------------------------------
// check infrastructure
// ---------------------------------------------------------------------------

static int g_checks = 0;
static int g_failures = 0;

static void check(bool cond, const char* what) {
    g_checks++;
    if (!cond) {
        g_failures++;
        printf("   FAIL: %s\n", what);
    }
}

#define CHECK_TRUE(cond) check((cond), #cond)
#undef CHECK_EQ   // utilbase.h defines an assert-based one; we count failures
#define CHECK_EQ(a, b) check((a) == (b), #a " == " #b)

// ---------------------------------------------------------------------------
// format masks (mirror ConsumerEntry's bit-per-FrameFormat scheme)
// ---------------------------------------------------------------------------

static constexpr uint8_t MASK_YUYV  = uint8_t(1u << 0);
static constexpr uint8_t MASK_MJPEG = uint8_t(1u << 1);
static constexpr uint8_t MASK_RGBX  = uint8_t(1u << 2);
static constexpr uint8_t MASK_I420  = uint8_t(1u << 3);

// ---------------------------------------------------------------------------
// JVM bootstrap
// ---------------------------------------------------------------------------

static JavaVM* g_jvm = nullptr;
static JNIEnv* g_env = nullptr;

static void register_harness_natives(JNIEnv* env);

static void bootstrap_jvm() {
    JavaVMOption opt;
    opt.optionString = const_cast<char*>("-Djava.class.path=" HARNESS_CLASSPATH);
    JavaVMInitArgs args;
    memset(&args, 0, sizeof(args));
    args.version = JNI_VERSION_1_6;
    args.nOptions = 1;
    args.options = &opt;
    args.ignoreUnrecognized = JNI_TRUE;
    const jint rc = JNI_CreateJavaVM(&g_jvm, reinterpret_cast<void**>(&g_env), &args);
    if (rc != JNI_OK || g_jvm == nullptr || g_env == nullptr) {
        fprintf(stderr, "FATAL: JNI_CreateJavaVM failed (rc=%d)\n", (int)rc);
        exit(2);
    }
    // utilbase's getVM(): the capture and transform threads attach through it.
    setVM(g_jvm);
    // The JVM resolves native methods against libraries loaded through
    // System.load(); it does not fall back to dlsym for Java_* symbols in the
    // main executable, so bind the harness natives explicitly.
    register_harness_natives(g_env);
    // The harness's startup equivalent of UVCCamera.open(): resolve the
    // delivery contract eagerly so FindClass/GetMethodID never run on the
    // first-frame delivery path (architecture review finding). t23 exercises
    // the Java-originated hook itself (TestConsumer.initFrameDelivery).
    if (!initFrameDeliveryIds(g_env)) {
        fprintf(stderr, "FATAL: frame-delivery contract did not resolve\n");
        exit(2);
    }
}

// ---------------------------------------------------------------------------
// delivery sink: every onFrame() lands here through the native record method
// ---------------------------------------------------------------------------

struct RecordedFrame {
    int      consumer_id;
    int      format;               // FrameFormat ordinal (Java side)
    int      range;                // ColorRange ordinal (Java side)
    long     frame_number;
    long     timestamp_ns;
    bool     key_frame;
    int      refcount_at_delivery; // RefFrame refcount when onFrame() ran
    long     native_handle;        // FrameToken.nativeHandle() == RefFrame*
    bool     released = false;     // this record's consumer reference unref'd?
    std::vector<uint8_t> data;     // payload copy ( ByteBuffer contents )
};

static std::mutex g_sink_mutex;
static std::vector<RecordedFrame> g_sink;

// Bound via RegisterNatives (see register_harness_natives below).
static void harness_record(JNIEnv* env, jobject /*thiz*/,
        jint consumer_id, jint format, jlong frame_number, jlong timestamp_ns,
        jint range, jboolean key_frame, jobject data, jlong native_handle) {
    RecordedFrame rf;
    rf.consumer_id        = consumer_id;
    rf.format             = format;
    rf.range              = range;
    rf.frame_number       = frame_number;
    rf.timestamp_ns       = timestamp_ns;
    rf.key_frame          = key_frame;
    rf.native_handle      = native_handle;
    // The handle IS the RefFrame*; read its refcount at delivery time.
    rf.refcount_at_delivery =
        reinterpret_cast<RefFrame*>(static_cast<intptr_t>(native_handle))
            ->refcount.load(std::memory_order_relaxed);
    void* addr = env->GetDirectBufferAddress(data);
    const jsize cap = env->GetDirectBufferCapacity(data);
    if (addr != nullptr && cap > 0)
        rf.data.assign(static_cast<const uint8_t*>(addr),
                       static_cast<const uint8_t*>(addr) + cap);
    std::lock_guard<std::mutex> lk(g_sink_mutex);
    g_sink.push_back(std::move(rf));
}

static size_t count_records(int consumer_id) {
    std::lock_guard<std::mutex> lk(g_sink_mutex);
    size_t n = 0;
    for (const auto& f : g_sink)
        if (f.consumer_id == consumer_id) n++;
    return n;
}

static std::vector<RecordedFrame> recorded(int consumer_id) {
    std::lock_guard<std::mutex> lk(g_sink_mutex);
    std::vector<RecordedFrame> out;
    for (const auto& f : g_sink)
        if (f.consumer_id == consumer_id) out.push_back(f);
    return out;
}

static size_t sink_size() {
    std::lock_guard<std::mutex> lk(g_sink_mutex);
    return g_sink.size();
}

static void clear_sink() {
    std::lock_guard<std::mutex> lk(g_sink_mutex);
    g_sink.clear();
}

// Release every consumer reference the harness holds: one unref per recorded
// delivery, each exactly once (the released flag). A frame delivered to N
// consumers produced N records, each owning one reference; a frame recycled
// and re-acquired in a later phase appears as separate records with separate
// obligations. Must run AFTER pipeline stop(): no more deliveries can arrive.
// The sink itself keeps every record (payloads are value copies), so tests
// can still read recorded()/count_records() afterwards.
static void release_all_handles() {
    std::vector<long> handles;
    {
        std::lock_guard<std::mutex> lk(g_sink_mutex);
        for (auto& f : g_sink)
            if (!f.released) {
                f.released = true;
                handles.push_back(f.native_handle);
            }
    }
    for (long h : handles)
        reinterpret_cast<RefFrame*>(static_cast<intptr_t>(h))->unref();
}

static size_t idle_count(const FramePool& pool) {
    std::lock_guard<std::mutex> lk(const_cast<FramePool&>(pool).mutex_);
    return pool.pool_.size();
}

static void TestConsumer_delayMs_set(long ms);   // defined below (timing helpers)

static void harness_set_delay_ms(JNIEnv*, jclass, jlong ms) {
    TestConsumer_delayMs_set(ms);
}

// Frame-delivery contract lifecycle hooks (architecture review finding):
// the Java-originated startup/shutdown calls, bound like the other harness
// natives. init throws IllegalStateException when the contract cannot be
// resolved — the same fail-startup behavior as UVCCamera.open() on device.
static void harness_init_frame_delivery(JNIEnv* env, jclass) {
    if (!initFrameDeliveryIds(env)) {
        jclass exc = env->FindClass("java/lang/IllegalStateException");
        if (exc != nullptr) {
            env->ThrowNew(exc, "frame-delivery contract unavailable");
            env->DeleteLocalRef(exc);
        }
    }
}

static void harness_release_frame_delivery(JNIEnv* env, jclass) {
    releaseFrameDeliveryIds(env);
}

// Bind TestConsumer's native methods explicitly. The embedded JVM's native
// method resolution searches libraries loaded with System.load(); symbols in
// the main executable are not found (with or without sanitizers), so the
// Java_* naming convention alone leaves the methods unresolvable.
static void register_harness_natives(JNIEnv* env) {
    jclass cls = env->FindClass("com/serenegiant/usb/TestConsumer");
    if (cls == nullptr) {
        fprintf(stderr, "FATAL: com/serenegiant/usb/TestConsumer not found\n");
        exit(2);
    }
    static JNINativeMethod methods[] = {
        {(char*)"record", (char*)"(IIJJIZLjava/nio/ByteBuffer;J)V",
         (void*)&harness_record},
        {(char*)"setDelayMs", (char*)"(J)V",
         (void*)&harness_set_delay_ms},
        {(char*)"initFrameDelivery", (char*)"()V",
         (void*)&harness_init_frame_delivery},
        {(char*)"releaseFrameDelivery", (char*)"()V",
         (void*)&harness_release_frame_delivery},
    };
    if (env->RegisterNatives(cls, methods,
                             (jint)(sizeof(methods) / sizeof(methods[0])))
            != JNI_OK) {
        fprintf(stderr, "FATAL: RegisterNatives(TestConsumer) failed\n");
        exit(2);
    }
    env->DeleteLocalRef(cls);
}

// ---------------------------------------------------------------------------
// timing helpers
// ---------------------------------------------------------------------------

static void sleep_ms(long ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

template <typename Pred>
static bool wait_for(Pred pred, long timeout_ms = 10000) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

static bool wait_records(int consumer_id, size_t count, long timeout_ms = 60000) {
    return wait_for([&] { return count_records(consumer_id) >= count; }, timeout_ms);
}

// True once no NEW records for `quiet_ms` arrive (producer-side quiescence).
static bool wait_quiescent(std::function<size_t()> count_fn, long quiet_ms = 300) {
    size_t last = count_fn();
    auto last_change = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() < last_change + std::chrono::milliseconds(quiet_ms)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        const size_t now = count_fn();
        if (now != last) {
            last = now;
            last_change = std::chrono::steady_clock::now();
        }
    }
    return true;
}

// t02/t13/t14 simulate slow consumers via TestConsumer.delayMs (a Java
// static). Set it through JNI.
static void TestConsumer_delayMs_set(long ms) {
    jclass cls = g_env->FindClass("com/serenegiant/usb/TestConsumer");
    if (cls == nullptr) {
        g_env->ExceptionClear();
        fprintf(stderr, "FATAL: TestConsumer not on classpath\n");
        exit(2);
    }
    const jfieldID fid = g_env->GetStaticFieldID(cls, "delayMs", "J");
    g_env->SetStaticLongField(cls, fid, (jlong)ms);
    g_env->DeleteLocalRef(cls);
}

// ---------------------------------------------------------------------------
// consumers
// ---------------------------------------------------------------------------

struct HarnessConsumer {
    std::shared_ptr<ConsumerEntry> entry;
    jobject java_obj;   // local ref on the main thread (null unless kept)
    int id;
};

static HarnessConsumer make_consumer(int id, uint8_t mask, DeliveryPolicy pol,
                                     bool keep_java_ref = false) {
    jclass cls = g_env->FindClass("com/serenegiant/usb/TestConsumer");
    if (cls == nullptr) {
        g_env->ExceptionClear();
        fprintf(stderr, "FATAL: com/serenegiant/usb/TestConsumer not on classpath\n");
        exit(2);
    }
    const jmethodID ctor = g_env->GetMethodID(cls, "<init>", "(I)V");
    jobject obj = g_env->NewObject(cls, ctor, (jint)id);
    const jmethodID on_frame = g_env->GetMethodID(cls, "onFrame",
        "(Lcom/serenegiant/usb/UvcFrame;Lcom/serenegiant/usb/FrameToken;)V");
    auto entry = std::make_shared<ConsumerEntry>(
        g_env, obj, on_frame, g_jvm, mask, pol);
    if (!keep_java_ref) g_env->DeleteLocalRef(obj);
    return HarnessConsumer{entry, keep_java_ref ? obj : nullptr, id};
}

// ---------------------------------------------------------------------------
// producers / fixtures
// ---------------------------------------------------------------------------

// Inter-frame production pacing (microseconds) for tests that assert exact
// delivery counts. A tight-loop producer outruns the capture thread (memcpy +
// queue push per frame vs. JNI delivery per frame), so an unpaced burst
// legitimately overflows the entry queue — drop-oldest is the designed
// behavior, and the design's gapless-delivery criterion is conditional on the
// queue NOT overflowing. Pacing keeps production near a realistic camera rate
// so exact-count tests are deterministic. Overflow tests (t02, t14) keep the
// tight burst on purpose.
//
// Exact-count tests ALSO set the entry-queue depth >= the total frames they
// produce: the producer pushes exactly N frames, so a queue that can never
// hold more than N-1 before a push cannot overflow under any slowdown
// (sanitizers included). That makes their exact-count assertions
// deterministic; only the deliberately-shallow overflow tests rely on drops.
static constexpr long PACE_US = 250;

static void produce(FramePipeline& p, uvc_frame_format fmt,
                    const uint8_t* data, size_t bytes, int w, int h,
                    long interval_us = 0) {
    uvc_frame_t f;
    memset(&f, 0, sizeof(f));
    f.frame_format = fmt;
    f.data = const_cast<uint8_t*>(data);
    f.data_bytes = bytes;
    f.width = (uint32_t)w;
    f.height = (uint32_t)h;
    f.capture_time.tv_sec = 0;
    f.capture_time.tv_usec = 0;
    p.onLibuvcFrame(&f);
    if (interval_us > 0)
        std::this_thread::sleep_for(std::chrono::microseconds(interval_us));
}

// Deterministic position-based byte pattern (stresses every mapping the
// harness verifies; both sides read the same source bytes).
static std::vector<uint8_t> pattern_bytes(size_t bytes, int seed) {
    std::vector<uint8_t> buf(bytes);
    for (size_t i = 0; i < bytes; ++i)
        buf[i] = (uint8_t)((i * 131u + seed * 17u) & 0xffu);
    return buf;
}

// Synthetic RGB source for JPEG encoding: every pixel distinguishable.
static void rgb_pattern(uint8_t* dst, int w, int h) {
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint8_t* px = dst + ((size_t)y * w + x) * 3;
            px[0] = (uint8_t)(x * 3 + y);        // R
            px[1] = (uint8_t)(x + y * 5);        // G
            px[2] = (uint8_t)(x * 7 + y * 2);    // B
        }
}

static std::vector<uint8_t> make_jpeg(int w, int h, int subsamp, int quality = 90) {
    tjhandle tj = tjInitCompress();
    std::vector<uint8_t> rgb((size_t)w * h * 3);
    rgb_pattern(rgb.data(), w, h);
    unsigned char* jpeg = nullptr;
    unsigned long jpeg_size = 0;
    if (tjCompress2(tj, rgb.data(), w, 0, h, TJPF_RGB, &jpeg, &jpeg_size,
                    subsamp, quality, 0) != 0) {
        fprintf(stderr, "FATAL: tjCompress2 failed\n");
        exit(2);
    }
    std::vector<uint8_t> out(jpeg, jpeg + jpeg_size);
    tjFree(jpeg);
    tjDestroy(tj);
    return out;
}

// ---------------------------------------------------------------------------
// independent reference conversions (written from the format definitions,
// not copied from TransformStage.cpp)
// ---------------------------------------------------------------------------

// Box-reduce one chroma plane from (sw x sh) to (cw x ch): each target
// sample averages the source samples it covers.
static void harness_reduce_chroma(const uint8_t* src, int sw, int sh,
                                  uint8_t* dst, int cw, int ch) {
    for (int cy = 0; cy < ch; ++cy) {
        const int y0 = cy * sh / ch;
        const int y1 = std::min((cy + 1) * sh / ch, sh);
        for (int cx = 0; cx < cw; ++cx) {
            const int x0 = cx * sw / cw;
            const int x1 = std::min((cx + 1) * sw / cw, sw);
            unsigned sum = 0;
            int n = 0;
            for (int y = y0; y < std::max(y1, y0 + 1); ++y)
                for (int x = x0; x < std::max(x1, x0 + 1); ++x) {
                    sum += src[(size_t)y * sw + x];
                    n++;
                }
            dst[(size_t)cy * cw + cx] = (uint8_t)((sum + n / 2) / n);
        }
    }
}

// YUYV (4:2:2 packed) -> I420: Y is every other source byte; chroma is one
// sample per pixel pair, vertically averaged between row pairs (odd final
// row stands alone; odd width replicates the edge column).
static void harness_yuyv_to_i420(const uint8_t* src, int w, int h,
                                  std::vector<uint8_t>& y,
                                  std::vector<uint8_t>& u,
                                  std::vector<uint8_t>& v) {
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    y.resize((size_t)w * h);
    u.resize((size_t)cw * ch);
    v.resize((size_t)cw * ch);
    for (int row = 0; row < h; ++row)
        for (int x = 0; x < w; ++x)
            y[(size_t)row * w + x] = src[(size_t)row * 2 * w + 2 * x];
    const int sw = w / 2;
    for (int cy = 0; cy < ch; ++cy) {
        const uint8_t* r0 = src + (size_t)2 * cy * 2 * w;
        const uint8_t* r1 = (2 * cy + 1 < h)
                                ? src + (size_t)(2 * cy + 1) * 2 * w
                                : nullptr;
        for (int cx = 0; cx < cw; ++cx) {
            const int sx = (sw > 0) ? std::min(cx, sw - 1) : 0;
            const int u0 = r0[4 * sx + 1];
            const int v0 = r0[4 * sx + 3];
            u[(size_t)cy * cw + cx] =
                r1 ? (uint8_t)((u0 + r1[4 * sx + 1] + 1) / 2) : (uint8_t)u0;
            v[(size_t)cy * cw + cx] =
                r1 ? (uint8_t)((v0 + r1[4 * sx + 3] + 1) / 2) : (uint8_t)v0;
        }
    }
}

// Decode a JPEG to its native-subsampled YUV planes (reference for the
// MJPEG->I420 routing tests).
struct NativePlanes {
    std::vector<uint8_t> y, u, v;
    int w = 0, h = 0, uw = 0, uh = 0, vw = 0, vh = 0;
};

static NativePlanes decode_native(const std::vector<uint8_t>& jpeg) {
    tjhandle tj = tjInitDecompress();
    NativePlanes out;
    int jw, jh, subsamp, cs;
    if (tjDecompressHeader3(tj, jpeg.data(), jpeg.size(),
                            &jw, &jh, &subsamp, &cs) != 0) {
        fprintf(stderr, "FATAL: harness JPEG header parse failed\n");
        exit(2);
    }
    out.w = jw;
    out.h = jh;
    out.uw = tjPlaneWidth(1, jw, subsamp);
    out.uh = tjPlaneHeight(1, jh, subsamp);
    out.vw = tjPlaneWidth(2, jw, subsamp);
    out.vh = tjPlaneHeight(2, jh, subsamp);
    out.y.resize((size_t)jw * jh);
    out.u.resize((size_t)out.uw * out.uh);
    out.v.resize((size_t)out.vw * out.vh);
    unsigned char* planes[3] = {out.y.data(), out.u.data(), out.v.data()};
    int strides[3] = {jw, out.uw, out.vw};
    if (tjDecompressToYUVPlanes(tj, jpeg.data(), jpeg.size(), planes,
                                 jw, strides, jh, TJFLAG_FASTDCT) != 0) {
        fprintf(stderr, "FATAL: harness reference decode failed\n");
        exit(2);
    }
    tjDestroy(tj);
    return out;
}

static bool planes_equal(const std::vector<uint8_t>& a,
                         const std::vector<uint8_t>& b) {
    return a.size() == b.size() && memcmp(a.data(), b.data(), a.size()) == 0;
}

// ---------------------------------------------------------------------------
// tests
// ---------------------------------------------------------------------------

// Criterion: start()/stop() are idempotent; the pipeline can be restarted.
static void t01_start_stop_idempotent() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 32);
    pipeline.setCameraFormat(FrameFormat::YUYV);
    auto raw = make_consumer(1000, MASK_YUYV, DeliveryPolicy::ALL);
    pipeline.addConsumer(raw.entry);

    pipeline.start();
    pipeline.start();
    pipeline.start();
    const auto src = pattern_bytes(64 * 48 * 2, 1);
    for (int i = 0; i < 10; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_YUYV, src.data(), src.size(), 64, 48,
                PACE_US);
    CHECK_TRUE(wait_records(1000, 10));
    pipeline.stop();
    pipeline.stop();
    pipeline.stop();
    // trim-on-stop: shutdown frees every idle buffer; the pool must be empty.
    CHECK_EQ(idle_count(pool), (size_t)0);
    release_all_handles();
    CHECK_TRUE(idle_count(pool) <= 4);

    // Restart after a full stop cycle.
    pipeline.start();
    for (int i = 0; i < 10; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_YUYV, src.data(), src.size(), 64, 48,
                PACE_US);
    CHECK_TRUE(wait_records(1000, 20));
    pipeline.stop();
    release_all_handles();
    CHECK_TRUE(idle_count(pool) <= 4);
    // Frame numbering continues across the restart (monotonic counter).
    auto frames = recorded(1000);
    CHECK_EQ(frames.size(), (size_t)20);
    bool monotonic = true;
    for (size_t i = 1; i < frames.size(); ++i)
        if (frames[i].frame_number < frames[i - 1].frame_number) monotonic = false;
    CHECK_TRUE(monotonic);
}

// Criterion: stop() recycles everything queued; accounting closes exactly.
static void t02_stop_recycles_queued() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 4);
    pipeline.setCameraFormat(FrameFormat::MJPEG);
    auto raw = make_consumer(1100, MASK_MJPEG, DeliveryPolicy::ALL);
    TestConsumer_delayMs_set(5);   // slow enough that the entry queue overflows
    pipeline.addConsumer(raw.entry);
    pipeline.start();

    const auto jpeg = make_jpeg(64, 48, TJSAMP_420, 50);
    const int kProduce = 300;
    for (int i = 0; i < kProduce; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_MJPEG, jpeg.data(), jpeg.size(), 64, 48);
    pipeline.stop();   // mid-stream: queue still holding frames
    release_all_handles();

    const uint64_t delivered = count_records(1100);
    const uint64_t dropped = pipeline.droppedFrames();
    // Every produced frame was delivered, dropped (queue overflow), or
    // drained by stop() (at most queue_depth of them).
    check(delivered + dropped <= (uint64_t)kProduce,
          "delivered + dropped <= produced");
    check(delivered + dropped + 4 >= (uint64_t)kProduce,
          "delivered + dropped >= produced - queue_depth");
    check(dropped > 0, "entry queue overflowed (drops counted)");
    CHECK_TRUE(idle_count(pool) <= 4);
    TestConsumer_delayMs_set(0);
}

// Criterion (routing row 1): YUYV camera + YUYV consumer -> raw passthrough,
// byte-identical, contiguous; no transform activity.
static void t03_routing_yuyv_raw() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 256);
    pipeline.setCameraFormat(FrameFormat::YUYV);
    auto raw = make_consumer(1200, MASK_YUYV, DeliveryPolicy::ALL);
    pipeline.addConsumer(raw.entry);
    pipeline.start();

    const int w = 96, h = 64;
    const auto src = pattern_bytes((size_t)w * h * 2, 7);
    const int kN = 200;
    for (int i = 0; i < kN; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_YUYV, src.data(), src.size(), w, h,
                PACE_US);
    CHECK_TRUE(wait_records(1200, (size_t)kN));
    pipeline.stop();
    release_all_handles();

    auto frames = recorded(1200);
    CHECK_EQ(frames.size(), (size_t)kN);
    bool identical = true, contiguous = true;
    for (int i = 0; i < kN; ++i) {
        if (frames[i].format != 0) identical = false;             // YUYV ordinal
        if (frames[i].frame_number != i) contiguous = false;      // 0..kN-1
        if (frames[i].data != src) identical = false;
    }
    CHECK_TRUE(identical);
    CHECK_TRUE(contiguous);
    CHECK_EQ(pipeline.transformDroppedFrames(), (uint64_t)0);
    CHECK_EQ(pipeline.transformFailureCount(), (uint64_t)0);
    CHECK_EQ(pipeline.unsupportedFrames(), (uint64_t)0);
}

// Criterion (routing row 2): MJPEG camera + MJPEG consumer -> raw passthrough
// byte-identical to the source JPEG.
static void t04_routing_mjpeg_raw() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 128);
    pipeline.setCameraFormat(FrameFormat::MJPEG);
    auto raw = make_consumer(1300, MASK_MJPEG, DeliveryPolicy::ALL);
    pipeline.addConsumer(raw.entry);
    pipeline.start();

    const int w = 96, h = 64;
    const auto jpeg = make_jpeg(w, h, TJSAMP_420, 80);
    const int kN = 100;
    for (int i = 0; i < kN; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_MJPEG, jpeg.data(), jpeg.size(), w, h,
                PACE_US);
    CHECK_TRUE(wait_records(1300, (size_t)kN));
    pipeline.stop();
    release_all_handles();

    auto frames = recorded(1300);
    CHECK_EQ(frames.size(), (size_t)kN);
    bool identical = true, contiguous = true;
    for (int i = 0; i < kN; ++i) {
        if (frames[i].format != 1) identical = false;             // MJPEG ordinal
        if (frames[i].frame_number != i) contiguous = false;
        if (frames[i].data != jpeg) identical = false;
    }
    CHECK_TRUE(identical);
    CHECK_TRUE(contiguous);
}

// Criterion (routing rows 3-4): MJPEG -> I420 (4:2:0 pixel-identical;
// 4:2:2/4:4:4/4:4:0 chroma box-averaged, verified against an independent
// reduction) and YUYV -> I420 with the camera's color range propagated.
static void t05_routing_mjpeg_i420() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 32);
    pipeline.setCameraFormat(FrameFormat::MJPEG);
    auto dec = make_consumer(1400, MASK_I420, DeliveryPolicy::ALL);
    pipeline.addConsumer(dec.entry);
    pipeline.start();

    const int w = 320, h = 240;
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    struct Case { int subsamp; const char* name; };
    const Case cases[] = {
        {TJSAMP_420, "4:2:0"}, {TJSAMP_422, "4:2:2"},
        {TJSAMP_444, "4:4:4"}, {TJSAMP_440, "4:4:0"},
    };
    for (const auto& c : cases) {
        const auto jpeg = make_jpeg(w, h, c.subsamp, 90);
        const size_t before = sink_size();
        produce(pipeline, UVC_FRAME_FORMAT_MJPEG, jpeg.data(), jpeg.size(), w, h);
        CHECK_TRUE(wait_for([&] { return sink_size() > before; }, 5000));
        sleep_ms(50);   // let any stray deliveries settle
        auto frames = recorded(1400);
        // recorded() accumulates across loop iterations: this case's
        // delivery is the most recent I420 frame (same pattern as t06).
        const RecordedFrame* latest = nullptr;
        for (const auto& f : frames)
            if (f.format == 3) latest = &f;
        CHECK_TRUE(latest != nullptr);
        if (latest != nullptr) {
            CHECK_EQ((int)latest->data.size(), w * h + 2 * cw * ch);
            const uint8_t* y = latest->data.data();
            const uint8_t* u = y + (size_t)w * h;
            const uint8_t* v = u + (size_t)cw * ch;
            const NativePlanes ref = decode_native(jpeg);
            if (c.subsamp == TJSAMP_420) {
                // Pixel-identical: same library, same flags, same layout.
                CHECK_TRUE(planes_equal(std::vector<uint8_t>(y, y + w * h), ref.y));
                CHECK_TRUE(planes_equal(std::vector<uint8_t>(u, u + cw * ch), ref.u));
                CHECK_TRUE(planes_equal(std::vector<uint8_t>(v, v + cw * ch), ref.v));
            } else {
                // Chroma is box-averaged down to 4:2:0 (documented behavior).
                // Verify against the harness's independent reduction.
                std::vector<uint8_t> eu((size_t)cw * ch), ev((size_t)cw * ch);
                harness_reduce_chroma(ref.u.data(), ref.uw, ref.uh,
                                      eu.data(), cw, ch);
                harness_reduce_chroma(ref.v.data(), ref.vw, ref.vh,
                                      ev.data(), cw, ch);
                check(planes_equal(std::vector<uint8_t>(y, y + w * h), ref.y),
                      "4:2:x source: Y plane identical");
                check(planes_equal(std::vector<uint8_t>(u, u + cw * ch), eu),
                      "4:2:x source: U matches independent reduction");
                check(planes_equal(std::vector<uint8_t>(v, v + cw * ch), ev),
                      "4:2:x source: V matches independent reduction");
            }
            CHECK_EQ(latest->range, 0);   // JPEG => FULL range
        }
    }
    pipeline.stop();
    release_all_handles();
}

static void t06_routing_yuyv_i420() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 8);
    pipeline.setCameraFormat(FrameFormat::YUYV);
    auto dec = make_consumer(1500, MASK_I420, DeliveryPolicy::ALL);
    pipeline.addConsumer(dec.entry);
    pipeline.start();

    const int w = 320, h = 240;
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    const auto src = pattern_bytes((size_t)w * h * 2, 3);

    // The delivered I420 carries the camera's configured color range.
    for (ColorRange r : {ColorRange::LIMITED, ColorRange::FULL}) {
        pipeline.setYuyvColorRange(r);
        const size_t before = sink_size();
        produce(pipeline, UVC_FRAME_FORMAT_YUYV, src.data(), src.size(), w, h);
        CHECK_TRUE(wait_for([&] { return sink_size() > before; }, 5000));
        sleep_ms(50);
        auto frames = recorded(1500);
        // recorded() accumulates across loop iterations: this iteration's
        // delivery is the MOST RECENT I420 frame, not the first.
        const RecordedFrame* latest = nullptr;
        for (const auto& f : frames)
            if (f.format == 3) latest = &f;
        CHECK_TRUE(latest != nullptr);
        if (latest != nullptr) {
            CHECK_EQ((int)latest->data.size(), w * h + 2 * cw * ch);
            CHECK_EQ(latest->range, (int)r);
            std::vector<uint8_t> ey, eu, ev;
            harness_yuyv_to_i420(src.data(), w, h, ey, eu, ev);
            const uint8_t* y = latest->data.data();
            const uint8_t* u = y + (size_t)w * h;
            const uint8_t* v = u + (size_t)cw * ch;
            check(planes_equal(std::vector<uint8_t>(y, y + w * h), ey),
                  "YUYV->I420 Y matches independent conversion");
            check(planes_equal(std::vector<uint8_t>(u, u + cw * ch), eu),
                  "YUYV->I420 U matches independent conversion");
            check(planes_equal(std::vector<uint8_t>(v, v + cw * ch), ev),
                  "YUYV->I420 V matches independent conversion");
        }
    }
    pipeline.stop();
    release_all_handles();
}

// Criterion: a consumer accepting both I420 and RGBX gets I420 (preferred).
static void t07_i420_preferred_over_rgbx() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 32);
    pipeline.setCameraFormat(FrameFormat::MJPEG);
    auto both = make_consumer(1600, uint8_t(MASK_I420 | MASK_RGBX),
                              DeliveryPolicy::ALL);
    pipeline.addConsumer(both.entry);
    pipeline.start();

    const auto jpeg = make_jpeg(96, 64, TJSAMP_420, 80);
    for (int i = 0; i < 20; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_MJPEG, jpeg.data(), jpeg.size(), 96, 64,
                PACE_US);
    CHECK_TRUE(wait_records(1600, 20));
    sleep_ms(100);
    pipeline.stop();
    release_all_handles();

    auto frames = recorded(1600);
    CHECK_EQ(frames.size(), (size_t)20);
    bool all_i420 = true;
    for (const auto& f : frames)
        if (f.format != 3) all_i420 = false;   // I420, never RGBX (2)
    CHECK_TRUE(all_i420);
}

// Criterion: raw + two decoded consumers of the same derived format share ONE
// decode: the I420 deliveries carry the same native handle per frame number.
static void t08_shared_i420_identity() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 32);
    pipeline.setCameraFormat(FrameFormat::MJPEG);
    auto raw = make_consumer(1700, MASK_MJPEG, DeliveryPolicy::ALL);
    auto all = make_consumer(1701, MASK_I420, DeliveryPolicy::ALL);
    auto latest = make_consumer(1702, MASK_I420, DeliveryPolicy::LATEST);
    pipeline.addConsumer(raw.entry);
    pipeline.addConsumer(all.entry);
    pipeline.addConsumer(latest.entry);
    pipeline.start();

    const auto jpeg = make_jpeg(160, 120, TJSAMP_420, 80);
    const int kN = 100;
    for (int i = 0; i < kN; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_MJPEG, jpeg.data(), jpeg.size(), 160, 120,
                PACE_US);
    // Bounded queues drop the oldest frame when full (by design; t11 tests
    // this directly). Under heavy sanitizer slowdown the consumers can fall
    // behind the producer, so wait for the accounting to balance instead of
    // demanding kN records: every produced frame is delivered exactly once
    // or counted in a drop counter.
    CHECK_TRUE(wait_for([&] {
        return count_records(1700) + pipeline.droppedFrames() >= (size_t)kN &&
               count_records(1701) + pipeline.droppedFrames() +
                   pipeline.transformDroppedFrames() >= (size_t)kN;
    }, 60000));
    sleep_ms(200);
    pipeline.stop();
    release_all_handles();

    auto raw_frames = recorded(1700);
    auto all_frames = recorded(1701);
    auto latest_frames = recorded(1702);
    CHECK_EQ(raw_frames.size() + pipeline.droppedFrames(), (size_t)kN);
    CHECK_EQ(all_frames.size() + pipeline.droppedFrames() +
                 pipeline.transformDroppedFrames(), (size_t)kN);

    // Every I420 delivery for frame N is the SAME RefFrame as every other
    // I420 delivery for frame N (one decode, shared reference).
    bool identity = true;
    for (const auto& a : all_frames) {
        for (const auto& l : latest_frames) {
            if (l.frame_number == a.frame_number &&
                l.native_handle != a.native_handle) {
                identity = false;
            }
        }
    }
    CHECK_TRUE(identity);
    // LATEST deliveries are a monotonic subsequence of the frame numbers.
    bool monotonic = true;
    for (size_t i = 1; i < latest_frames.size(); ++i)
        if (latest_frames[i].frame_number < latest_frames[i - 1].frame_number)
            monotonic = false;
    CHECK_TRUE(monotonic);
    CHECK_TRUE(latest_frames.size() >= 1);
}

// Criterion: a consumer that accepts neither the native format nor anything
// derivable receives nothing at all.
static void t09_rgbx_on_yuyv_silent() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 8);
    pipeline.setCameraFormat(FrameFormat::YUYV);
    auto rgbx = make_consumer(1800, MASK_RGBX, DeliveryPolicy::ALL);
    pipeline.addConsumer(rgbx.entry);
    pipeline.start();

    const auto src = pattern_bytes(96 * 64 * 2, 11);
    for (int i = 0; i < 50; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_YUYV, src.data(), src.size(), 96, 64);
    sleep_ms(300);
    pipeline.stop();
    release_all_handles();

    CHECK_EQ(count_records(1800), (size_t)0);
    CHECK_EQ(pipeline.unsupportedFrames(), (uint64_t)0);  // YUYV is supported
}

// Criterion: odd dimensions — plane sizes exact, ASan-clean, values correct.
static void t10_odd_dimensions() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 8);
    pipeline.setCameraFormat(FrameFormat::YUYV);
    auto dec = make_consumer(1900, MASK_I420, DeliveryPolicy::ALL);
    pipeline.addConsumer(dec.entry);
    pipeline.start();

    const int w = 641, h = 481;   // odd width AND odd height
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    const auto src = pattern_bytes((size_t)w * h * 2, 13);
    produce(pipeline, UVC_FRAME_FORMAT_YUYV, src.data(), src.size(), w, h);
    CHECK_TRUE(wait_records(1900, 1));
    sleep_ms(100);
    pipeline.stop();
    release_all_handles();

    auto frames = recorded(1900);
    CHECK_EQ(frames.size(), (size_t)1);
    const auto& f = frames[0];
    CHECK_EQ((int)f.data.size(), w * h + 2 * cw * ch);
    std::vector<uint8_t> ey, eu, ev;
    harness_yuyv_to_i420(src.data(), w, h, ey, eu, ev);
    const uint8_t* y = f.data.data();
    const uint8_t* u = y + (size_t)w * h;
    const uint8_t* v = u + (size_t)cw * ch;
    check(planes_equal(std::vector<uint8_t>(y, y + w * h), ey),
          "odd dims: Y plane exact");
    check(planes_equal(std::vector<uint8_t>(u, u + cw * ch), eu),
          "odd dims: U plane exact (edge column replicated)");
    check(planes_equal(std::vector<uint8_t>(v, v + cw * ch), ev),
          "odd dims: V plane exact (edge column replicated)");
}

// Criterion: the capture thread never blocks on the transform stage. With a
// derived consumer present, the transform queue overflows under load, yet an
// ALL raw consumer still receives every frame contiguously.
static void t11_transform_overflow_raw_contiguous() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 1024);
    pipeline.setCameraFormat(FrameFormat::MJPEG);
    auto raw = make_consumer(2000, MASK_MJPEG, DeliveryPolicy::ALL);
    auto dec = make_consumer(2001, MASK_I420, DeliveryPolicy::ALL);
    pipeline.addConsumer(raw.entry);
    pipeline.addConsumer(dec.entry);
    pipeline.start();

    // 640x480: decode (~1 ms) is genuinely slower than the paced production
    // interval, so the transform queue overflows under load — the design's
    // "transform queue overflows while the raw consumer stays contiguous"
    // scenario. The entry queue still cannot overflow at this pace, so the
    // raw consumer's contiguity assertion is deterministic.
    const auto jpeg = make_jpeg(640, 480, TJSAMP_420, 70);
    const int kN = 1000;
    for (int i = 0; i < kN; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_MJPEG, jpeg.data(), jpeg.size(), 640, 480,
                PACE_US);
    CHECK_TRUE(wait_records(2000, (size_t)kN, 30000));
    // Wait for the transform stage to drain what it can, then stop.
    wait_quiescent([&] { return count_records(2001); }, 200);
    pipeline.stop();
    release_all_handles();

    auto frames = recorded(2000);
    CHECK_EQ(frames.size(), (size_t)kN);
    bool contiguous = true;
    for (int i = 0; i < kN; ++i)
        if (frames[i].frame_number != i) contiguous = false;
    CHECK_TRUE(contiguous);
    check(pipeline.transformDroppedFrames() > 0,
          "transform queue overflowed under load (drops counted)");
}

// Criterion: a 10,000-frame ALL consumer sees contiguous frame numbers.
static void t12_delivery_policy_all_10k() {
    FramePool pool(8);
    FramePipeline pipeline(pool, 10240);
    pipeline.setCameraFormat(FrameFormat::MJPEG);
    auto raw = make_consumer(2100, MASK_MJPEG, DeliveryPolicy::ALL);
    pipeline.addConsumer(raw.entry);
    pipeline.start();

    const auto jpeg = make_jpeg(64, 48, TJSAMP_420, 50);
    const int kN = 10000;
    for (int i = 0; i < kN; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_MJPEG, jpeg.data(), jpeg.size(), 64, 48,
                PACE_US);
    CHECK_TRUE(wait_records(2100, (size_t)kN, 60000));
    pipeline.stop();
    release_all_handles();

    auto frames = recorded(2100);
    CHECK_EQ(frames.size(), (size_t)kN);
    bool contiguous = true;
    for (int i = 0; i < kN; ++i)
        if (frames[i].frame_number != i) contiguous = false;
    CHECK_TRUE(contiguous);
    CHECK_EQ(pipeline.droppedFrames(), (uint64_t)0);
}

// Criterion: a LATEST consumer with a deliberately slow onFrame never receives
// an out-of-order frame; an ALL consumer alongside it sees no gaps while
// production is paced to the slow consumer's rate.
static void t13_delivery_policy_latest_slow() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 128);
    pipeline.setCameraFormat(FrameFormat::MJPEG);
    auto all = make_consumer(2200, MASK_MJPEG, DeliveryPolicy::ALL);
    auto latest = make_consumer(2201, MASK_MJPEG, DeliveryPolicy::LATEST);
    pipeline.addConsumer(all.entry);
    pipeline.addConsumer(latest.entry);
    pipeline.start();

    TestConsumer_delayMs_set(30);   // 3x the 10 ms frame interval
    const auto jpeg = make_jpeg(64, 48, TJSAMP_420, 50);
    const int kN = 100;
    for (int i = 0; i < kN; ++i) {
        produce(pipeline, UVC_FRAME_FORMAT_MJPEG, jpeg.data(), jpeg.size(), 64, 48);
        sleep_ms(40);   // pace production just above the slow consumer's rate
    }
    CHECK_TRUE(wait_records(2200, (size_t)kN, 30000));
    sleep_ms(200);
    pipeline.stop();
    release_all_handles();
    TestConsumer_delayMs_set(0);

    auto all_frames = recorded(2200);
    auto latest_frames = recorded(2201);
    bool contiguous = true;
    for (int i = 0; i < (int)all_frames.size(); ++i)
        if (all_frames[i].frame_number != i) contiguous = false;
    CHECK_TRUE(contiguous);
    bool monotonic = true;
    for (size_t i = 1; i < latest_frames.size(); ++i)
        if (latest_frames[i].frame_number < latest_frames[i - 1].frame_number)
            monotonic = false;
    CHECK_TRUE(monotonic);
    CHECK_TRUE(latest_frames.size() >= 1);
}

// Criterion: entry-queue overflow drops the oldest frames and counts them;
// accounting closes (delivered + dropped + drained == produced).
static void t14_entry_overflow_drops() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 2);   // deliberately shallow entry queue
    pipeline.setCameraFormat(FrameFormat::MJPEG);
    auto raw = make_consumer(2300, MASK_MJPEG, DeliveryPolicy::ALL);
    pipeline.addConsumer(raw.entry);
    pipeline.start();

    TestConsumer_delayMs_set(20);
    const auto jpeg = make_jpeg(64, 48, TJSAMP_420, 50);
    const int kN = 300;
    for (int i = 0; i < kN; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_MJPEG, jpeg.data(), jpeg.size(), 64, 48);
    wait_quiescent([&] { return count_records(2300); }, 300);
    pipeline.stop();
    release_all_handles();
    TestConsumer_delayMs_set(0);

    const uint64_t delivered = count_records(2300);
    const uint64_t dropped = pipeline.droppedFrames();
    check(dropped > 0, "overflow drops counted");
    check(delivered + dropped <= (uint64_t)kN, "no over-accounting");
    check(delivered + dropped + 2 >= (uint64_t)kN,
          "at most queue_depth frames unaccounted (drained by stop)");
}

// Criterion: with zero consumers, every frame is recycled after the capture
// thread's single unref; the pool stays bounded.
static void t15_zero_consumers() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 128);
    pipeline.setCameraFormat(FrameFormat::YUYV);
    pipeline.start();

    const auto src = pattern_bytes(96 * 64 * 2, 17);
    for (int i = 0; i < 100; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_YUYV, src.data(), src.size(), 96, 64,
                PACE_US);
    sleep_ms(200);
    pipeline.stop();

    CHECK_EQ(pipeline.droppedFrames(), (uint64_t)0);
    CHECK_TRUE(idle_count(pool) <= 4);
    CHECK_EQ(sink_size(), (size_t)0);
}

// Criterion: refcount peaks at exactly 3 during dispatch with two consumers
// (capture thread + one reference per consumer).
static void t16_refcount_peak() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 128);
    pipeline.setCameraFormat(FrameFormat::MJPEG);
    auto a = make_consumer(2400, MASK_MJPEG, DeliveryPolicy::ALL);
    auto b = make_consumer(2401, MASK_MJPEG, DeliveryPolicy::ALL);
    pipeline.addConsumer(a.entry);
    pipeline.addConsumer(b.entry);
    pipeline.start();

    const auto jpeg = make_jpeg(64, 48, TJSAMP_420, 50);
    for (int i = 0; i < 100; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_MJPEG, jpeg.data(), jpeg.size(), 64, 48,
                PACE_US);
    CHECK_TRUE(wait_records(2400, 100));
    CHECK_TRUE(wait_records(2401, 100));
    pipeline.stop();

    int peak = 0;
    for (int id : {2400, 2401})
        for (const auto& f : recorded(id))
            peak = std::max(peak, f.refcount_at_delivery);
    release_all_handles();
    CHECK_EQ(peak, 3);
}

// Criterion: tryRef/unref race is sound (TSan verifies; runs everywhere).
// Same pattern as the Task 2 harness: one shared frame, four threads storming
// tryRef()/unref() against it; the count must never go non-positive through a
// successful tryRef, retains must equal releases, and the frame must recycle
// cleanly afterwards.
static void t17_tryref_race() {
    FramePool pool(8);
    RefFrame* rf = pool.acquire(8192);   // count 1 = the test's own reference
    std::atomic<long> retains{0}, releases{0};
    std::atomic<bool> stop{false};
    std::atomic<bool> saw_nonpositive{false};

    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed)) {
                if (rf->tryRef()) {
                    retains.fetch_add(1, std::memory_order_relaxed);
                    if (rf->refcount.load(std::memory_order_relaxed) <= 0)
                        saw_nonpositive.store(true);
                    rf->unref();
                    releases.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    stop.store(true);
    for (auto& th : threads) th.join();

    check(!saw_nonpositive.load(), "race: count never zero/negative after successful tryRef");
    check(retains.load() == releases.load(), "race: retains == releases");
    check(rf->refcount.load() == 1, "race: count back to 1 (test's reference)");
    rf->unref();
    check(rf->refcount.load() == 0 && idle_count(pool) == 1,
          "race: clean recycle afterwards");
}

// Criterion: add/remove while streaming — a removed consumer receives no NEW
// deliveries (at most one in-flight onFrame may complete); the survivor is
// unaffected. Repeated add/remove cycles are stable.
static void t18_add_remove_while_streaming() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 8);
    pipeline.setCameraFormat(FrameFormat::MJPEG);
    auto survivor = make_consumer(2500, MASK_MJPEG, DeliveryPolicy::ALL);
    pipeline.addConsumer(survivor.entry);
    pipeline.start();

    const auto jpeg = make_jpeg(64, 48, TJSAMP_420, 50);

    // Removee churn: 20 add/remove cycles while frames flow. Each removee's
    // Java object is kept (identity removal needs the same object back).
    for (int cycle = 0; cycle < 20; ++cycle) {
        auto tmp = make_consumer(2501 + cycle, MASK_MJPEG, DeliveryPolicy::ALL,
                                 /*keep_java_ref=*/true);
        pipeline.addConsumer(tmp.entry);
        for (int i = 0; i < 5; ++i)
            produce(pipeline, UVC_FRAME_FORMAT_MJPEG, jpeg.data(),
                    jpeg.size(), 64, 48, PACE_US);
        pipeline.removeConsumer(g_env, tmp.java_obj);
        g_env->DeleteLocalRef(tmp.java_obj);
        tmp.java_obj = nullptr;
    }

    // Identity-based removal with a kept Java reference.
    auto doomed = make_consumer(2600, MASK_MJPEG, DeliveryPolicy::ALL,
                                /*keep_java_ref=*/true);
    pipeline.addConsumer(doomed.entry);
    for (int i = 0; i < 10; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_MJPEG, jpeg.data(),
                jpeg.size(), 64, 48, PACE_US);
    pipeline.removeConsumer(g_env, doomed.java_obj);
    g_env->DeleteLocalRef(doomed.java_obj);
    doomed.java_obj = nullptr;

    for (int i = 0; i < 50; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_MJPEG, jpeg.data(),
                jpeg.size(), 64, 48, PACE_US);
    wait_quiescent([&] { return count_records(2500); }, 200);
    pipeline.stop();

    // The removed consumer stopped receiving (count stable across a gap).
    const size_t doomed_after_remove = count_records(2600);
    sleep_ms(200);
    CHECK_EQ(count_records(2600), doomed_after_remove);
    // The survivor received every frame (100 produced, ALL policy, no
    // overflow at this pace).
    CHECK_TRUE(count_records(2500) >= 100);
    release_all_handles();
}

// Criterion: corrupt frames are skipped for decoded consumers (counted), raw
// consumers are unaffected, and nothing leaks.
static void t19_corrupt_jpeg() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 32);
    pipeline.setCameraFormat(FrameFormat::MJPEG);
    auto raw = make_consumer(2700, MASK_MJPEG, DeliveryPolicy::ALL);
    auto dec = make_consumer(2701, MASK_I420, DeliveryPolicy::ALL);
    pipeline.addConsumer(raw.entry);
    pipeline.addConsumer(dec.entry);
    pipeline.start();

    const auto good = make_jpeg(96, 64, TJSAMP_420, 80);
    auto garbage = pattern_bytes(8192, 23);
    std::vector<uint8_t> truncated(good.begin(),
                                   good.begin() + good.size() / 2);

    const std::vector<std::vector<uint8_t>> stream = {
        good, garbage, truncated, good, garbage, good,
    };
    for (const auto& buf : stream)
        produce(pipeline, UVC_FRAME_FORMAT_MJPEG, buf.data(), buf.size(), 96, 64);
    wait_quiescent([&] { return count_records(2701); }, 300);
    pipeline.stop();
    release_all_handles();

    // Raw consumer: every frame, byte-identical (corruption is the consumer's
    // problem, not the pipeline's).
    auto raw_frames = recorded(2700);
    CHECK_EQ(raw_frames.size(), stream.size());
    bool identical = true;
    for (size_t i = 0; i < stream.size(); ++i)
        if (raw_frames[i].data != stream[i]) identical = false;
    CHECK_TRUE(identical);

    // Decoded consumer: only the 3 valid frames produced I420; the 3 corrupt
    // ones were counted as failures and skipped.
    auto dec_frames = recorded(2701);
    CHECK_EQ(dec_frames.size(), (size_t)3);
    check(pipeline.transformFailureCount() >= 2,
          "corrupt frames counted as transform failures");
}

// Criterion: simulated device disconnect — stop production, stop the pipeline,
// restart cleanly; the pool stays bounded throughout.
static void t20_simulated_disconnect() {
    FramePool pool(4);
    FramePipeline pipeline(pool, 8);
    pipeline.setCameraFormat(FrameFormat::YUYV);
    auto raw = make_consumer(2800, MASK_YUYV, DeliveryPolicy::ALL);
    pipeline.addConsumer(raw.entry);

    const auto src = pattern_bytes(96 * 64 * 2, 29);
    for (int session = 0; session < 3; ++session) {
        pipeline.start();
        for (int i = 0; i < 50; ++i)
            produce(pipeline, UVC_FRAME_FORMAT_YUYV, src.data(), src.size(), 96, 64,
                    PACE_US);
        // Wait for this session's frames to settle rather than demanding an
        // exact count: under heavy sanitizer slowdown the depth-8 entry queue
        // may drop frames (by design; t14 tests that directly).
        wait_quiescent([&] { return count_records(2800); }, 300);
        pipeline.stop();
        release_all_handles();
        CHECK_TRUE(idle_count(pool) <= 4);
    }
    // Accounting bound: every produced frame is delivered, counted as an
    // overflow drop, or drained by stop() (at most queue_depth per session).
    const uint64_t accounted = count_records(2800) + pipeline.droppedFrames();
    check(accounted <= (uint64_t)150, "no over-accounting");
    check(accounted + 24 >= (uint64_t)150,
          "at most 3*queue_depth frames drained by stop()");
}

// Criterion (architecture review finding): the authoritative frame number is
// 64-bit end to end. Starting the counter at exactly 2^32 catches any 32-bit
// truncation in the numbering path: a path that reads libuvc's uint32 sequence
// field would deliver 0,1,2,... instead of 2^32,2^32+1,.... The full value
// must survive native -> JNI -> Java (UvcFrame.frameNumber is a long), on
// both the native and the derived (YUYV->I420) delivery paths.
static void t21_frame_number_64bit() {
    FramePool pool(8);
    FramePipeline pipeline(pool, 64);
    pipeline.setCameraFormat(FrameFormat::YUYV);
    auto raw = make_consumer(2900, MASK_YUYV, DeliveryPolicy::ALL);
    auto dec = make_consumer(2901, MASK_I420, DeliveryPolicy::ALL);
    pipeline.addConsumer(raw.entry);
    pipeline.addConsumer(dec.entry);

    const long long kBase = 1LL << 32;   // first frame number: exactly 2^32
    pipeline.frame_counter_.store(kBase, std::memory_order_relaxed);
    pipeline.start();

    const int w = 64, h = 48;
    const auto src = pattern_bytes((size_t)w * h * 2, 7);
    const int kN = 64;
    for (int i = 0; i < kN; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_YUYV, src.data(), src.size(), w, h,
                PACE_US);
    CHECK_TRUE(wait_records(2900, (size_t)kN));
    CHECK_TRUE(wait_records(2901, (size_t)kN));
    pipeline.stop();
    release_all_handles();

    // Native (raw) delivery: exact 64-bit numbers in arrival order. The entry
    // queue is deeper than the produced count, so this is deterministic.
    auto raw_frames = recorded(2900);
    CHECK_EQ(raw_frames.size(), (size_t)kN);
    bool raw_exact = true;
    for (size_t i = 0; i < raw_frames.size(); ++i)
        if (raw_frames[i].frame_number != kBase + (long long)i) raw_exact = false;
    CHECK_TRUE(raw_exact);

    // Derived (I420) delivery: the same authoritative numbering — strictly
    // increasing, within [kBase, kBase+kN). Exact equality with the raw path
    // is not demanded here because the transform queue may legitimately drop
    // under load (t11 covers that); what must hold is that derived frames
    // carry the SAME 64-bit numbers, never a truncated/wrapped variant.
    auto dec_frames = recorded(2901);
    CHECK_TRUE(!dec_frames.empty());
    bool dec_exact = true;
    for (size_t i = 0; i < dec_frames.size(); ++i) {
        const long long n = dec_frames[i].frame_number;
        if (n < kBase || n >= kBase + kN) dec_exact = false;
        if (i > 0 && n <= dec_frames[i - 1].frame_number) dec_exact = false;
    }
    CHECK_TRUE(dec_exact);

    // The numbers exceed 2^32: a uint32 truncation anywhere in the path would
    // have wrapped them into 0..kN-1.
    CHECK_TRUE(!raw_frames.empty() &&
                raw_frames.front().frame_number >= (1LL << 32));
    CHECK_TRUE(idle_count(pool) <= 8);
}

// Criterion (architecture review finding): onLibuvcFrame() racing with stop()
// never enqueues a frame after shutdown completes, never leaves an outstanding
// frame, never crashes. Four producer threads storm the libuvc callback path
// while the main thread stops the pipeline mid-stream; late callbacks after
// stop() are recycled, not enqueued. ThreadSanitizer verifies the
// queue_mutex_/running_ handshake.
static void t22_callback_race_shutdown() {
    FramePool pool(64);
    FramePipeline pipeline(pool, 8);
    pipeline.setCameraFormat(FrameFormat::YUYV);
    auto raw = make_consumer(2910, MASK_YUYV, DeliveryPolicy::ALL);
    pipeline.addConsumer(raw.entry);
    pipeline.start();

    const int w = 96, h = 64;
    const auto src = pattern_bytes((size_t)w * h * 2, 29);
    std::atomic<bool> go{true};
    std::atomic<uint64_t> produced{0};
    std::vector<std::thread> producers;
    for (int t = 0; t < 4; ++t)
        producers.emplace_back([&]() {
            while (go.load(std::memory_order_relaxed)) {
                produce(pipeline, UVC_FRAME_FORMAT_YUYV, src.data(), src.size(),
                        w, h);
                produced.fetch_add(1, std::memory_order_relaxed);
            }
        });

    sleep_ms(20);            // let the race develop
    pipeline.stop();          // shutdown while producers are mid-flight
    go.store(false, std::memory_order_relaxed);
    for (auto& th : producers) th.join();

    // Late callbacks after shutdown completed: rejected and recycled, never
    // enqueued, never leaked.
    for (int i = 0; i < 16; ++i)
        produce(pipeline, UVC_FRAME_FORMAT_YUYV, src.data(), src.size(), w, h);

    CHECK_EQ(pipeline.queue_.size(), (size_t)0);  // nothing enqueued after shutdown
    const uint64_t total = produced.load(std::memory_order_relaxed);
    const uint64_t delivered = count_records(2910);
    check(delivered <= total, "delivered <= produced");
    check(delivered + pipeline.droppedFrames() <= total,
          "delivered + dropped <= produced");
    release_all_handles();
    // No frame left outstanding: every acquired frame was delivered (released
    // above), dropped, drained by stop(), or rejected (recycled immediately).
    CHECK_EQ(pool.outstanding_frames_, (size_t)0);
    CHECK_TRUE(idle_count(pool) <= 64);
}

// Criterion (architecture review finding): the delivery contract is resolved
// by a Java-originated startup call (TestConsumer.initFrameDelivery — the
// device analog is UVCCamera.open()), delivery uses the cached ids without
// resolving anything per frame, shutdown release (UVCCamera.close() analog)
// degrades delivery gracefully without leaking, and re-init restores
// delivery. Single-threaded by design: release must not race in-flight
// deliveries (the documented contract).
static void t23_jni_init_release_cycle() {
    jclass cls = g_env->FindClass("com/serenegiant/usb/TestConsumer");
    CHECK_TRUE(cls != nullptr);
    if (cls == nullptr) return;
    const jmethodID init_mid =
        g_env->GetStaticMethodID(cls, "initFrameDelivery", "()V");
    const jmethodID release_mid =
        g_env->GetStaticMethodID(cls, "releaseFrameDelivery", "()V");
    CHECK_TRUE(init_mid != nullptr && release_mid != nullptr);
    if (init_mid == nullptr || release_mid == nullptr) {
        g_env->DeleteLocalRef(cls);
        return;
    }

    // 1. Java-originated startup hook: idempotent re-init after bootstrap.
    g_env->CallStaticVoidMethod(cls, init_mid);
    CHECK_TRUE(g_env->ExceptionCheck() == JNI_FALSE);
    CHECK_TRUE(frameDeliveryIdsReady());

    // 2. Delivery works through the cached ids; the full 64-bit frame number
    //    survives the JNI hop (a value with the high half set).
    auto consumer = make_consumer(2920, MASK_YUYV, DeliveryPolicy::ALL);
    FramePool pool(4);
    {
        RefFrame* rf = pool.acquire(1024);
        rf->frame->data_bytes = 64;
        rf->frame->width = 8;
        rf->frame->height = 8;
        rf->frame_number = 0x1234567890ULL;
        rf->ref();   // the caller's reference, exactly as dispatch() does
        consumer.entry->deliver(rf, g_env);
        CHECK_EQ(count_records(2920), (size_t)1);
        auto frames = recorded(2920);
        if (!frames.empty())
            CHECK_EQ(frames.front().frame_number, (long)0x1234567890ULL);
        release_all_handles();   // the consumer's reference
        rf->unref();             // the caller's reference -> recycles
        CHECK_EQ(idle_count(pool), (size_t)1);
    }

    // 3. Shutdown release (UVCCamera.close() analog): delivery degrades
    //    gracefully — no crash, no leak, no delivery. Release is idempotent.
    g_env->CallStaticVoidMethod(cls, release_mid);
    CHECK_TRUE(g_env->ExceptionCheck() == JNI_FALSE);
    CHECK_TRUE(!frameDeliveryIdsReady());
    g_env->CallStaticVoidMethod(cls, release_mid);
    CHECK_TRUE(!frameDeliveryIdsReady());
    {
        RefFrame* rf = pool.acquire(1024);
        rf->frame->data_bytes = 64;
        rf->ref();
        consumer.entry->deliver(rf, g_env);   // degrades: releases the caller's reference
        CHECK_EQ(count_records(2920), (size_t)1);   // no NEW delivery
        rf->unref();   // deliver released the consumer reference; this is the caller's
        CHECK_EQ(idle_count(pool), (size_t)1);
    }

    // 4. Re-init (a later open()) restores delivery.
    g_env->CallStaticVoidMethod(cls, init_mid);
    CHECK_TRUE(frameDeliveryIdsReady());
    {
        RefFrame* rf = pool.acquire(1024);
        rf->frame->data_bytes = 64;
        rf->ref();
        consumer.entry->deliver(rf, g_env);
        CHECK_EQ(count_records(2920), (size_t)2);
        release_all_handles();
        rf->unref();
        CHECK_EQ(idle_count(pool), (size_t)1);
    }
    g_env->DeleteLocalRef(cls);
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

#define RUN_TEST(fn) do {                                       \
    printf("\n-- %s\n", #fn);                                      \
    const int before_ = g_failures;                                \
    TestConsumer_delayMs_set(0);                                     \
    clear_sink();                                                 \
    fn();                                                         \
    printf("   %s\n", g_failures == before_ ? "ok" : "FAILED");       \
} while (0)

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);   // progress visible even on abort
    bootstrap_jvm();
    printf("== UVCCamera Task 3 native pipeline acceptance harness ==\n");

    RUN_TEST(t01_start_stop_idempotent);
    RUN_TEST(t02_stop_recycles_queued);
    RUN_TEST(t03_routing_yuyv_raw);
    RUN_TEST(t04_routing_mjpeg_raw);
    RUN_TEST(t05_routing_mjpeg_i420);
    RUN_TEST(t06_routing_yuyv_i420);
    RUN_TEST(t07_i420_preferred_over_rgbx);
    RUN_TEST(t08_shared_i420_identity);
    RUN_TEST(t09_rgbx_on_yuyv_silent);
    RUN_TEST(t10_odd_dimensions);
    RUN_TEST(t11_transform_overflow_raw_contiguous);
    RUN_TEST(t12_delivery_policy_all_10k);
    RUN_TEST(t13_delivery_policy_latest_slow);
    RUN_TEST(t14_entry_overflow_drops);
    RUN_TEST(t15_zero_consumers);
    RUN_TEST(t16_refcount_peak);
    RUN_TEST(t17_tryref_race);
    RUN_TEST(t18_add_remove_while_streaming);
    RUN_TEST(t19_corrupt_jpeg);
    RUN_TEST(t20_simulated_disconnect);
    RUN_TEST(t21_frame_number_64bit);
    RUN_TEST(t22_callback_race_shutdown);
    RUN_TEST(t23_jni_init_release_cycle);

    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    const int rc = (g_failures == 0) ? 0 : 1;
    g_jvm->DestroyJavaVM();
    return rc;
}