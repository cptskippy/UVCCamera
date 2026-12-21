#pragma once
#include <atomic>
#include <cstdint>
#include <libuvc/libuvc.h>

class FramePool;

// Our own format tag. Never written into libuvc's uvc_frame_t::frame_format,
// which is libuvc's enum and has no RGBX or I420 values.
enum class FrameFormat : uint8_t {
    YUYV, MJPEG, RGBX, I420,
    H264    // reserved; not implemented. onLibuvcFrame() rejects it today.
};
enum class ColorRange : uint8_t { FULL, LIMITED };

struct RefFrame {
    uvc_frame_t*        frame        = nullptr;  // struct + buffer owned by FramePool
    size_t              capacity     = 0;        // allocated bytes of frame->data
    FrameFormat         format_tag   = FrameFormat::YUYV;
    ColorRange          color_range  = ColorRange::LIMITED;  // meaningful for YUYV, I420
    bool                is_key_frame = true;                 // true for every current format
    // Authoritative 64-bit frame number, assigned by FramePipeline in arrival
    // order. Independent of libuvc's uint32 uvc_frame_t::sequence (architecture
    // review finding: frame numbering must not depend on that field). This is
    // the value Java consumers see (UvcFrame.frameNumber, a long); derived
    // frames copy it verbatim. frame->sequence mirrors it truncated to uint32
    // for libuvc compatibility only — never treat it as authoritative.
    uint64_t            frame_number = 0;
    std::atomic<int>    refcount     {0};
    FramePool*          pool         = nullptr;

    // Increment ref count unconditionally. Call only when you know the
    // frame is already live (i.e. you hold another reference).
    void ref() {
        refcount.fetch_add(1, std::memory_order_relaxed);
    }

    // Atomic CAS retain. Returns true and increments ref count only if
    // count > 0. Returns false if count is already zero -- the frame is
    // dead and must not be accessed. Safe to call concurrently with
    // unref() from another thread.
    bool tryRef() {
        int current = refcount.load(std::memory_order_acquire);
        while (current > 0) {
            if (refcount.compare_exchange_weak(
                    current, current + 1,
                    std::memory_order_acq_rel,
                    std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    // Decrement ref count. Recycles to pool when count reaches zero.
    // Safe to call from any thread.
    void unref();

    // Accessors.
    // dataBytes() is the length of the VALID payload (frame->data_bytes).
    // capacity is the size of the allocation. They are different things:
    // MJPEG payload length varies per frame; the buffer does not shrink.
    // Never use dataBytes() as a capacity check.
    uint8_t*     data()      const { return static_cast<uint8_t*>(frame->data); }
    size_t       dataBytes() const { return frame->data_bytes; }
    int          width()     const { return frame->width; }
    int          height()    const { return frame->height; }
    FrameFormat  format()    const { return format_tag; }
    ColorRange   range()     const { return color_range; }
    bool         keyFrame()  const { return is_key_frame; }
};
