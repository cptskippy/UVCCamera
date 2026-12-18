package com.serenegiant.usb;

// Test fixture for the host acceptance harness (design Task 3).
// Mirrors the JNI contract ConsumerEntry.cpp binds to: static constants
// FULL/LIMITED resolved via GetStaticFieldID with descriptor
// Lcom/serenegiant/usb/ColorRange;.
public class ColorRange {
    public final int ordinal;
    public final String name;

    private ColorRange(int ordinal, String name) {
        this.ordinal = ordinal;
        this.name = name;
    }

    public static final ColorRange FULL     = new ColorRange(0, "FULL");
    public static final ColorRange LIMITED  = new ColorRange(1, "LIMITED");
}