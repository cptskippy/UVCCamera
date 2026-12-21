/*
 * UVCCamera
 * library and sample to access to UVC web camera on non-rooted Android device
 *
 * Copyright (c) 2014-2017 saki t_saki@serenegiant.com
 *
 * File name: UvcFormat.java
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

/**
 * Immutable description of one capture format: resolution, frame rate and
 * pixel format. Instances are produced by
 * {@link UvcCamera#getSupportedFormats()} and
 * {@link UvcCamera#getNegotiatedFormat()}, and consumed by
 * {@link UvcCamera#setFormat(UvcFormat)}.
 */
public final class UvcFormat {
	/** Frame width in pixels. */
	public final int width;
	/** Frame height in pixels. */
	public final int height;
	/** Frame rate in frames per second. */
	public final int fps;
	/** Pixel format of the frames produced in this format. */
	public final UvcFrameFormat frameFormat;

	public UvcFormat(final int width, final int height, final int fps,
			final UvcFrameFormat frameFormat) {
		this.width = width;
		this.height = height;
		this.fps = fps;
		this.frameFormat = frameFormat;
	}

	@Override
	public String toString() {
		return width + "x" + height + "@" + fps + " " + frameFormat;
	}
}
