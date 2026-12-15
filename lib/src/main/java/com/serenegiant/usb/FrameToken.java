/*
 * UVCCamera
 * library and sample to access to UVC web camera on non-rooted Android device
 *
 * Copyright (c) 2014-2017 saki t_saki@serenegiant.com
 *
 * File name: FrameToken.java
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

import java.util.concurrent.atomic.AtomicBoolean;

/**
 * One {@code FrameToken} instance represents exactly one reference to a
 * delivered frame. Release it when you are done with the frame data; the
 * frame recycles to the pool when its last reference is released.
 *
 * <p>The per-token {@link AtomicBoolean} guard only protects against a
 * double release of the SAME reference. It is never shared between tokens:
 * each reference has its own flag. Never design code where two references
 * share one release guard — the second release would be silently swallowed
 * and the frame would leak one reference per hand-off.
 */
public final class FrameToken implements AutoCloseable {

	/**
	 * Opaque native frame handle. Pass to the {@code uvccamera_frame_*}
	 * C API functions (NDK consumers). Valid while at least one reference
	 * to the frame exists. Do not cast or dereference directly.
	 */
	public final long nativeHandle;

	// Guards THIS token's single reference against double-release. It must
	// never be shared between tokens: each reference has its own flag.
	private final AtomicBoolean released = new AtomicBoolean(false);

	// Called by the native delivery code (the reference was already added
	// by dispatch) and by retain() (after nativeTryRetain succeeded).
	FrameToken(final long nativeHandle) {
		this.nativeHandle = nativeHandle;
	}

	/**
	 * Release the reference this token represents. Idempotent per token
	 * instance — only the first call has effect. Any thread. When the last
	 * reference to the frame is released, it recycles to the pool.
	 */
	public void release() {
		if (released.compareAndSet(false, true)) {
			nativeRelease(nativeHandle);
		}
	}

	/**
	 * Acquire an ADDITIONAL reference and return it as a NEW {@code
	 * FrameToken} with its own release flag. Returns {@code null} if the
	 * frame's reference count has already reached zero, in which case the
	 * frame data is invalid.
	 *
	 * <p>The caller must release the returned token exactly once. This
	 * token is unaffected and must still be released (or transferred).
	 *
	 * <p>Calling retain() on a token that has already been released is
	 * legal only as a race against other holders; it succeeds or fails
	 * purely on the native count (never incrementing zero). Do not rely on
	 * that — retain before you release.
	 */
	public FrameToken retain() {
		return nativeTryRetain(nativeHandle) ? new FrameToken(nativeHandle) : null;
	}

	@Override
	public void close() {
		release();
	}

	// JNI — implemented in UvcCameraSession.cpp; all native calls go
	// through the public uvccamera_frame_* C API.
	private static native void nativeRelease(long handle);

	private static native boolean nativeTryRetain(long handle);
}
