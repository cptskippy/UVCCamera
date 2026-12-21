package com.serenegiant.usb;

// Test fixture for the host acceptance harness (design Task 3).
// Constructor signature must match the descriptor ConsumerEntry.cpp caches:
//   (J)V
// One token == one native frame reference. In the harness the reference is
// released by the C++ sink (which records the native handle), not by
// Java-side close(); see test_task3.cpp.
public class FrameToken {
    private final long nativeHandle;

    public FrameToken(long nativeHandle) {
        this.nativeHandle = nativeHandle;
    }

    public long nativeHandle() {
        return nativeHandle;
    }
}