#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <libuvc/libuvc.h>  // uvc_frame_t

#include "ConsumerEntry.h"  // ConsumerEntry, DeliveryPolicy
#include "FramePool.h"      // FramePool, RefFrame
#include "RefFrame.h"       // FrameFormat, ColorRange

class TransformStage;

// Bounded entry queue + capture thread + format routing (design Decisions 4
// and 5). Raw libuvc frames are copied once into pool RefFrames, queued, and
// delivered to registered consumers according to each consumer's accepted
// formats and delivery policy. Derived formats are produced by the
// TransformStage on its own thread — the capture thread never decodes.
class FramePipeline {
public:
    explicit FramePipeline(FramePool& pool, size_t queue_depth = 8);
    ~FramePipeline();

    // Called from JNI entry points; env is the calling thread's JNIEnv*.
    void addConsumer(std::shared_ptr<ConsumerEntry> consumer);
    // Matches by object identity using env->IsSameObject (see ConsumerEntry).
    // After this returns the consumer receives no NEW deliveries, but one
    // onFrame() already in progress on the capture thread may still complete.
    void removeConsumer(JNIEnv* env, jobject consumer);

    // libuvc callback thread — must return immediately.
    // Performs one copy into a pool RefFrame and pushes it on the entry queue
    // while the pipeline is running. A callback racing with stop() (or arriving
    // after it) has its frame recycled immediately — it is never enqueued, so
    // shutdown cannot leave outstanding frames or cause use-after-free.
    void onLibuvcFrame(const uvc_frame_t* frame);

    void start();
    // Blocks until the capture thread exits; frees queued frames.
    // Contract (architecture review finding): the JNI layer must stop the
    // libuvc source (uvc_stop_streaming) before calling stop(). libuvc
    // callbacks may still arrive concurrently with, or after, stop() — a
    // callback that observes the pipeline not running is recycled immediately
    // and never enqueued, so once stop() returns the entry queue is empty and
    // stays empty until start(). No frame is ever enqueued after shutdown.
    void stop();

    uint64_t droppedFrames() const { return dropped_frames_.load(); }
    uint64_t transformDroppedFrames() const;       // from the transform stage
    // Decode/conversion failures counted by the transform stage (corrupt
    // frames, unsupported subsampling). Such frames are skipped for decoded
    // consumers; raw consumers are unaffected.
    uint64_t transformFailureCount() const;
    // Frames rejected by onLibuvcFrame() because their libuvc format is not
    // supported (anything other than YUYV/UNCOMPRESSED/MJPEG, e.g. H.264).
    uint64_t unsupportedFrames() const { return unsupported_frames_.load(); }

    // Copy of the consumer list, taken under consumers_mutex_. Used by the
    // capture thread and by TransformStage; delivery happens outside the lock.
    std::vector<std::shared_ptr<ConsumerEntry>> snapshotConsumers();
    void setYuyvColorRange(ColorRange r) { yuyv_color_range_.store(r); }

    // The transform stage's queue depth depends on the native frame size:
    // 32 for MJPEG (hundreds of KB per frame), 8 for YUYV (~4 MB at 1080p).
    // Call before start(); the JNI layer invokes it when the camera format
    // is negotiated. Default depth: 8.
    void setCameraFormat(FrameFormat f);

private:
    FramePool&     pool_;
    const size_t   queue_depth_;

    std::mutex              queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<RefFrame*>   queue_;            // oldest at front
    bool                    running_ = false;  // guarded by queue_mutex_

    std::atomic<int64_t>    frame_counter_{0}; // monotonically increasing frame number
    std::atomic<uint64_t>   dropped_frames_{0};
    std::atomic<uint64_t>   unsupported_frames_{0};

    std::mutex                                  consumers_mutex_;
    std::vector<std::shared_ptr<ConsumerEntry>> consumers_;

    std::unique_ptr<TransformStage> transform_stage_;   // own thread; created in start()
    std::atomic<ColorRange>         yuyv_color_range_{ColorRange::LIMITED};  // setYuyvColorRange()
    size_t                          transform_depth_ = 8;  // setCameraFormat()

    std::thread capture_thread_;
    void captureLoop();
    // env is the capture thread's JNIEnv* (null on host builds with no JVM);
    // the design-doc sketch omits it, but dispatch needs it to reach deliver().
    void dispatch(RefFrame* rf, bool is_newest, JNIEnv* env);
};
