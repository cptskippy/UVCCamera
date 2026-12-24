package com.serenegiant.usb;

// Test fixture for the host acceptance harness (design Task 3).
// Mirrors the JNI contract ConsumerEntry.cpp binds to: static constants
// YUYV/MJPEG/RGBX/I420 resolved via GetStaticFieldID with descriptor
// Lcom/serenegiant/usb/UvcFrameFormat;. Task 4 replaces these with the
// real library classes; the harness keeps its own copies under tests/.
public class UvcFrameFormat {
    public final int ordinal;
    public final String name;

    private UvcFrameFormat(int ordinal, String name) {
        this.ordinal = ordinal;
        this.name = name;
    }

    public static final UvcFrameFormat YUYV  = new UvcFrameFormat(0, "YUYV");
    public static final UvcFrameFormat MJPEG = new UvcFrameFormat(1, "MJPEG");
    public static final UvcFrameFormat RGBX  = new UvcFrameFormat(2, "RGBX");
    public static final UvcFrameFormat I420  = new UvcFrameFormat(3, "I420");
}