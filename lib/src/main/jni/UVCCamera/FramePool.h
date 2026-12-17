#pragma once
#include <cstddef>
#include <mutex>
#include <vector>

#include "RefFrame.h"

class FramePool {
public:
    explicit FramePool(size_t pool_size = 8);
    ~FramePool();

    // Acquire a RefFrame with refcount = 1 and a buffer of at least
    // `min_capacity` bytes. Never returns null; never blocks on consumers.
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
    // allocate(): new RefFrame + uvc_frame_t + data buffer.
    // deallocate(): frees all three.
    RefFrame* allocate(size_t capacity);
    void deallocate(RefFrame* rf);
};

// RefFrame::unref() is defined in FramePool.cpp (external linkage) so that
// translation units including only RefFrame.h can call it: RefFrame.h
// forward-declares FramePool, and the recycle path needs the complete type.
