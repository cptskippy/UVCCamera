#include "utilbase.h"  // MUST precede FramePool.h -> RefFrame.h -> libuvc.h:
                       // libuvc_config.h (included from inside libuvc.h's extern
                       // "C" block) pulls in utilbase.h, giving getVM/setVM/getEnv
                       // C linkage if it arrives first.
#include "FramePool.h"

#include <cassert>
#include <cstdint>  // SIZE_MAX
#include <cstdlib>
#include <new>  // std::nothrow

namespace {

// Capacities are rounded up to a multiple of this so MJPEG frames of varying
// size (~100-400 KB) reuse the same buffers instead of reallocating constantly.
constexpr size_t kCapacityGranularity = 256 * 1024;

// Allocation alignment for frame data buffers.
constexpr size_t kDataAlignment = 64;

// Fail-fast allocation policy: FramePool's contract is "never returns null,"
// and acquired frames are handed to libuvc's transfer thread, where a NULL
// buffer would crash with no context. Every allocation failure is therefore
// logged and abort()ed — a diagnosable crash beats a silent SIGSEGV, and no
// C++ exception may escape across the libuvc C callback boundary anyway.
[[noreturn]] void allocation_failed(const char* what) {
    LOGE("FramePool: %s failed; aborting", what);
    abort();
}

size_t round_capacity(size_t bytes) {
    // Guard the rounding addition against size_t overflow. bytes would have to
    // exceed SIZE_MAX - (kCapacityGranularity - 1) (~18 exabytes on 64-bit) to
    // trigger this, which no UVC source produces, but the check keeps the
    // fail-fast policy airtight instead of relying on unreachable input.
    if (bytes > SIZE_MAX - (kCapacityGranularity - 1)) {
        allocation_failed("round_capacity overflow");
    }
    return ((bytes + kCapacityGranularity - 1) / kCapacityGranularity) * kCapacityGranularity;
}

} // namespace

// RefFrame::unref() -- defined here (not inline in the header) so that
// translation units including only RefFrame.h can call it; RefFrame.h
// forward-declares FramePool, and the recycle path needs the complete type.
void RefFrame::unref() {
    if (refcount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        pool->recycle(this);
    }
}

FramePool::FramePool(size_t pool_size)
    : pool_size_(pool_size) {
    // Reserve up front so recycle()'s push_back() never allocates (and never
    // throws std::bad_alloc) on the normal path. The pool never holds more than
    // pool_size_ frames, so this capacity is sufficient for the pool's entire
    // lifetime.
#if defined(__cpp_exceptions)
    // Exceptions-enabled build: a failure is logged and abort()ed, matching the
    // fail-fast policy used everywhere else in this file.
    try {
        pool_.reserve(pool_size);
    } catch (const std::bad_alloc&) {
        allocation_failed("vector reserve(pool_size_)");
    }
#else
    // Exceptions disabled (ndk-build default): a failed reserve calls
    // std::terminate -> abort, the same fail-fast outcome without the log line.
    pool_.reserve(pool_size);
#endif
}

FramePool::~FramePool() {
    std::lock_guard<std::mutex> lock(mutex_);
    // Debug invariant: the pool must outlive every frame acquired from it. A
    // non-zero count means a consumer still holds a frame that would later call
    // recycle() on this dangling pointer (use-after-free). See FramePool.h.
    assert(outstanding_frames_ == 0);
    for (RefFrame* rf : pool_) {
        deallocate(rf);
    }
    pool_.clear();
}

RefFrame* FramePool::allocate(size_t capacity) {
    RefFrame* rf = new (std::nothrow) RefFrame();
    if (rf == nullptr) {
        allocation_failed("new RefFrame");
    }
    rf->pool = this;

    // Zero-initialised uvc_frame_t allocated by the pool, not by libuvc.
    uvc_frame_t* frame = static_cast<uvc_frame_t*>(calloc(1, sizeof(uvc_frame_t)));
    if (frame == nullptr) {
        delete rf;
        allocation_failed("calloc(uvc_frame_t)");
    }
    rf->frame = frame;
    rf->capacity = capacity;

    // The pool owns the data buffer; nothing outside FramePool frees it.
    frame->data = aligned_alloc(kDataAlignment, capacity);
    if (frame->data == nullptr) {
        free(frame);
        delete rf;
        allocation_failed("aligned_alloc(frame data)");
    }
    frame->data_bytes = 0;
    // library_owns_data = 0: no libuvc helper ever frees or reallocates this
    // buffer (see uvc_frame_t in the vendored fork).
    frame->library_owns_data = 0;

    return rf;
}

void FramePool::deallocate(RefFrame* rf) {
    if (rf->frame != nullptr) {
        free(rf->frame->data);
        rf->frame->data = nullptr;
        free(rf->frame);
        rf->frame = nullptr;
    }
    delete rf;
}

RefFrame* FramePool::acquire(size_t min_capacity) {
    // acquire(0) is a degenerate request (a frame cannot hold data). Normalize
    // it to the minimum allocation size rather than rejecting it, so a 0-byte
    // request cannot crash the process and still yields a usable buffer.
    if (min_capacity == 0) {
        min_capacity = kCapacityGranularity;
    }
    const size_t capacity = round_capacity(min_capacity);
    std::lock_guard<std::mutex> lock(mutex_);

    RefFrame* rf = nullptr;
    if (!pool_.empty()) {
        // 1. Best fit: smallest idle frame whose capacity >= min_capacity.
        size_t best = pool_.size();
        for (size_t i = 0; i < pool_.size(); ++i) {
            if (pool_[i]->capacity >= capacity
                    && (best == pool_.size() || pool_[i]->capacity < pool_[best]->capacity)) {
                best = i;
            }
        }
        if (best < pool_.size()) {
            rf = pool_[best];
            pool_[best] = pool_.back();
            pool_.pop_back();
        } else {
            // 2. No idle frame fits: take the largest idle frame, free its
            // buffer, and allocate one of the required capacity (the struct is
            // kept). This keeps mixed sizes from filling the pool with frames
            // too small to reuse.
            size_t largest = 0;
            for (size_t i = 1; i < pool_.size(); ++i) {
                if (pool_[i]->capacity > pool_[largest]->capacity) {
                    largest = i;
                }
            }
            rf = pool_[largest];
            pool_[largest] = pool_.back();
            pool_.pop_back();
            free(rf->frame->data);
            rf->frame->data = aligned_alloc(kDataAlignment, capacity);
            if (rf->frame->data == nullptr) {
                allocation_failed("aligned_alloc(frame resize)");
            }
            rf->capacity = capacity;
        }
    }
    // 3. Pool was empty: allocate() above covers the fresh-frame case.
    if (rf == nullptr) {
        rf = allocate(capacity);
    }

    // 4. refcount = 1; reset metadata to defaults. Callers set
    // frame->data_bytes (valid length), width, height, format_tag and
    // sequence themselves after acquiring.
    rf->refcount.store(1, std::memory_order_relaxed);
    rf->frame->data_bytes = 0;
    rf->frame->width = 0;
    rf->frame->height = 0;
    rf->frame->sequence = 0;
    rf->format_tag = FrameFormat::YUYV;
    rf->color_range = ColorRange::LIMITED;
    rf->is_key_frame = true;
    outstanding_frames_++;  // frame is now checked out (debug invariant)

    return rf;
}

void FramePool::recycle(RefFrame* rf) {
    assert(rf->refcount.load(std::memory_order_relaxed) == 0);
    std::lock_guard<std::mutex> lock(mutex_);
    outstanding_frames_--;  // frame is no longer checked out (debug invariant)
    if (pool_.size() < pool_size_) {
        pool_.push_back(rf);
    } else {
        // Excess frames allocated during bursts are freed, not hoarded.
        deallocate(rf);
    }
}

void FramePool::trim() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (RefFrame* rf : pool_) {
        deallocate(rf);
    }
    pool_.clear();
}
