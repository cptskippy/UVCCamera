/*
 * UVCCamera
 * library and sample to access to UVC web camera on non-rooted Android device
 *
 * Copyright (c) 2014-2017 saki t_saki@serenegiant.com
 *
 * File name: UvcCamera.java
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

import android.os.Handler;
import android.os.Looper;

import com.serenegiant.usb.USBMonitor.UsbControlBlock;

import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Modern frame acquisition API. Extends the legacy {@link UVCCamera} control
 * surface (all camera controls — brightness, focus, exposure, white balance,
 * etc. — are inherited unchanged) and adds frame streaming on top:
 *
 * <pre>
 * UvcCamera camera = new UvcCamera();
 * camera.open(ctrlBlock);
 * camera.setFormat(new UvcFormat(1280, 720, 30, UvcFrameFormat.YUYV));
 * camera.addConsumer((frame, token) -> {
 *     try {
 *         processYuyv(frame.data, frame.width, frame.height);
 *     } finally {
 *         token.release();
 *     }
 * });
 * camera.startStreaming();
 * </pre>
 *
 * <p>Frames are delivered to consumers on the pipeline capture thread; see
 * {@link UvcFrameConsumer} for the ownership contract. No Surface is
 * required.
 *
 * <p>On USB disconnect the pipeline stops cleanly and
 * {@link UvcDeviceListener#onDeviceDisconnected} fires once on the main
 * thread; the application must call {@link #close()} from it.
 */
public class UvcCamera extends UVCCamera {

	// Native session handle (0 = not open). Guarded by `this` monitor for
	// open/close; streaming-side calls pass it to native code, which
	// validates it there.
	private long nativePipelinePtr;

	private volatile UvcDeviceListener mDeviceListener;
	private final AtomicBoolean mDisconnectNotified = new AtomicBoolean(false);
	private final Handler mMainHandler = new Handler(Looper.getMainLooper());

	// ------------------------------------------------------------------
	// Connection
	// ------------------------------------------------------------------

	/**
	 * Connects to the device (legacy connect path) and creates the frame
	 * pipeline session. Throws {@link UnsupportedOperationException} if the
	 * device cannot be opened, and {@link IllegalStateException} if the
	 * camera is already open.
	 */
	@Override
	public synchronized void open(final UsbControlBlock ctrlBlock) {
		if (nativePipelinePtr != 0) {
			throw new IllegalStateException(
					"UvcCamera is already open; call close() first");
		}
		super.open(ctrlBlock);
		mDisconnectNotified.set(false);
		nativePipelinePtr = nativeOpen(mNativePtr, this);
		if (mDeviceListener != null) {
			nativeSetDeviceListener(nativePipelinePtr, mDeviceListener);
		}
	}

	/**
	 * Stops streaming, tears down the native session (pipeline, pool, stream
	 * handle) and releases the device. Idempotent; safe to call after a
	 * disconnect.
	 */
	@Override
	public synchronized void close() {
		if (nativePipelinePtr != 0) {
			nativeClose(nativePipelinePtr);
			nativePipelinePtr = 0;
		}
		super.close();
	}

	// ------------------------------------------------------------------
	// Format negotiation
	// ------------------------------------------------------------------

	/**
	 * Formats the camera supports, as (width, height, fps, format) tuples.
	 * Pipeline-derived formats (RGBX, I420) never appear here — they are
	 * produced by the pipeline, not by the camera.
	 *
	 * @throws IllegalStateException if the camera is not open.
	 */
	public List<UvcFormat> getSupportedFormats() {
		return nativeGetFormats(nativePipelinePtr);
	}

	/**
	 * Negotiates the capture format at full USB bandwidth.
	 *
	 * @throws IllegalStateException if the camera is not open or is
	 *         streaming (stop streaming before changing format).
	 * @throws IllegalArgumentException if the camera does not accept the
	 *         format.
	 */
	public void setFormat(final UvcFormat format) {
		setFormat(format, 1.0f);
	}

	/**
	 * Negotiates the capture format.
	 *
	 * @param bandwidth fraction of the USB bandwidth the stream may request
	 *        (1.0 = full; lower it when sharing a hub). Mirrors the legacy
	 *        setPreviewSize(..., bandwidth) parameter.
	 * @throws IllegalStateException if the camera is not open or is
	 *         streaming.
	 * @throws IllegalArgumentException if the camera does not accept the
	 *         format.
	 */
	public void setFormat(final UvcFormat format, final float bandwidth) {
		nativeSetFormat(nativePipelinePtr, format.width, format.height,
				format.fps, format.frameFormat.ordinal(), bandwidth);
	}

	/**
	 * The format the camera actually agreed to. A camera may grant a
	 * different fps than requested; always read this rather than assuming.
	 *
	 * @throws IllegalStateException if no format has been negotiated yet.
	 */
	public UvcFormat getNegotiatedFormat() {
		return nativeGetNegotiatedFormat(nativePipelinePtr);
	}

	// ------------------------------------------------------------------
	// Consumer management (thread-safe; safe while streaming)
	// ------------------------------------------------------------------

	/**
	 * Registers a frame consumer. The consumer's
	 * {@link UvcFrameConsumer#acceptedFormats()} and
	 * {@link UvcFrameConsumer#deliveryPolicy()} are read exactly once, on
	 * the calling thread.
	 *
	 * @throws IllegalStateException if the camera is not open.
	 */
	public void addConsumer(final UvcFrameConsumer consumer) {
		nativeAddConsumer(nativePipelinePtr, consumer);
	}

	/**
	 * Unregisters a consumer (matched by object identity). After this
	 * returns the consumer receives no NEW deliveries, but one
	 * {@code onFrame()} already in progress on the capture thread may still
	 * complete.
	 *
	 * @throws IllegalStateException if the camera is not open.
	 */
	public void removeConsumer(final UvcFrameConsumer consumer) {
		nativeRemoveConsumer(nativePipelinePtr, consumer);
	}

	// ------------------------------------------------------------------
	// Streaming
	// ------------------------------------------------------------------

	/**
	 * Begins streaming. Requires a prior {@link #setFormat(UvcFormat)};
	 * safe to call multiple times.
	 *
	 * @throws IllegalStateException if the camera is not open or no format
	 *         has been negotiated.
	 */
	public void startStreaming() {
		nativeStartStreaming(nativePipelinePtr);
	}

	/**
	 * Stops streaming; the capture thread exits cleanly and queued frames
	 * are recycled. Safe to call multiple times.
	 *
	 * @throws IllegalStateException if the camera is not open.
	 */
	public void stopStreaming() {
		nativeStopStreaming(nativePipelinePtr);
	}

	// ------------------------------------------------------------------
	// Device events
	// ------------------------------------------------------------------

	/**
	 * Sets (or clears, with {@code null}) the device event listener.
	 * {@link UvcDeviceListener#onButton} / {@link UvcDeviceListener#onStatus}
	 * are routed through the legacy status/button callbacks;
	 * {@link UvcDeviceListener#onDeviceDisconnected} fires on the main
	 * thread after the capture thread exits.
	 *
	 * <p>Calling this before {@link #open} is allowed; the listener is
	 * wired when the camera is opened.
	 */
	public void setDeviceListener(final UvcDeviceListener listener) {
		mDeviceListener = listener;
		if (nativePipelinePtr != 0) {
			nativeSetDeviceListener(nativePipelinePtr, listener);
		}
	}

	// Called from native on USB disconnect (libusb thread). Posts to the
	// main thread and fires the listener exactly once per disconnect;
	// reset by open().
	void onNativeDeviceDisconnected() {
		if (mDisconnectNotified.compareAndSet(false, true)) {
			mMainHandler.post(new Runnable() {
				@Override
				public void run() {
					final UvcDeviceListener listener = mDeviceListener;
					if (listener != null) {
						listener.onDeviceDisconnected(UvcCamera.this);
					}
				}
			});
		}
	}

	// ------------------------------------------------------------------
	// Native bindings (UvcCameraSession.cpp)
	// ------------------------------------------------------------------

	private native long nativeOpen(long legacyPtr, UvcCamera camera);

	private native void nativeClose(long ptr);

	private native void nativeStartStreaming(long ptr);

	private native void nativeStopStreaming(long ptr);

	private native void nativeSetFormat(long ptr, int w, int h, int fps,
			int fmt, float bandwidth);

	private native UvcFormat nativeGetNegotiatedFormat(long ptr);

	private native void nativeAddConsumer(long ptr, UvcFrameConsumer consumer);

	private native void nativeRemoveConsumer(long ptr,
			UvcFrameConsumer consumer);

	private native List<UvcFormat> nativeGetFormats(long ptr);

	private native void nativeSetDeviceListener(long ptr,
			UvcDeviceListener listener);
}
