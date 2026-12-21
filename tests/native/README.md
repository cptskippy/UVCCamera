# Native host tests

Host-side acceptance tests for the native frame layer. They compile the real
library sources (`FramePool.cpp`, `FramePipeline.cpp`, `TransformStage.cpp`,
`ConsumerEntry.cpp`, `uvccamera_internal.cpp`) with a host toolchain and embed
a real JVM — the JNI delivery path is part of what is under test. No Android
device required.

## Requirements

- C++17 compiler (gcc or clang with ASan/TSan support)
- A JDK: `jni.h` is pulled in transitively via
  `libuvc_config.h -> utilbase.h`. Set `JAVA_HOME` if `javac` is not on `PATH`.

## Running

```shell
make check        # Task 2: build + run under ASan+UBSan
make check-tsan   # Task 2: build + run under ThreadSanitizer
make check3        # Task 3: build + run under ASan+UBSan
make check3-tsan  # Task 3: build + run under ThreadSanitizer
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

`test_task3.cpp` exercises the pipeline acceptance criteria:

- start/stop idempotence and clean restart; frame numbering continues
- stop() recycles everything queued; delivered + dropped + drained closes
- Routing: YUYV/MJPEG raw passthrough is byte-identical and contiguous
- MJPEG -> I420: 4:2:0 pixel-identical; 4:2:2/4:4:4/4:4:0 chroma box-averaged
  (verified against an independent reduction); JPEG reports FULL range
- YUYV -> I420 with the camera's configured color range propagated
- I420 preferred over RGBX for consumers accepting both
- One decode shared by multiple consumers of the same derived format
  (identical native handle per frame number)
- Silent consumer (accepts nothing producible) receives nothing
- Odd dimensions: plane sizes exact, values correct
- Transform-queue overflow under load: raw consumer stays contiguous,
  drops counted
- Entry-queue overflow drops the oldest frames and counts them
- 10k-frame ALL consumer: contiguous frame numbers, zero drops
- LATEST policy with a slow consumer: never out of order
- Zero consumers: every frame recycled, pool bounded
- Refcount peaks at exactly 3 during dispatch (capture thread + one per
  consumer); tryRef/unref race sound (TSan build)
- add/remove while streaming; corrupt frames skipped for decoded consumers
  (counted), raw consumers unaffected; simulated disconnect: pool stays
  bounded
- Authoritative 64-bit frame number end to end: counter starts at exactly
  2^32 so any 32-bit truncation would wrap; native and derived (YUYV->I420)
  deliveries carry the full value through JNI into Java (long)
- libuvc callback racing shutdown: four producer threads storming
  onLibuvcFrame() while the pipeline stops mid-stream — nothing is enqueued
  after stop() returns, no frame is left outstanding (TSan build verifies the
  queue_mutex_/running_ handshake)
- JNI delivery contract lifecycle: Java-originated startup init
  (TestConsumer.initFrameDelivery, the UVCCamera.open() analog), delivery via
  cached ids only, shutdown release degrades gracefully without leaking,
  re-init restores delivery
- LATEST policy guarantee (documented in ConsumerEntry.h): newest frame of
  the queue that delivers it, judged at dequeue time — the entry queue for
  native delivery, the transform stage's queue for derived delivery; the two
  queues are independent, so freshness is per delivery path

Under ThreadSanitizer the run may report data races inside `libjvm.so`
(JVM-internal inline-cache / thread-teardown machinery). Those are false
positives inherent to JNI native threads under TSan and cannot be fixed from
library code; the check counts are the signal.
