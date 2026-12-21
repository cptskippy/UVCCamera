#pragma once
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Opaque frame handle. Obtain from FrameToken.nativeHandle (cast long -> void*).
typedef void* UvcFrameHandle;

// Data access -- valid while at least one reference exists.
const void* uvccamera_frame_data(UvcFrameHandle handle);
size_t      uvccamera_frame_size(UvcFrameHandle handle);
int         uvccamera_frame_width(UvcFrameHandle handle);
int         uvccamera_frame_height(UvcFrameHandle handle);

// Reference management.
// tryRetain: returns true and increments ref count, or returns false if
//            ref count is already zero. Never increments a zero count.
bool        uvccamera_frame_try_retain(UvcFrameHandle handle);
void        uvccamera_frame_release(UvcFrameHandle handle);

#ifdef __cplusplus
}
#endif
