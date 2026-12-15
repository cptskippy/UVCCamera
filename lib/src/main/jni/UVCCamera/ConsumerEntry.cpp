#include "ConsumerEntry.h"

#include <mutex>
#include <string>
#include <sys/time.h>

#include "utilbase.h"  // LOG macros, getVM

// Java-side contract this file binds to. Task 4 provides the real classes;
// until they exist, FindClass/GetMethodID fail, deliver() degrades gracefully
// (releases the reference the caller added, so nothing leaks), and the
// pipeline mechanics remain testable on a host build.
//
//   com/serenegiant/usb/UvcFrame.<init>:
//       (Ljava/nio/ByteBuffer;IILcom/serenegiant/usb/UvcFrameFormat;JJ
//        Lcom/serenegiant/usb/ColorRange;Z)V
//   com/serenegiant/usb/FrameToken.<init>:(J)V
//   UvcFrameFormat static constants: YUYV, MJPEG, I420, RGBX
//   ColorRange static constants: FULL, LIMITED

namespace {

// Cached JNI ids for the frame delivery path. Initialized once, lazily, on
// the first deliver() call (std::call_once). FindClass/GetMethodID never run
// per frame.
struct DeliveryIds {
    jclass    uvc_frame_cls;    // global ref; NULL until resolved
    jmethodID uvc_frame_ctor;
    jclass    frame_token_cls;  // global ref; NULL until resolved
    jmethodID frame_token_ctor;
    jobject   format_enum[5];   // indexed by FrameFormat value
    jobject   range_enum[2];    // indexed by ColorRange value
    bool      complete;
};

DeliveryIds g_ids = {};
std::once_flag g_ids_once;

// Fetch a static enum constant (e.g. UvcFrameFormat.I420) as a GLOBAL ref.
// Returns nullptr and clears the pending exception on failure.
jobject staticEnumConstant(JNIEnv* env, const char* cls_name, const char* field_name) {
    jclass cls = env->FindClass(cls_name);
    if (cls == nullptr) {
        env->ExceptionClear();
        return nullptr;
    }
    const std::string desc = std::string("L") + cls_name + ";";
    jfieldID fid = env->GetStaticFieldID(cls, field_name, desc.c_str());
    if (fid == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return nullptr;
    }
    jobject value = env->GetStaticObjectField(cls, fid);
    env->DeleteLocalRef(cls);
    if (value == nullptr) {
        env->ExceptionClear();
        return nullptr;
    }
    jobject global = env->NewGlobalRef(value);
    env->DeleteLocalRef(value);
    return global;
}

void initDeliveryIds(JNIEnv* env) {
    g_ids = DeliveryIds{};

    // UvcFrame(ByteBuffer, int, int, UvcFrameFormat, long, long, ColorRange, boolean)
    g_ids.uvc_frame_cls = static_cast<jclass>(
        env->FindClass("com/serenegiant/usb/UvcFrame"));
    if (g_ids.uvc_frame_cls != nullptr) {
        g_ids.uvc_frame_cls = static_cast<jclass>(env->NewGlobalRef(g_ids.uvc_frame_cls));
        g_ids.uvc_frame_ctor = env->GetMethodID(
            g_ids.uvc_frame_cls, "<init>",
            "(Ljava/nio/ByteBuffer;IILcom/serenegiant/usb/UvcFrameFormat;JJ"
            "Lcom/serenegiant/usb/ColorRange;Z)V");
        if (g_ids.uvc_frame_ctor == nullptr) env->ExceptionClear();
    }

    // FrameToken(long nativeHandle) — package-private ctor; JNI ignores Java
    // access flags.
    g_ids.frame_token_cls = static_cast<jclass>(
        env->FindClass("com/serenegiant/usb/FrameToken"));
    if (g_ids.frame_token_cls != nullptr) {
        g_ids.frame_token_cls = static_cast<jclass>(env->NewGlobalRef(g_ids.frame_token_cls));
        g_ids.frame_token_ctor = env->GetMethodID(g_ids.frame_token_cls, "<init>", "(J)V");
        if (g_ids.frame_token_ctor == nullptr) env->ExceptionClear();
    }

    // Enum constants, indexed the same way as the C++ enums.
    const char* format_names[5] = {"YUYV", "MJPEG", "RGBX", "I420", nullptr};
    for (int i = 0; i < 4; ++i) {
        g_ids.format_enum[i] =
            staticEnumConstant(env, "com/serenegiant/usb/UvcFrameFormat", format_names[i]);
    }
    g_ids.range_enum[0] = staticEnumConstant(env, "com/serenegiant/usb/ColorRange", "FULL");
    g_ids.range_enum[1] = staticEnumConstant(env, "com/serenegiant/usb/ColorRange", "LIMITED");

    g_ids.complete =
        g_ids.uvc_frame_cls != nullptr && g_ids.uvc_frame_ctor != nullptr &&
        g_ids.frame_token_cls != nullptr && g_ids.frame_token_ctor != nullptr &&
        g_ids.format_enum[0] != nullptr && g_ids.format_enum[1] != nullptr &&
        g_ids.format_enum[2] != nullptr && g_ids.format_enum[3] != nullptr &&
        g_ids.range_enum[0] != nullptr && g_ids.range_enum[1] != nullptr;
}

}  // namespace

ConsumerEntry::~ConsumerEntry() {
    if (java_consumer == nullptr || jvm == nullptr) return;

    // The destructor runs on whichever thread drops the last shared_ptr. All
    // such threads are JVM-attached in production; obtain env with GetEnv and
    // attach temporarily only if the thread is detached.
    JNIEnv* env = nullptr;
    int status = jvm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    bool attached_here = false;
    if (status == JNI_EDETACHED) {
        if (JNI_ATTACH(jvm, &env) == JNI_OK && env != nullptr) {
            attached_here = true;
        } else {
            env = nullptr;
        }
    } else if (status != JNI_OK) {
        env = nullptr;
    }

    if (env != nullptr) {
        env->DeleteGlobalRef(java_consumer);
        if (attached_here) jvm->DetachCurrentThread();
    }
    // If we could not obtain an env, the global ref leaks — this cannot
    // happen on an attached thread; log rather than crash.
    java_consumer = nullptr;
}

void ConsumerEntry::deliver(RefFrame* rf, JNIEnv* env) const {
    if (env == nullptr) {
        // No JVM on this thread (host harness build): nothing to deliver to.
        // Release the reference the caller added so the frame cannot leak.
        rf->unref();
        return;
    }

    std::call_once(g_ids_once, [env] { initDeliveryIds(env); });

    if (!g_ids.complete || on_frame_method == nullptr) {
        // Java delivery contract not available yet (e.g. the Task 4 classes
        // are not compiled in). Release the caller's reference; the frame
        // recycles instead of leaking.
        LOGW("ConsumerEntry::deliver: JNI delivery contract incomplete; releasing frame reference");
        rf->unref();
        return;
    }

    // --- Build the UvcFrame wrapper -------------------------------------
    jobject byte_buffer = env->NewDirectByteBuffer(rf->data(), static_cast<jlong>(rf->dataBytes()));
    if (byte_buffer == nullptr || env->ExceptionCheck()) {
        env->ExceptionClear();
        rf->unref();  // the caller's reference; onFrame() was never invoked
        LOGE("ConsumerEntry::deliver: NewDirectByteBuffer failed; released frame reference");
        return;
    }

    const jlong frame_number = static_cast<jlong>(rf->frame->sequence);
    const struct timeval* ts = &rf->frame->capture_time;
    const jlong timestamp_ns =
        static_cast<jlong>(ts->tv_sec) * 1000000000LL + static_cast<jlong>(ts->tv_usec) * 1000LL;

    jobject format_obj = g_ids.format_enum[static_cast<uint8_t>(rf->format())];
    jobject range_obj = g_ids.range_enum[static_cast<uint8_t>(rf->range())];
    // H264 (format_enum[4]) is rejected upstream in onLibuvcFrame and never
    // reaches deliver(); a null enum object would surface as a Java null.

    jobject uvc_frame = env->NewObject(g_ids.uvc_frame_cls, g_ids.uvc_frame_ctor,
                                        byte_buffer,
                                        static_cast<jint>(rf->width()),
                                        static_cast<jint>(rf->height()),
                                        format_obj,
                                        frame_number,
                                        timestamp_ns,
                                        range_obj,
                                        rf->keyFrame() ? JNI_TRUE : JNI_FALSE);
    if (uvc_frame == nullptr || env->ExceptionCheck()) {
        env->ExceptionClear();
        env->DeleteLocalRef(byte_buffer);
        rf->unref();  // the caller's reference; onFrame() was never invoked
        LOGE("ConsumerEntry::deliver: UvcFrame construction failed; released frame reference");
        return;
    }

    // --- Build the FrameToken (one token == one reference) ----------------
    jobject token = env->NewObject(g_ids.frame_token_cls, g_ids.frame_token_ctor,
                                    static_cast<jlong>(reinterpret_cast<intptr_t>(rf)));
    if (token == nullptr || env->ExceptionCheck()) {
        env->ExceptionClear();
        env->DeleteLocalRef(uvc_frame);
        env->DeleteLocalRef(byte_buffer);
        rf->unref();  // the caller's reference; onFrame() was never invoked
        LOGE("ConsumerEntry::deliver: FrameToken construction failed; released frame reference");
        return;
    }

    // --- Invoke onFrame -------------------------------------------------
    env->CallVoidMethod(java_consumer, on_frame_method, uvc_frame, token);
    if (env->ExceptionCheck()) {
        // The consumer threw. Log and clear; the token passed to onFrame()
        // owns the reference and may already have been handed to another
        // thread — it must NOT be released here.
        LOGE("ConsumerEntry::deliver: exception escaped onFrame(); cleared");
        env->ExceptionClear();
    }

    // Local refs are no longer needed: Java-side reachability (fields, the
    // token) governs the objects now.
    env->DeleteLocalRef(token);
    env->DeleteLocalRef(uvc_frame);
    env->DeleteLocalRef(byte_buffer);
}
