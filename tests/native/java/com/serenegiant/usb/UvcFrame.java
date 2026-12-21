package com.serenegiant.usb;

import java.nio.ByteBuffer;

// Test fixture for the host acceptance harness (design Task 3).
// Constructor signature must match the descriptor ConsumerEntry.cpp caches:
//   (Ljava/nio/ByteBuffer;IILcom/serenegiant/usb/UvcFrameFormat;JJ
//    Lcom/serenegiant/usb/ColorRange;Z)V
public class UvcFrame {
    private final ByteBuffer data;
    private final int width;
    private final int height;
    private final UvcFrameFormat format;
    private final long frameNumber;
    private final long timestampNs;
    private final ColorRange range;
    private final boolean keyFrame;

    public UvcFrame(ByteBuffer data, int width, int height, UvcFrameFormat format,
                    long frameNumber, long timestampNs, ColorRange range, boolean keyFrame) {
        this.data = data;
        this.width = width;
        this.height = height;
        this.format = format;
        this.frameNumber = frameNumber;
        this.timestampNs = timestampNs;
        this.range = range;
        this.keyFrame = keyFrame;
    }

    public int formatOrdinal()   { return format.ordinal; }
    public int rangeOrdinal()    { return range.ordinal; }
    public long frameNumber()    { return frameNumber; }
    public long timestampNs()    { return timestampNs; }
    public boolean keyFrame()    { return keyFrame; }
    public ByteBuffer data()     { return data; }
    public int width()           { return width; }
    public int height()          { return height; }
}