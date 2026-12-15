/*
 * UVCCamera
 * library and sample to access to UVC web camera on non-rooted Android device
 *
 * Copyright (c) 2014-2017 saki t_saki@serenegiant.com
 *
 * File name: UvcFrameFormat.java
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
 * Pixel format tag carried by every delivered {@link UvcFrame}.
 *
 * <p>The constant order is part of the native ABI: the JNI delivery layer
 * indexes these constants by the C++ {@code FrameFormat} enum value, so
 * {@link #ordinal()} must keep matching the native enum
 * (YUYV=0, MJPEG=1, RGBX=2, I420=3). Do not reorder or insert constants.
 */
public enum UvcFrameFormat {
	/**
	 * Camera-native, uncompressed, 2 bytes per pixel packed as
	 * {@code [Y0 U Y1 V]} per two-pixel block.
	 */
	YUYV,
	/**
	 * Camera-native, compressed. Delivered unmodified — the camera's own
	 * bitstream is the best data that exists; recording or re-encoding it
	 * would add a second generation of loss.
	 */
	MJPEG,
	/**
	 * Pipeline-decoded from MJPEG (libjpeg-turbo, {@code TJPF_RGBX});
	 * 4 bytes per pixel, byte order R, G, B, 0xFF. Never a camera format,
	 * so it never appears in {@link UvcCamera#getSupportedFormats()} or in
	 * {@link UvcCamera#setFormat(UvcFormat)}.
	 */
	RGBX,
	/**
	 * Pipeline-derived planar YUV 4:2:0 (I420) from MJPEG or YUYV sources.
	 * Never a camera format, so it never appears in
	 * {@link UvcCamera#getSupportedFormats()} or in
	 * {@link UvcCamera#setFormat(UvcFormat)}.
	 */
	I420
}
