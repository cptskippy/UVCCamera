#include "utilbase.h"  // MUST precede libuvc.h: see FramePipeline.cpp (extern "C" leak)
#include "TransformStage.h"

#include <cstring>  // memcpy, memset
#include <vector>

#include "FramePipeline.h"  // owner_.snapshotConsumers()
#include "utilbase.h"       // getVM, LOG macros

namespace {

// Area-average box reduce of one chroma plane from source dimensions
// (sw x sh) to target dimensions (cw x ch), clamped so odd dimensions
// never read out of bounds. For the subsampling modes the design calls
// out, this reproduces: vertical pair averaging for 4:2:2, 2x2 box for
// 4:4:4, horizontal pair averaging for 4:4:0 — and handles 4:1:1 and
// odd dimensions uniformly.
void reduceChromaPlane(const uint8_t* src, int sw, int sh,
                       uint8_t* dst, int cw, int ch) {
    if (sw <= 0 || sh <= 0) {   // grayscale / no chroma
        memset(dst, 128, static_cast<size_t>(cw) * static_cast<size_t>(ch));
        return;
    }
    for (int cy = 0; cy < ch; ++cy) {
        int sy0 = static_cast<int>(static_cast<int64_t>(cy) * sh / ch);
        int sy1 = static_cast<int>(static_cast<int64_t>(cy + 1) * sh / ch);
        if (sy0 >= sh) sy0 = sh - 1;
        if (sy1 <= sy0) sy1 = sy0 + 1;   // source has fewer rows: replicate
        if (sy1 > sh) sy1 = sh;
        uint8_t* dstrow = dst + static_cast<size_t>(cy) * cw;
        for (int cx = 0; cx < cw; ++cx) {
            int sx0 = static_cast<int>(static_cast<int64_t>(cx) * sw / cw);
            int sx1 = static_cast<int>(static_cast<int64_t>(cx + 1) * sw / cw);
            if (sx0 >= sw) sx0 = sw - 1;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx1 > sw) sx1 = sw;
            unsigned sum = 0;
            const int count = (sx1 - sx0) * (sy1 - sy0);
            for (int sy = sy0; sy < sy1; ++sy) {
                const uint8_t* srow = src + static_cast<size_t>(sy) * sw;
                for (int sx = sx0; sx < sx1; ++sx) sum += srow[sx];
            }
            dstrow[cx] = static_cast<uint8_t>((sum + count / 2) / count);
        }
    }
}

// YUYV (4:2:2 packed) -> I420 (4:2:0 planar).
// Y is copied as-is (every other byte of each source row: YUYV pairs are
// Y0,U0,Y1,V1,...). Each I420 chroma sample averages the two source rows
// it covers (for an odd final row, that row alone). Horizontally, YUYV
// already carries one chroma sample per pixel pair — the same density as
// I420 — so the mapping is 1:1 (odd widths replicate the edge column).
void yuyvToI420(const uint8_t* src, int w, int h,
                 uint8_t* y, uint8_t* u, uint8_t* v) {
    for (int row = 0; row < h; ++row) {
        const uint8_t* srow = src + static_cast<size_t>(row) * 2 * w;
        uint8_t* yrow = y + static_cast<size_t>(row) * w;
        for (int x = 0; x < w; ++x) yrow[x] = srow[2 * x];
    }
    const int sw = w / 2;   // source chroma samples per row
    const int cw = (w + 1) / 2;
    for (int cy = 0; cy < (h + 1) / 2; ++cy) {
        const uint8_t* row0 = src + static_cast<size_t>(2 * cy) * 2 * w;
        const uint8_t* row1 = (2 * cy + 1 < h)
                                  ? src + static_cast<size_t>(2 * cy + 1) * 2 * w
                                  : nullptr;
        uint8_t* urow = u + static_cast<size_t>(cy) * cw;
        uint8_t* vrow = v + static_cast<size_t>(cy) * cw;
        for (int cx = 0; cx < cw; ++cx) {
            const int sx = (sw > 0) ? (cx < sw ? cx : sw - 1) : 0;
            const int u0 = row0[4 * sx + 1];
            const int v0 = row0[4 * sx + 3];
            if (row1 != nullptr) {
                urow[cx] = static_cast<uint8_t>(
                    (static_cast<unsigned>(u0) + row1[4 * sx + 1] + 1) / 2);
                vrow[cx] = static_cast<uint8_t>(
                    (static_cast<unsigned>(v0) + row1[4 * sx + 3] + 1) / 2);
            } else {
                urow[cx] = static_cast<uint8_t>(u0);
                vrow[cx] = static_cast<uint8_t>(v0);
            }
        }
    }
}

// Decode a non-4:2:0 MJPEG at its own subsampling into a scratch pool
// frame, then reduce chroma to 4:2:0 (design: use tjPlaneWidth/tjPlaneHeight
// for the scratch plane sizes).
bool decodeAndDownsampleChroma(FramePool& pool, tjhandle tj, const RefFrame* src,
                               int subsamp,
                               uint8_t* y, uint8_t* u, uint8_t* v,
                               int w, int h, int cw, int ch) {
    const bool has_chroma = (subsamp != TJSAMP_GRAY);
    const int yw = tjPlaneWidth(0, w, subsamp);
    const int yh = tjPlaneHeight(0, h, subsamp);
    const int uw = has_chroma ? tjPlaneWidth(1, w, subsamp) : 0;
    const int uh = has_chroma ? tjPlaneHeight(1, h, subsamp) : 0;
    const int vw = has_chroma ? tjPlaneWidth(2, w, subsamp) : 0;
    const int vh = has_chroma ? tjPlaneHeight(2, h, subsamp) : 0;
    const size_t scratch_bytes = static_cast<size_t>(yw) * yh +
                                 static_cast<size_t>(uw) * uh +
                                 static_cast<size_t>(vw) * vh;

    RefFrame* scratch = pool.acquire(scratch_bytes);
    uint8_t* s_y = scratch->data();
    uint8_t* s_u = s_y + static_cast<size_t>(yw) * yh;
    uint8_t* s_v = s_u + static_cast<size_t>(uw) * uh;

    unsigned char* planes[3] = { s_y,
                                 has_chroma ? s_u : nullptr,
                                 has_chroma ? s_v : nullptr };
    int strides[3] = { yw, uw, vw };
    if (tjDecompressToYUVPlanes(tj, src->data(), src->dataBytes(), planes, w, strides, h,
                                 TJFLAG_FASTDCT) != 0) {
        scratch->unref();
        return false;
    }

    // Y: copy the w valid bytes of each row (scratch rows are padded to yw).
    for (int row = 0; row < h; ++row) {
        memcpy(y + static_cast<size_t>(row) * w,
               s_y + static_cast<size_t>(row) * yw, w);
    }
    // Chroma: reduce to 4:2:0. Grayscale source: fill U/V with 128.
    reduceChromaPlane(s_u, uw, uh, u, cw, ch);
    reduceChromaPlane(s_v, vw, vh, v, cw, ch);

    scratch->unref();   // refcount 1 -> 0: recycles
    return true;
}

}  // namespace

TransformStage::TransformStage(FramePool& pool, FramePipeline& owner, size_t queue_depth)
    : pool_(pool), owner_(owner), queue_depth_(queue_depth) {}

TransformStage::~TransformStage() { stop(); }

void TransformStage::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_.load()) return;   // safe to call multiple times
    if (tj_ == nullptr) {
        tj_ = tjInitDecompress();
        if (tj_ == nullptr) {
            LOGE("TransformStage::start: tjInitDecompress failed; stage disabled");
            return;   // running_ stays false: submit() drops, frames recycle
        }
    }
    running_.store(true);
    thread_ = std::thread(&TransformStage::loop, this);
}

void TransformStage::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_.store(false);
    }
    cv_.notify_one();
    if (thread_.joinable()) thread_.join();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        while (!queue_.empty()) {
            queue_.front()->unref();
            queue_.pop_front();
        }
    }
    if (tj_ != nullptr) {
        tjDestroy(tj_);
        tj_ = nullptr;
    }
}

void TransformStage::submit(RefFrame* native) {
    // Stage stopped (never started, or stopped): drop without taking a
    // reference — the caller's own reference recycles the frame.
    if (!running_.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (queue_.size() >= queue_depth_) {
        queue_.front()->unref();   // release the stage's reference
        queue_.pop_front();
        dropped_.fetch_add(1, std::memory_order_relaxed);
    }
    native->ref();   // the stage's own reference
    queue_.push_back(native);
    cv_.notify_one();
}

void TransformStage::loop() {
    // Attach to the JVM like the capture thread; getVM() is null in host
    // harness builds (deliveries then degrade gracefully).
    JavaVM* vm = getVM();
    JNIEnv* env = nullptr;
    bool attached = false;
    if (vm != nullptr && JNI_ATTACH(vm, &env) == JNI_OK && env != nullptr) {
        attached = true;
    }

    for (;;) {
        RefFrame* src = nullptr;
        bool is_newest = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return !queue_.empty() || !running_; });
            if (!running_) break;
            src = queue_.front();
            queue_.pop_front();
            is_newest = queue_.empty();
        }

        // wants(c) := (c.policy == ALL) or is_newest
        auto consumers = owner_.snapshotConsumers();
        std::vector<std::shared_ptr<ConsumerEntry>> i420s, rgbxs;
        for (const auto& c : consumers) {
            const bool wants = (c->policy == DeliveryPolicy::ALL) || is_newest;
            if (!wants) continue;
            const auto target = detail::derivedTarget(*c, src->format());
            if (target == detail::DerivedTarget::I420) i420s.push_back(c);
            else if (target == detail::DerivedTarget::RGBX) rgbxs.push_back(c);
        }

        // Each derived frame is produced once and shared by every consumer
        // that accepts that format (one reference per consumer), exactly as
        // in dispatch(). Derived frames copy the authoritative 64-bit frame
        // number + capture_time from their source so frame numbers match
        // across forms.
        if (!i420s.empty()) {
            RefFrame* out = toI420(src);
            if (out == nullptr) {
                failures_.fetch_add(1, std::memory_order_relaxed);
            } else {
                for (const auto& c : i420s) { out->ref(); c->deliver(out, env); }
                out->unref();   // this thread's reference
            }
        }
        if (!rgbxs.empty()) {
            RefFrame* out = toRgbx(src);
            if (out == nullptr) {
                failures_.fetch_add(1, std::memory_order_relaxed);
            } else {
                for (const auto& c : rgbxs) { out->ref(); c->deliver(out, env); }
                out->unref();
            }
        }

        src->unref();   // reference taken in submit()
    }

    if (attached) vm->DetachCurrentThread();
}

RefFrame* TransformStage::toI420(const RefFrame* src) {
    const int w = src->width(), h = src->height();
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    const size_t bytes = static_cast<size_t>(w) * h + 2 * static_cast<size_t>(cw) * ch;
    RefFrame* dst = pool_.acquire(bytes);
    uint8_t* y = dst->data();
    uint8_t* u = y + static_cast<size_t>(w) * h;
    uint8_t* v = u + static_cast<size_t>(cw) * ch;

    if (src->format() == FrameFormat::MJPEG) {
        int jw, jh, subsamp, cs;
        if (tjDecompressHeader3(tj_, src->data(), src->dataBytes(),
                                &jw, &jh, &subsamp, &cs) != 0 || jw != w || jh != h) {
            dst->unref();
            return nullptr;
        }
        if (subsamp == TJSAMP_420) {
            // Decode straight into the output planes.
            unsigned char* planes[3] = { y, u, v };
            int strides[3] = { w, cw, cw };
            if (tjDecompressToYUVPlanes(tj_, src->data(), src->dataBytes(),
                                        planes, w, strides, h, TJFLAG_FASTDCT) != 0) {
                dst->unref();
                return nullptr;
            }
        } else if (subsamp == TJSAMP_422 || subsamp == TJSAMP_444 ||
                   subsamp == TJSAMP_440 || subsamp == TJSAMP_GRAY) {
            // Decode at the JPEG's own subsampling into a scratch pool frame,
            // then reduce chroma to 4:2:0 by averaging.
            if (!decodeAndDownsampleChroma(pool_, tj_, src, subsamp, y, u, v,
                                           w, h, cw, ch)) {
                dst->unref();
                return nullptr;
            }
        } else {
            // Unsupported subsampling (e.g. 4:1:1): skip this frame for
            // decoded consumers. Raw consumers are unaffected.
            dst->unref();
            return nullptr;
        }
        dst->color_range = ColorRange::FULL;                 // JFIF
    } else {  // FrameFormat::YUYV
        yuyvToI420(src->data(), w, h, y, u, v);
        dst->color_range = src->range();                      // camera's range
    }
    dst->frame->width = w;  dst->frame->height = h;
    dst->frame->data_bytes   = bytes;
    dst->frame->sequence     = src->frame->sequence;
    dst->frame_number        = src->frame_number;   // authoritative 64-bit number
    dst->frame->capture_time = src->frame->capture_time;
    dst->format_tag   = FrameFormat::I420;
    dst->is_key_frame = true;
    return dst;       // refcount 1
}

RefFrame* TransformStage::toRgbx(const RefFrame* src) {
    const int w = src->width(), h = src->height();
    const size_t bytes = static_cast<size_t>(w) * h * 4;
    RefFrame* dst = pool_.acquire(bytes);
    // toRgbx exists only for consumers that want ready RGB pixels; the only
    // derivable source is MJPEG (canDerive).
    if (tjDecompress2(tj_, src->data(), src->dataBytes(), dst->data(), w, 0, h,
                      TJPF_RGBX, TJFLAG_FASTDCT) != 0) {
        dst->unref();
        return nullptr;
    }
    dst->frame->width = w;  dst->frame->height = h;
    dst->frame->data_bytes   = bytes;
    dst->frame->sequence     = src->frame->sequence;
    dst->frame_number        = src->frame_number;   // authoritative 64-bit number
    dst->frame->capture_time = src->frame->capture_time;
    dst->format_tag   = FrameFormat::RGBX;
    dst->color_range  = ColorRange::FULL;   // JFIF
    dst->is_key_frame = true;
    return dst;       // refcount 1
}
