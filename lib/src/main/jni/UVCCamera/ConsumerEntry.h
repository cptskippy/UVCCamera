#pragma once

#include <jni.h>
#include <cstdint>

#include "RefFrame.h"  // FrameFormat

// Consumer delivery policy (design Decision 5).
//   LATEST — receives only the newest frame in the entry queue; stale frames
//            are skipped, so a preview decode is never spent on a frame that
//            is about to be superseded.
//   ALL    — receives every frame in order while the entry queue does not
//            overflow. Consumers with this policy must return fast from
//            onFrame().
enum class DeliveryPolicy : uint8_t { LATEST, ALL };

// JNI wrapper around one registered Java UvcFrameConsumer.
//
// accepted_mask and policy are read from the Java consumer ONCE — by
// nativeAddConsumer on the calling thread — and cached here. They are never
// queried per frame.
//
// Owned by std::shared_ptr: FramePipeline::dispatch() snapshots the consumer
// list under consumers_mutex_ and delivers outside the lock, so an entry can
// be removed while a snapshot is still being delivered to. The shared_ptr
// keeps the entry — and its global ref — alive until every delivery using
// the snapshot finishes; the destructor then calls DeleteGlobalRef.
struct ConsumerEntry {
    jobject       java_consumer;     // JNI GLOBAL ref, owned by this entry
    jmethodID     on_frame_method;  // cached; NULL while the Java interface
                                    // does not yet expose onFrame() (Task 4)
    JavaVM*       jvm;
    uint8_t       accepted_mask;     // bit per FrameFormat
    DeliveryPolicy policy;            // from deliveryPolicy()

    ConsumerEntry(JNIEnv* env, jobject consumer, jmethodID m, JavaVM* vm,
                  uint8_t mask, DeliveryPolicy pol)
        : java_consumer(env->NewGlobalRef(consumer)), on_frame_method(m), jvm(vm),
          accepted_mask(mask), policy(pol) {}

    bool accepts(FrameFormat f) const { return (accepted_mask & (1u << uint8_t(f))) != 0; }

    // Runs on whichever thread drops the last shared_ptr (capture thread,
    // the thread that called removeConsumer, or pipeline teardown). All of
    // those are JVM-attached threads; obtain env with jvm->GetEnv(), and
    // attach temporarily only if it returns JNI_EDETACHED.
    ~ConsumerEntry();

    // Deliver rf to the Java consumer as a UvcFrame + FrameToken.
    // rf's refcount has ALREADY been incremented for this consumer by the
    // caller (FramePipeline::dispatch or TransformStage::loop).
    //
    // Ownership: if delivery cannot be completed before onFrame() is invoked
    // (missing JNI ids, JNI failure), this releases the caller's reference so
    // the frame cannot leak. If an exception escapes onFrame(), it is logged
    // and cleared; the reference is NOT released here — the FrameToken passed
    // to onFrame() owns it and may already have been handed to another thread.
    void deliver(RefFrame* rf, JNIEnv* env) const;

    // Identity comparison. MUST use IsSameObject: a global ref stored here
    // and the local ref passed into removeConsumer are different reference
    // types, and the JNI spec does not guarantee they compare equal as raw
    // pointers (on ART they do not). Raw pointer comparison would make
    // removeConsumer silently never match, leaving the consumer registered
    // and receiving frames forever.
    bool matches(JNIEnv* env, jobject other) const {
        return env->IsSameObject(java_consumer, other) == JNI_TRUE;
    }
};
