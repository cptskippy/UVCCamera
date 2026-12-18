package com.serenegiant.usb;

// Test fixture for the host acceptance harness (design Task 3).
// The delivery interface ConsumerEntry::deliver() invokes.
public interface UvcFrameConsumer {
    void onFrame(UvcFrame frame, FrameToken token);
}