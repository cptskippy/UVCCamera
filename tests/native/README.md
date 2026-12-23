# Native host tests

Host-side acceptance tests for the native frame layer. They compile the real
library sources (`FramePool.cpp`, `uvccamera_internal.cpp`) with a host
toolchain — no Android device required.

## Requirements

- C++17 compiler (gcc or clang with ASan/TSan support)
- A JDK: `jni.h` is pulled in transitively via
  `libuvc_config.h -> utilbase.h`. Set `JAVA_HOME` if `javac` is not on `PATH`.

## Running

```shell
make check        # build + run under ASan+UBSan
make check-tsan   # build + run under ThreadSanitizer
make clean
```

## Coverage

`test_task2.cpp` exercises the frame-layer acceptance criteria:

- RefFrame refcount lifecycle (`ref`/`tryRef`/`unref`, recycle on zero)
- `tryRef()` racing `unref()` — never increments a zero count (TSan build)
- FramePool debug assert fires when a referenced frame is recycled
- FramePool destructor debug assert fires when frames are still checked out
- `acquire(0)` normalized to the minimum allocation size
- Capacity rounding (256 KiB granularity) and grow-in-place for oversized requests
- Alternating 2 vs 4 bytes/pixel 1080p frames: idle never exceeds pool size, no leaks
- `trim()` frees idle buffers without touching held frames
- The public C API (`uvccamera_frame_*`) end to end
