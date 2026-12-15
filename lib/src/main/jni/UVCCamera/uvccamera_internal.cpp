#include "uvccamera/uvccamera.h"
#include "RefFrame.h"

// This is the only file that casts UvcFrameHandle -> RefFrame*. All other
// consumer-facing code uses the C API functions from uvccamera.h.
static RefFrame* toRefFrame(UvcFrameHandle h) {
    return static_cast<RefFrame*>(h);
}

const void* uvccamera_frame_data(UvcFrameHandle h) {
    return toRefFrame(h)->data();
}

size_t uvccamera_frame_size(UvcFrameHandle h) {
    return toRefFrame(h)->dataBytes();
}

int uvccamera_frame_width(UvcFrameHandle h) {
    return toRefFrame(h)->width();
}

int uvccamera_frame_height(UvcFrameHandle h) {
    return toRefFrame(h)->height();
}

bool uvccamera_frame_try_retain(UvcFrameHandle h) {
    return toRefFrame(h)->tryRef();
}

void uvccamera_frame_release(UvcFrameHandle h) {
    toRefFrame(h)->unref();
}
