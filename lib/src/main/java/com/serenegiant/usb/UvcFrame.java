/*
 * UVCCamera
 * library and sample to access to UVC web camera on non-rooted Android device
 *
 * Copyright (c) 2014-2017 saki t_saki@serenegiant.com
 *
 * File name: UvcFrame.java
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * All files in the folder are under this Apache License, Version 2.0.
 */

package com.serenegiant.usb;

import java.nio.ByteBuffer;

/**
 * One delivered frame. Instances are constructed by the native delivery
 * layer; application code only reads them.
 *
 * <p>Ownership: the frame's memory is valid while at least one reference
 * exists. The {@link FrameToken} handed to {@link UvcFrameConsumer#onFrame}
 * represents exactly that one reference — release it when you are done with
 * the frame data. Never access {@link #data} after releasing your last
 * reference.
 */
public final class UvcFrame {
	/**
	 * Direct ByteBuffer backed by native pool memory.
	 * YUYV: width × height × 2 bytes. RGBX: width × height × 4 bytes
	 * (byte order R, G, B, 0xFF). I420: width × height × 3 / 2 bytes
	 * (planar Y, then U, then V). MJPEG: variable-size compressed bytes.
	 * Valid until all references to this frame are released. Do not retain
	 * a reference to this ByteBuffer beyond token lifetime.
	 */
	public final ByteBuffer data;
	/** Frame width in pixels. */
	public final int width;
	/** Frame height in pixels. */
	public final int height;
	/** Pixel format of this frame's payload. */
	public final UvcFrameFormat format;
	/**
	 * Monotonically increasing frame number. Any consumer can detect a gap
	 * by comparing consecutive numbers.
	 */
	public final long frameNumber;
	/** Capture timestamp in nanoseconds (device clock, same basis as libuvc). */
	public final long timestampNs;
	/** Luma/chroma code range of the pixel data. */
	public final ColorRange colorRange;
	/**
	 * Key-frame flag. Every current format delivers key frames only, so
	 * this is always {@code true} today; it exists for future codecs.
	 */
	public final boolean keyFrame;

	// Called by the native delivery layer (ConsumerEntry::deliver).
	UvcFrame(final ByteBuffer data, final int width, final int height,
			final UvcFrameFormat format, final long frameNumber,
			final long timestampNs, final ColorRange colorRange,
			final boolean keyFrame) {
		this.data = data;
		this.width = width;
		this.height = height;
		this.format = format;
		this.frameNumber = frameNumber;
		this.timestampNs = timestampNs;
		this.colorRange = colorRange;
		this.keyFrame = keyFrame;
	}
}
