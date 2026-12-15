/*
 * UVCCamera
 * library and sample to access to UVC web camera on non-rooted Android device
 *
 * Copyright (c) 2014-2017 saki t_saki@serenegiant.com
 *
 * File name: UvcFrameConsumer.java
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

import java.util.EnumSet;
import java.util.Set;

/**
 * Receives frames from the capture pipeline. Register with
 * {@link UvcCamera#addConsumer(UvcFrameConsumer)}; unregister with
 * {@link UvcCamera#removeConsumer(UvcFrameConsumer)} (matched by object
 * identity). Both are safe while streaming.
 */
public interface UvcFrameConsumer {

	/**
	 * Formats this consumer accepts. Never null; read exactly once, when
	 * the consumer is added. The pipeline delivers each frame in the first
	 * acceptable form: the camera's native format, else a pipeline-derived
	 * format (I420 or RGBX from MJPEG; I420 from YUYV).
	 *
	 * <p>Default: pixels ({@code YUYV, RGBX}). Return
	 * {@code EnumSet.of(UvcFrameFormat.MJPEG)} to receive the camera's
	 * original compressed frames (recorders, still capture).
	 */
	default Set<UvcFrameFormat> acceptedFormats() {
		return EnumSet.of(UvcFrameFormat.YUYV, UvcFrameFormat.RGBX);
	}

	/**
	 * Read exactly once, when the consumer is added.
	 * {@link DeliveryPolicy#LATEST} (default): newest frame only, for live
	 * preview. {@link DeliveryPolicy#ALL}: every frame in order, for
	 * recording and stills; an ALL consumer's {@link #onFrame} must return
	 * immediately.
	 */
	default DeliveryPolicy deliveryPolicy() {
		return DeliveryPolicy.LATEST;
	}

	/**
	 * Called on the pipeline capture thread.
	 *
	 * <p>OWNERSHIP — the consumer receives exactly one reference on entry,
	 * represented by {@code token}. One {@link FrameToken} instance == one
	 * reference.
	 *
	 * <p>Synchronous:
	 * <pre>
	 * try { process(frame); } finally { token.release(); }
	 * </pre>
	 *
	 * <p>Asynchronous, single hand-off (TRANSFER — preferred; no retain
	 * needed):
	 * <pre>
	 * executor.execute(() -> {
	 *     try { process(frame); } finally { token.release(); }
	 * });
	 * // never touch `token` on this thread again
	 * </pre>
	 *
	 * <p>Asynchronous, multiple holders (each extra holder gets its OWN
	 * token):
	 * <pre>
	 * FrameToken extra = token.retain();      // NEW token; may be null
	 * if (extra != null) {
	 *     workerB.execute(() -> {
	 *         try { use(frame); } finally { extra.release(); }
	 *     });
	 * }
	 * workerA.execute(() -> {
	 *     try { use(frame); } finally { token.release(); }
	 * });
	 * </pre>
	 *
	 * <p>Rules:
	 * <ul>
	 * <li>Release every token exactly once. Never share one token between
	 * holders.</li>
	 * <li>Never access {@link UvcFrame#data} after releasing your last
	 * reference.</li>
	 * <li>If the frame's format is not in {@link #acceptedFormats()}: call
	 * {@code token.release()} and return.</li>
	 * <li>Do not throw from this method. An escaping exception is logged
	 * and cleared by the pipeline; the token is not released on your
	 * behalf.</li>
	 * </ul>
	 */
	void onFrame(UvcFrame frame, FrameToken token);
}
