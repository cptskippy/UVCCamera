/*
 * UVCCamera
 * library and sample to access to UVC web camera on non-rooted Android device
 *
 * Copyright (c) 2014-2017 saki t_saki@serenegiant.com
 *
 * File name: UvcDeviceListener.java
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
 * Device-level events: USB disconnect, the camera body hardware button, and
 * UVC status-interrupt notifications. Register with
 * {@link UvcCamera#setDeviceListener(UvcDeviceListener)}.
 *
 * <p>{@link #onButton} and {@link #onStatus} re-expose the original
 * library's IButtonCallback / IStatusCallback with identical parameter
 * lists; they are called on a library thread, not the main thread.
 * {@link #onDeviceDisconnected} is called exactly once per disconnect
 * event, on the main thread, after the capture thread has exited cleanly.
 *
 * <p>The application must call {@link UvcCamera#close()} from
 * {@link #onDeviceDisconnected}. Attempting to call
 * {@link UvcCamera#startStreaming()} or camera control methods after
 * disconnect without closing and reopening is undefined behavior.
 */
public interface UvcDeviceListener {

	/**
	 * The USB device was disconnected while streaming (or the stream died
	 * for any other reason the underlying layer reports as device removal).
	 * Called exactly once per disconnect event, on the main thread, after
	 * the capture thread exits cleanly. In-flight {@link FrameToken}s remain
	 * valid until {@link FrameToken#release()} is called — pool frame memory
	 * is independent of USB state.
	 *
	 * @param camera the camera that was disconnected; call
	 *               {@link UvcCamera#close()} on it.
	 */
	void onDeviceDisconnected(UvcCamera camera);

	/**
	 * Hardware button on the camera body (common on borescopes/endoscopes
	 * for "take photo"). Called on a library thread, not the main thread.
	 *
	 * @param button button identifier (as reported by the device).
	 * @param state  button state (e.g. pressed / released).
	 */
	default void onButton(int button, int state) {
	}

	/**
	 * UVC status-interrupt notification. Called on a library thread, not
	 * the main thread.
	 *
	 * @param statusClass     status class (e.g. control / control camera /
	 *                        control processing).
	 * @param event           event type.
	 * @param selector        control selector the event refers to.
	 * @param statusAttribute attribute of the change (value / info /
	 *                        failure / unknown).
	 * @param data            status payload, if any; may be empty.
	 */
	default void onStatus(int statusClass, int event, int selector,
			int statusAttribute, ByteBuffer data) {
	}
}
