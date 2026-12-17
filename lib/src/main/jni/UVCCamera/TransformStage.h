#pragma once

#include <turbojpeg.h>  // tjhandle

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

#include "ConsumerEntry.h"  // ConsumerEntry, DeliveryPolicy
#include "FramePool.h"      // FramePool, RefFrame
#include "RefFrame.h"       // FrameFormat, ColorRange

class FramePipeline;

namespace detail {

// Which derived format (if any) a consumer gets from a native format
// (design Decision 4). NONE: the consumer is served the native format in
// dispatch pass 1, or receives nothing at all.
enum class DerivedTarget { NONE, I420, RGBX };

// MJPEG->I420, MJPEG->RGBX, YUYV->I420 are true; all else false.
inline bool canDerive(FrameFormat from, FrameFormat to) {
    if (from == FrameFormat::MJPEG)
        return to == FrameFormat::I420 || to == FrameFormat::RGBX;
    if (from == FrameFormat::YUYV)
        return to == FrameFormat::I420;
    return false;
}

inline DerivedTarget derivedTarget(const ConsumerEntry& c, FrameFormat native) {
    if (c.accepts(native)) return DerivedTarget::NONE;
    if (c.accepts(FrameFormat::I420) && canDerive(native, FrameFormat::I420))
        return DerivedTarget::I420;
    if (c.accepts(FrameFormat::RGBX) && canDerive(native, FrameFormat::RGBX))
        return DerivedTarget::RGBX;
    return DerivedTarget::NONE;
}

}  // namespace detail

// Produces I420 and RGBX frames from native frames on its own thread
// (replaces the old MjpegDecodeStage). Queued frames are the NATIVE ones:
// small for MJPEG (hundreds of KB), large for YUYV (~4 MB at 1080p) —
// FramePipeline therefore passes a depth of 32 for an MJPEG camera and 8
// for a YUYV camera. A queue that fills means conversion is slower than the
// camera; the drops are counted and appear as frameNumber gaps.
class TransformStage {
public:
    TransformStage(FramePool& pool, FramePipeline& owner, size_t queue_depth);
    ~TransformStage();

    void start();
    void stop();                       // joins the thread; unrefs queued frames

    // Capture thread. Takes its OWN reference (native->ref()); the caller
    // keeps its reference. If the queue is full, drops the oldest queued
    // frame (unref), counts it in droppedFrames(), and never blocks.
    void submit(RefFrame* native);

    uint64_t droppedFrames() const { return dropped_.load(); }
    // Decode/conversion failures (corrupt JPEG, unsupported subsampling).
    // A bad frame is skipped for decoded consumers; raw consumers are
    // unaffected.
    uint64_t failureCount() const { return failures_.load(); }

private:
    FramePool&            pool_;
    FramePipeline&        owner_;      // for the consumer snapshot
    const size_t          queue_depth_;
    std::mutex            mutex_;
    std::condition_variable cv_;
    std::deque<RefFrame*> queue_;
    std::thread           thread_;
    std::atomic<bool>     running_{false};
    tjhandle              tj_ = nullptr;   // libjpeg-turbo, thread-confined
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> failures_{0};

    void loop();
    RefFrame* toI420(const RefFrame* src);  // nullptr on failure; refcount 1
    RefFrame* toRgbx(const RefFrame* src);  // nullptr on failure; refcount 1
};
