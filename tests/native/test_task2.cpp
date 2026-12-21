// Host acceptance harness for the native frame layer (design Task 2:
// RefFrame / FramePool / public C API). Compiles the real library sources
// against a host toolchain — see the Makefile in this directory.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
#include <algorithm>
#include <sys/wait.h>
#include <unistd.h>

// Observation trick: expose FramePool::pool_ for white-box assertions.
#define private public
#include "FramePool.h"
#undef private
#include "uvccamera/uvccamera.h"

static int failures = 0;
static void check(bool ok, const char* name) {
    printf("%s: %s\n", ok ? "ok  " : "FAIL", name);
    if (!ok) failures++;
}

// Criterion: acquire() -> ref() -> unref() recycles correctly;
// ref x3 -> three unrefs recycle on the last only.
static void test_refcount_lifecycle() {
    FramePool pool(8);
    RefFrame* rf = pool.acquire(1024);
    check(rf != nullptr && rf->refcount.load() == 1, "acquire: refcount=1");
    check(pool.pool_.size() == 0, "acquire: removed from idle");
    check(rf->capacity >= 1024 && rf->capacity % (256 * 1024) == 0, "capacity rounded to 256 KiB multiple");

    rf->ref();
    check(rf->refcount.load() == 2, "ref(): count 2");
    rf->unref();
    check(rf->refcount.load() == 1 && pool.pool_.size() == 0, "unref to 1: no recycle");
    rf->unref();
    check(rf->refcount.load() == 0 && pool.pool_.size() == 1, "unref to 0: recycled");

    RefFrame* rf2 = pool.acquire(1024);
    check(rf2 == rf, "recycled frame is reused");
    check(pool.pool_.size() == 0, "re-acquire empties idle");
    rf2->unref();
    check(pool.pool_.size() == 1, "recycles again");

    // ref x3 -> three unrefs, recycle on the last only
    RefFrame* rf3 = pool.acquire(4096);
    rf3->ref(); rf3->ref(); rf3->ref();
    check(rf3->refcount.load() == 4, "ref x3: count 4");
    rf3->unref(); rf3->unref();
    check(rf3->refcount.load() == 2 && pool.pool_.size() == 0, "no recycle while count > 0");
    rf3->unref();
    check(rf3->refcount.load() == 1 && pool.pool_.size() == 0, "count 1: still no recycle");
    rf3->unref();
    check(rf3->refcount.load() == 0 && pool.pool_.size() == 1, "recycle on last unref");
}

// Criterion: tryRef() concurrent with unref(): never increments a zero count.
static void test_tryref_race() {
    FramePool pool(8);
    RefFrame* rf = pool.acquire(8192);  // count 1 = the test's own reference
    std::atomic<long> retains{0}, releases{0};
    std::atomic<bool> stop{false};
    std::atomic<bool> saw_nonpositive{false};

    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed)) {
                if (rf->tryRef()) {
                    retains.fetch_add(1, std::memory_order_relaxed);
                    if (rf->refcount.load(std::memory_order_relaxed) <= 0)
                        saw_nonpositive.store(true);
                    rf->unref();
                    releases.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    stop.store(true);
    for (auto& th : threads) th.join();

    check(!saw_nonpositive.load(), "race: count never zero/negative after successful tryRef");
    check(retains.load() == releases.load(), "race: retains == releases");
    check(rf->refcount.load() == 1, "race: count back to 1 (test's reference)");
    rf->unref();
    check(rf->refcount.load() == 0 && pool.pool_.size() == 1, "race: clean recycle afterwards");
}

// Criterion: debug-build assert on recycling a frame that is still referenced.
// (Note: a true double-recycle via unref() is structurally impossible — the
// atomic 1->0 transition fires exactly once. The assert catches premature
// recycle of a live frame, which is the failure mode it exists for.)
static void test_assert_on_premature_recycle() {
    pid_t pid = fork();
    if (pid == 0) {
        FramePool pool(8);
        RefFrame* rf = pool.acquire(1024);
        rf->ref();          // count 2 — frame is live
        pool.recycle(rf);   // misuse: must assert in debug builds
        printf("FAIL: assert did not fire\n");
        _exit(1);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, "premature recycle asserts (debug build)");
}

// Criterion: debug-build invariant fires when the pool is destroyed while a
// frame is still checked out. The pool must outlive every frame acquired from
// it; destroying it early leaves consumers holding a dangling FramePool* that
// would call recycle() on freed memory. Mirrors the fork/abort pattern of
// test_assert_on_premature_recycle.
static void test_destructor_invariant() {
    pid_t pid = fork();
    if (pid == 0) {
        {
            FramePool pool(8);
            pool.acquire(1024);  // checked out (refcount 1); never unref'd
            // ~FramePool() runs here: outstanding_frames_ == 1, must assert.
        }
        printf("FAIL: destructor invariant did not fire\n");
        _exit(1);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT,
          "pool destructor detects outstanding frames (debug build)");
}

// Criterion: acquire(0) is a degenerate request; it is normalized to the
// minimum allocation size (one 256 KiB granularity block) rather than
// rejected or left with an implementation-defined 0-byte buffer.
static void test_acquire_zero() {
    FramePool pool(8);
    RefFrame* rf = pool.acquire(0);
    check(rf != nullptr && rf->capacity == 256 * 1024,
          "acquire(0) normalized to minimum capacity");
    rf->unref();
    check(pool.pool_.size() == 1, "acquire(0) frame recycles normally");
}

// Criterion: acquire(n) returns capacity >= n; oversized request grows an idle
// frame in place (no use-after-free — verified by ASan).
static void test_capacity_growth() {
    FramePool pool(8);
    RefFrame* rf = pool.acquire(1000);
    size_t cap1 = rf->capacity;
    rf->unref();  // recycle
    RefFrame* rf2 = pool.acquire(10 * 1024 * 1024);
    check(rf2 == rf, "growth reuses the pooled struct");
    check(rf2->capacity >= 10u * 1024 * 1024, "capacity grew to fit");
    check(cap1 < rf2->capacity, "grown capacity larger");
    rf2->unref();
}

// Criterion: alternating 2 vs 4 bytes/pixel (1080p) never grows the pool
// beyond pool_size idle frames and does not leak (LSan at exit).
static void test_alternating_sizes() {
    FramePool pool(8);
    const size_t yuyv = 1920u * 1080u * 2u;
    const size_t rgbx = 1920u * 1080u * 4u;
    size_t max_idle = 0;
    for (int i = 0; i < 200; ++i) {
        RefFrame* a = pool.acquire(yuyv);
        a->frame->data_bytes = yuyv;
        a->frame->width = 1920;
        a->frame->height = 1080;
        max_idle = std::max(max_idle, pool.pool_.size());
        a->unref();
        RefFrame* b = pool.acquire(rgbx);
        max_idle = std::max(max_idle, pool.pool_.size());
        b->unref();
    }
    check(max_idle <= 8, "alternating sizes: idle never exceeds pool_size");
}

// Criterion: trim() frees all idle frames; held frames recycle normally after.
static void test_trim() {
    FramePool pool(8);
    std::vector<RefFrame*> held;
    for (int i = 0; i < 3; ++i) held.push_back(pool.acquire(1024));
    for (auto* rf : held) rf->unref();
    check(pool.pool_.size() == 3, "3 idle before trim");
    pool.trim();
    check(pool.pool_.size() == 0, "trim frees idle frames");

    RefFrame* h = pool.acquire(1024);  // fresh frame, held by consumer
    pool.trim();                        // must not touch it
    check(pool.pool_.size() == 0, "trim does not touch held frames");
    h->unref();
    check(pool.pool_.size() == 1, "held frame recycles after trim");
}

// Criterion: the C API behaves correctly through uvccamera_frame_*.
static void test_c_api() {
    FramePool pool(8);
    RefFrame* rf = pool.acquire(2048);
    rf->frame->data_bytes = 42;
    rf->frame->width = 640;
    rf->frame->height = 480;

    UvcFrameHandle h = static_cast<UvcFrameHandle>(static_cast<void*>(rf));
    check(uvccamera_frame_size(h) == 42, "C API: size");
    check(uvccamera_frame_width(h) == 640, "C API: width");
    check(uvccamera_frame_height(h) == 480, "C API: height");
    check(uvccamera_frame_data(h) == static_cast<const void*>(rf->data()), "C API: data pointer");

    check(uvccamera_frame_try_retain(h) == true, "C API: try_retain on live frame");
    check(rf->refcount.load() == 2, "C API: retain incremented");
    check(uvccamera_frame_try_retain(h) == true, "C API: try_retain again");
    uvccamera_frame_release(h);
    uvccamera_frame_release(h);
    check(rf->refcount.load() == 1, "C API: releases balanced");
    uvccamera_frame_release(h);
    check(rf->refcount.load() == 0 && pool.pool_.size() == 1, "C API: final release recycles");
    check(uvccamera_frame_try_retain(h) == false, "C API: try_retain on dead frame returns false");
}

int main() {
    test_refcount_lifecycle();
    test_tryref_race();
    test_assert_on_premature_recycle();
    test_destructor_invariant();
    test_acquire_zero();
    test_capacity_growth();
    test_alternating_sizes();
    test_trim();
    test_c_api();
    printf("\n%s (%d failure%s)\n", failures == 0 ? "ALL PASS" : "FAILURES",
           failures, failures == 1 ? "" : "s");
    return failures == 0 ? 0 : 1;
}
