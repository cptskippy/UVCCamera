/*
 * UVCCamera
 * library and sample to access to UVC web camera on non-rooted Android device
 *
 * Copyright (c) 2014-2017 saki t_saki@serenegiant.com
 *
 * File name: DeliveryPolicy.java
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
 * Per-consumer frame delivery policy. Read exactly once, when the consumer
 * is added via {@link UvcCamera#addConsumer(UvcFrameConsumer)}; it is never
 * queried per frame.
 */
public enum DeliveryPolicy {
	/**
	 * Default. The consumer receives only the newest frame once the capture
	 * thread has caught up; stale queued frames are skipped. Use for live
	 * preview — a preview never lags behind and never causes a recorder to
	 * miss a frame.
	 */
	LATEST,
	/**
	 * The consumer receives every frame in capture order, for recording and
	 * stills that must not skip frames. An {@code ALL} consumer's
	 * {@link UvcFrameConsumer#onFrame} must return immediately: take
	 * ownership of the token (transfer pattern) and hand it to the
	 * consumer's own bounded queue.
	 */
	ALL
}
