#include "utilbase.h"  // MUST precede libuvc.h: libuvc_config.h (included from
                       // inside libuvc.h's extern "C" block) pulls in utilbase.h,
                       // giving getVM/setVM/getEnv C linkage if it arrives first.
#include "FramePipeline.h"

#include <cstdio>
#include <cstring>  // memcpy

#include "TransformStage.h"

FramePipeline::FramePipeline(FramePool& pool, size_t queue_depth)
    : pool_(pool), queue_depth_(queue_depth) {}

FramePipeline::~FramePipeline() { stop(); }

void FramePipeline::addConsumer(std::shared_ptr<ConsumerEntry> consumer) {
    std::lock_guard<std::mutex> lock(consumers_mutex_);
    consumers_.push_back(std::move(consumer));
}

void FramePipeline::removeConsumer(JNIEnv* env, jobject consumer) {
    std::lock_guard<std::mutex> lock(consumers_mutex_);
    for (auto it = consumers_.begin(); it != consumers_.end(); ++it) {
        if ((*it)->matches(env, consumer)) {
            consumers_.erase(it);
            break;
        }
    }
    // Do NOT delete the global ref here — the entry's destructor does that
    // when the last owner (this vector, an in-flight dispatch snapshot, or
    // the transform stage) lets go.
}

void FramePipeline::setCameraFormat(FrameFormat f) {
    // Queued native frames: small for MJPEG (hundreds of KB), large for YUYV
    // (~4 MB at 1080p). Deeper transform queue for the small frames.
    transform_depth_ = (f == FrameFormat::MJPEG) ? 32 : 8;
}

void FramePipeline::onLibuvcFrame(const uvc_frame_t* frame) {
    // Map libuvc's format to our tag. Never store our tag in libuvc's field.
    FrameFormat tag;
    switch (frame->frame_format) {
        case UVC_FRAME_FORMAT_YUYV:
        case UVC_FRAME_FORMAT_UNCOMPRESSED:  // carrying YUY2
            tag = FrameFormat::YUYV;
            break;
        case UVC_FRAME_FORMAT_MJPEG:
            tag = FrameFormat::MJPEG;
            break;
        default:
            // Unsupported (including H.264): drop, count, never queue.
            unsupported_frames_.fetch_add(1, std::memory_order_relaxed);
            return;
    }

    RefFrame* rf = pool_.acquire(frame->data_bytes);
    memcpy(rf->data(), frame->data, frame->data_bytes);
    rf->frame->data_bytes = frame->data_bytes;   // VALID length, not capacity
    rf->frame->width = frame->width;
    rf->frame->height = frame->height;
    rf->frame->capture_time = frame->capture_time;
    rf->format_tag = tag;
    rf->color_range = (tag == FrameFormat::YUYV)
                          ? yuyv_color_range_.load(std::memory_order_relaxed)
                          : ColorRange::FULL;      // JPEG is JFIF full range
    rf->is_key_frame = true;
    // Authoritative 64-bit frame number (architecture review finding: frame
    // numbering must be independent of libuvc's uint32 sequence field). The
    // libuvc field still carries the truncated value for compatibility; only
    // RefFrame::frame_number is authoritative, and derived frames copy it.
    const uint64_t frame_number =
        static_cast<uint64_t>(frame_counter_.fetch_add(1, std::memory_order_relaxed));
    rf->frame_number = frame_number;
    rf->frame->sequence = static_cast<uint32_t>(frame_number);

    RefFrame* displaced = nullptr;
    bool enqueued = false;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        // Shutdown check under the same mutex as the push (architecture review
        // finding): a libuvc callback racing with stop() either enqueues before
        // stop() clears running_ (stop()'s drain then frees it) or observes
        // !running_ here and is rejected. After stop() returns the entry queue
        // is empty and stays empty until start().
        if (running_) {
            if (queue_.size() >= queue_depth_) {
                displaced = queue_.front();
                queue_.pop_front();
                dropped_frames_.fetch_add(1, std::memory_order_relaxed);
            }
            queue_.push_back(rf);
            enqueued = true;
        }
    }
    if (!enqueued) {
        // Late callback racing with (or following) shutdown: recycle the frame
        // immediately — it must not leak and must not be enqueued.
        rf->unref();
        return;
    }
    queue_cv_.notify_one();
    if (displaced != nullptr) {
        // AFTER releasing queue_mutex_: unref() may call FramePool::recycle(),
        // which takes the pool's own mutex. The libuvc callback must keep its
        // hold time on queue_mutex_ to a push and a pop.
        displaced->unref();
    }
}

void FramePipeline::captureLoop() {
    // Attach to the JVM so deliveries can call into Java. getVM() is null in
    // host harness builds (no JVM); deliveries then degrade gracefully.
    JavaVM* vm = getVM();
    JNIEnv* env = nullptr;
    bool attached = false;
    if (vm != nullptr && JNI_ATTACH(vm, &env) == JNI_OK && env != nullptr) {
        attached = true;
    }

    for (;;) {
        RefFrame* rf = nullptr;
        bool is_newest = false;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [this] { return !queue_.empty() || !running_; });
            if (!running_) break;
            rf = queue_.front();
            queue_.pop_front();
            is_newest = queue_.empty();   // nothing newer is waiting
        }

        // The capture thread owns exactly one reference to rf (refcount >= 1).
        dispatch(rf, is_newest, env);
        rf->unref();   // release the capture thread's own reference
    }

    if (attached) vm->DetachCurrentThread();
}

void FramePipeline::dispatch(RefFrame* rf, bool is_newest, JNIEnv* env) {
    auto consumers = snapshotConsumers();
    const FrameFormat native = rf->format();

    // Pass 1 — native-format deliveries, first so raw consumers (recorder,
    // stills) are never delayed by decode.
    for (const auto& c : consumers) {
        const bool wants = (c->policy == DeliveryPolicy::ALL) || is_newest;
        if (wants && c->accepts(native)) {
            rf->ref();                  // the consumer's one reference
            c->deliver(rf, env);
        }
    }

    // Pass 2 — derived formats. The capture thread NEVER decodes or converts;
    // it only hands the frame to the transform stage, which has its own
    // thread. submit() takes its own reference.
    bool needs_derived = false;
    for (const auto& c : consumers) {
        if (detail::derivedTarget(*c, native) != detail::DerivedTarget::NONE) {
            needs_derived = true;
            break;
        }
    }
    if (needs_derived && transform_stage_ != nullptr) {
        transform_stage_->submit(rf);
    }

    // A consumer that accepts neither the native format nor a producible
    // decode receives nothing (warned about at startStreaming() — Task 4).
}

std::vector<std::shared_ptr<ConsumerEntry>> FramePipeline::snapshotConsumers() {
    std::lock_guard<std::mutex> lock(consumers_mutex_);
    return consumers_;   // copy; delivery happens outside the lock
}

void FramePipeline::start() {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (running_) return;   // safe to call multiple times
    running_ = true;
    if (transform_stage_ == nullptr) {
        transform_stage_.reset(new TransformStage(pool_, *this, transform_depth_));
    }
    transform_stage_->start();
    capture_thread_ = std::thread(&FramePipeline::captureLoop, this);
    queue_cv_.notify_one();
}

void FramePipeline::stop() {
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        running_ = false;
    }
    queue_cv_.notify_one();
    if (capture_thread_.joinable()) capture_thread_.join();

    // Free queued frames. Runs even when stop() is called again after the
    // pipeline was already stopped (idempotent): frames pushed by a late
    // onLibuvcFrame() race are recycled here or by the next stop()/destructor.
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        while (!queue_.empty()) {
            queue_.front()->unref();
            queue_.pop_front();
        }
    }

    if (transform_stage_ != nullptr) transform_stage_->stop();

    // Design: trim on streaming shutdown so a later switch to a smaller
    // format does not keep multi-megabyte buffers around. Idle frames are
    // freed; frames held by consumers are unaffected and recycle into the
    // emptied pool when released.
    pool_.trim();
}

uint64_t FramePipeline::transformDroppedFrames() const {
    return transform_stage_ != nullptr ? transform_stage_->droppedFrames() : 0;
}

uint64_t FramePipeline::transformFailureCount() const {
    return transform_stage_ != nullptr ? transform_stage_->failureCount() : 0;
}
