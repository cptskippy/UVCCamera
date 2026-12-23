#pragma once
#include <cstddef>
#include <mutex>
#include <vector>

#include "RefFrame.h"

// FramePool owns a fixed set of reference-counted frame buffers.
//
// Lifecycle invariant: the pool must outlive every frame acquired from it.
// A RefFrame holds a raw pointer back to its owning pool (RefFrame::pool);
// if the pool is destroyed while a consumer still holds a frame, the eventual
// unref() calls pool->recycle() through a dangling pointer (use-after-free).
// Debug builds enforce this with an internal checked-out-frame counter that
// ~FramePool() asserts on. That counter is a debug invariant only — it is not
// the public outstanding-frames metric (design Task 6).
class FramePool {
public:
    explicit FramePool(size_t pool_size = 8);
    ~FramePool();

    // Acquire a RefFrame with refcount = 1 and a buffer of at least
    // `min_capacity` bytes. Never returns null; never blocks on consumers.
    // acquire(0) is normalized to the minimum allocation size (a 0-byte frame
    // cannot hold data, and rejecting it would abort the process).
    // An allocation failure is fatal by design: it is logged and abort()ed
    // (fail-fast) rather than returning null or throwing a C++ exception
    // across the libuvc C callback boundary.
    // Resets width/height/data_bytes/sequence/format_tag/color_range/is_key_frame to defaults.
    RefFrame* acquire(size_t min_capacity);

    // Called by RefFrame::unref() when refcount reaches zero.
    // Asserts refcount == 0 (debug build).
    void recycle(RefFrame* rf);

    // Free every pooled (idle) frame. Call from stopStreaming() and on format
    // change so a switch to a smaller format does not keep multi-megabyte
    // buffers around. Frames currently held by consumers are unaffected;
    // they are freed when they recycle (the pool is empty or full-sized).
    void trim();

private:
    std::mutex              mutex_;
    std::vector<RefFrame*>  pool_;       // idle frames only
    size_t                  pool_size_;
    // Debug-build invariant only: number of frames currently checked out
    // (acquired but not yet recycled), guarded by mutex_. ~FramePool() asserts
    // it is zero, catching a pool destroyed while consumers still hold frames.
    // Not the public Task 6 outstanding-frames metric.
    size_t                  outstanding_frames_ = 0;
    // allocate(): new RefFrame + uvc_frame_t + data buffer.
    // deallocate(): frees all three.
    RefFrame* allocate(size_t capacity);
    void deallocate(RefFrame* rf);
};

// RefFrame::unref() is defined in FramePool.cpp (external linkage) so that
// translation units including only RefFrame.h can call it: RefFrame.h
// forward-declares FramePool, and the recycle path needs the complete type.
