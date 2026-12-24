package com.serenegiant.usb;

import java.nio.ByteBuffer;

// Test fixture for the host acceptance harness (design Task 3).
// A UvcFrameConsumer that forwards every delivery to the C++ sink via a
// native method. delayMs simulates a slow consumer (delivery-policy tests):
// the sleep happens inside onFrame(), on the capture/transform thread,
// exactly like a real slow consumer would block it.
public class TestConsumer implements UvcFrameConsumer {
    public static volatile long delayMs = 0;

    private final int id;

    public TestConsumer(int id) {
        this.id = id;
    }

    @Override
    public void onFrame(UvcFrame frame, FrameToken token) {
        final long d = delayMs;
        if (d > 0) {
            try {
                Thread.sleep(d);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
        record(id,
               frame.formatOrdinal(),
               frame.frameNumber(),
               frame.timestampNs(),
               frame.rangeOrdinal(),
               frame.keyFrame(),
               frame.data(),
               token.nativeHandle());
    }

    private native void record(int consumerId, int format, long frameNumber,
                               long timestampNs, int range, boolean keyFrame,
                               ByteBuffer data, long nativeHandle);

    // Set by the harness (test_task3.cpp) to simulate a slow consumer.
    public static native void setDelayMs(long ms);

    // Frame-delivery JNI contract lifecycle hooks (architecture review
    // finding). The device analog is UVCCamera.open()/close(): init resolves
    // the UvcFrame/FrameToken/UvcFrameFormat/ColorRange ids eagerly from
    // this Java-originated call; release deletes them at shutdown. init
    // throws IllegalStateException when the contract cannot be resolved —
    // the same fail-startup behavior as on device.
    public static native void initFrameDelivery();
    public static native void releaseFrameDelivery();
}