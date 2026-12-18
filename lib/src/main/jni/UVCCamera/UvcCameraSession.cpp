/*
 * UVCCamera
 * library and sample to access to UVC web camera on non-rooted Android device
 *
 * Copyright (c) 2014-2017 saki t_saki@serenegiant.com
 *
 * File name: UvcCameraSession.cpp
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
 * Files in the jni/libjpeg, jni/libusb, jni/libuvc, jni/rapidjson folder
 * may have a different license, see the respective files.
*/

/**
 * \brief JNI surface for the modern frame acquisition API.
 *
 * Binds com.serenegiant.usb.UvcCamera (open/close, format negotiation,
 * consumer management, streaming) and the two com.serenegiant.usb.FrameToken
 * natives (reference counting of delivered frames). One native Session per
 * Java UvcCamera instance; the session owns the FramePool, FramePipeline and
 * libuvc stream handle, and borrows the device handle from the legacy
 * UVCCamera controller.
 *
 * Include order matters: utilbase.h MUST precede libuvc.h. libuvc_config.h
 * (pulled in from inside libuvc.h's extern "C" block) includes utilbase.h;
 * if utilbase.h arrives first, the getVM/setVM/getEnv declarations get C++
 * linkage matching utilbase.cpp. If libuvc.h arrives first they get C
 * linkage and the link fails with undefined symbols.
 */

#include "utilbase.h"      // MUST precede libuvc.h (see file comment)
#include "libUVCCamera.h"  // jni.h, libusb.h, libuvc.h, utilbase.h
#include "UVCCamera.h"     // legacy native controller class
#include "FramePipeline.h"
#include "FramePool.h"
#include "RefFrame.h"      // FrameFormat, ColorRange
#include "ConsumerEntry.h"
#include <uvccamera/uvccamera.h>     // public C API: frame retain/release
#include <libuvc/libuvc_internal.h>  // struct uvc_stream_handle (disconnect_cb)
#include <utlist.h>                   // DL_FOREACH

#include <atomic>
#include <new>

namespace {

// One native session per Java UvcCamera instance. The Java object holds the
// pointer in UvcCamera.nativePipelinePtr; nativeClose deletes it. Everything
// here is borrowed except pool/pipeline/strmh, which this file owns.
struct Session {
	UVCCamera*          camera   = nullptr;  // borrowed: legacy Java UVCCamera
	uvc_device_handle_t* devh    = nullptr;  // borrowed: owned by camera
	FramePool*           pool     = nullptr;  // owned
	FramePipeline*       pipeline = nullptr;  // owned
	uvc_stream_handle_t* strmh    = nullptr;  // opened on first startStreaming
	uvc_stream_ctrl_t    ctrl;                   // last negotiated control block
	bool                 has_ctrl   = false;
	bool                 streaming  = false;
	float                bandwidth  = 1.0f;
	// Format the camera agreed to (UvcFrameFormat ordinal: 0=YUYV, 1=MJPEG).
	// The camera never changes the pixel format, only resolution/fps.
	int                  negotiated_fmt = 0;
	int                  negotiated_w   = 0;
	int                  negotiated_h   = 0;
	// Set once on the first LIBUSB_TRANSFER_NO_DEVICE; fires
	// UvcCamera.onNativeDeviceDisconnected exactly once per session.
	std::atomic<bool>   disconnected{false};
	jobject              camera_ref = nullptr;  // global ref to Java UvcCamera
	JavaVM*              vm         = nullptr;
};

// ---------------------------------------------------------------------------
// Exception helpers (error paths only — never on per-frame delivery)
// ---------------------------------------------------------------------------

void throwIllegalState(JNIEnv* env, const char* msg) {
	jclass cls = env->FindClass("java/lang/IllegalStateException");
	if (cls != nullptr) {
		env->ThrowNew(cls, msg);
		env->DeleteLocalRef(cls);
	} else {
		env->ExceptionClear();
	}
}

void throwIllegalArgument(JNIEnv* env, const char* msg) {
	jclass cls = env->FindClass("java/lang/IllegalArgumentException");
	if (cls != nullptr) {
		env->ThrowNew(cls, msg);
		env->DeleteLocalRef(cls);
	} else {
		env->ExceptionClear();
	}
}

void throwUvcError(JNIEnv* env, const char* what, uvc_error_t err) {
	char msg[128];
	snprintf(msg, sizeof(msg), "%s: %s (uvc error %d)", what,
			uvc_strerror(err), (int)err);
	throwIllegalState(env, msg);
}

// Returns the session for a Java-supplied pointer, throwing
// IllegalStateException when the camera is not open. Never null on success.
Session* sessionOf(JNIEnv* env, jlong ptr) {
	if (ptr == 0) {
		throwIllegalState(env, "UvcCamera is not open");
		return nullptr;
	}
	return reinterpret_cast<Session*>(static_cast<uintptr_t>(ptr));
}

// ---------------------------------------------------------------------------
// libuvc callbacks (non-JNI threads)
// ---------------------------------------------------------------------------

// libuvc transfer thread: must return immediately. One copy into a pool
// RefFrame happens inside onLibuvcFrame; no JNI, no decode here.
void libuvcFrameCallback(uvc_frame_t* frame, void* user_ptr) {
	FramePipeline* pipeline = static_cast<FramePipeline*>(user_ptr);
	// C boundary: no C++ exception can escape into libuvc in this build —
	// ndk-build compiles the module with -fno-exceptions, so a throwing
	// operation (e.g. bad_alloc) terminates the process via std::terminate
	// instead of unwinding through C frames (undefined behaviour). The
	// explicit fail-fast path lives in FramePool: every allocation failure
	// is checked, logged, and abort()ed rather than left to that mechanism.
	pipeline->onLibuvcFrame(frame);
}

// Fork addition (Task 4): called from the transfer-callback thread on
// LIBUSB_TRANSFER_NO_DEVICE. Drains the pipeline cleanly, then fires
// UvcCamera.onNativeDeviceDisconnected exactly once (main thread).
void onStreamDisconnect(void* user_ptr) {
	Session* s = static_cast<Session*>(user_ptr);
	if (s == nullptr) return;
	bool expected = false;
	if (!s->disconnected.compare_exchange_strong(expected, true)) {
		return;  // already notified for this session
	}
	s->streaming = false;
	// Decision 7: the capture thread drains and exits cleanly before the
	// Java layer is told about the disconnect. In-flight FrameTokens remain
	// valid until released; pool memory is independent of USB state.
	s->pipeline->stop();

	JavaVM* vm = (s->vm != nullptr) ? s->vm : getVM();
	if (vm == nullptr) return;
	JNIEnv* env = nullptr;
	bool attached_here = false;
	int st = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
	if (st == JNI_EDETACHED) {
		if (JNI_ATTACH(vm, &env) == JNI_OK && env != nullptr) {
			attached_here = true;
		} else {
			env = nullptr;
		}
	} else if (st != JNI_OK) {
		env = nullptr;
	}
	if (env != nullptr && s->camera_ref != nullptr) {
		jclass cls = env->GetObjectClass(s->camera_ref);
		if (cls != nullptr) {
			jmethodID mid = env->GetMethodID(cls,
					"onNativeDeviceDisconnected", "()V");
			if (mid != nullptr) {
				env->CallVoidMethod(s->camera_ref, mid);
			}
			// An exception escaping the application listener must not
			// poison this library thread; clear it like the delivery
			// path does.
			env->ExceptionClear();
			env->DeleteLocalRef(cls);
		} else {
			env->ExceptionClear();
		}
	}
	if (attached_here) {
		vm->DetachCurrentThread();
	}
}

// ---------------------------------------------------------------------------
// UvcCamera natives (registered via RegisterNatives in register_uvc_camera)
// ---------------------------------------------------------------------------

// long nativeOpen(long legacyPtr, UvcCamera camera)
jlong nativeOpen(JNIEnv* env, jobject thiz, jlong legacy_ptr, jobject camera) {
	UVCCamera* camera_native =
			reinterpret_cast<UVCCamera*>(static_cast<uintptr_t>(legacy_ptr));
	if (camera_native == nullptr) {
		throwIllegalState(env, "UVCCamera native handle is null");
		return 0;
	}
	uvc_device_handle_t* devh = camera_native->getDeviceHandle();
	if (devh == nullptr) {
		throwIllegalState(env, "UVCCamera is not connected");
		return 0;
	}
	Session* s = new (std::nothrow) Session();
	if (s == nullptr) {
		throwIllegalState(env, "out of memory");
		return 0;
	}
	s->camera = camera_native;
	s->devh = devh;
	s->pool = new (std::nothrow) FramePool(8);
	s->pipeline = (s->pool != nullptr)
			? new (std::nothrow) FramePipeline(*s->pool, 8) : nullptr;
	if (s->pool == nullptr || s->pipeline == nullptr) {
		delete s->pipeline;
		delete s->pool;
		delete s;
		throwIllegalState(env, "out of memory");
		return 0;
	}
	s->camera_ref = env->NewGlobalRef(camera);
	if (s->camera_ref == nullptr) {
		delete s->pipeline;
		delete s->pool;
		delete s;
		throwIllegalState(env, "out of memory");
		return 0;
	}
	s->vm = getVM();
	return static_cast<jlong>(reinterpret_cast<uintptr_t>(s));
}

// void nativeClose(long ptr)
void nativeClose(JNIEnv* env, jobject thiz, jlong ptr) {
	Session* s = sessionOf(env, ptr);
	if (s == nullptr) return;  // exception pending
	// Stop libuvc delivery first so no frame can enter the pipeline after
	// teardown begins. After a disconnect uvc_stream_stop returns
	// UVC_ERROR_INVALID_PARAM (early return when !running); harmless.
	if (s->streaming && s->strmh != nullptr) {
		uvc_stream_stop(s->strmh);
		s->streaming = false;
	}
	// Capture thread exits cleanly; queued frames are recycled.
	s->pipeline->stop();
	if (s->strmh != nullptr) {
		uvc_stream_close(s->strmh);
		s->strmh = nullptr;
	}
	delete s->pipeline;
	s->pipeline = nullptr;
	delete s->pool;
	s->pool = nullptr;
	if (s->camera_ref != nullptr) {
		env->DeleteGlobalRef(s->camera_ref);
		s->camera_ref = nullptr;
	}
	delete s;
}

// void nativeStartStreaming(long ptr)
void nativeStartStreaming(JNIEnv* env, jobject thiz, jlong ptr) {
	Session* s = sessionOf(env, ptr);
	if (s == nullptr) return;
	if (s->streaming) return;  // idempotent
	if (!s->has_ctrl) {
		throwIllegalState(env, "call setFormat() before startStreaming()");
		return;
	}
	if (s->disconnected.load()) {
		throwIllegalState(env,
				"device disconnected; call close() and reopen");
		return;
	}
	if (s->strmh == nullptr) {
		uvc_error_t r = uvc_stream_open_ctrl(s->devh, &s->strmh, &s->ctrl);
		if (r != UVC_SUCCESS) {
			s->strmh = nullptr;
			throwUvcError(env, "uvc_stream_open_ctrl failed", r);
			return;
		}
		// Must be set before the first start; the fork fires it at most
		// once per stream on LIBUSB_TRANSFER_NO_DEVICE.
		uvc_stream_set_disconnect_callback(s->strmh,
				onStreamDisconnect, s);
	}
	// Start the capture thread first: frames that arrive before it runs
	// simply queue (bounded, drop-oldest), none are lost.
	s->pipeline->start();
	uvc_error_t r = uvc_stream_start_bandwidth(s->strmh,
			libuvcFrameCallback, s->pipeline, s->bandwidth, 0);
	if (r != UVC_SUCCESS) {
		s->pipeline->stop();
		s->streaming = false;
		throwUvcError(env, "uvc_stream_start_bandwidth failed", r);
		return;
	}
	s->streaming = true;
}

// void nativeStopStreaming(long ptr)
void nativeStopStreaming(JNIEnv* env, jobject thiz, jlong ptr) {
	Session* s = sessionOf(env, ptr);
	if (s == nullptr) return;
	if (!s->streaming) return;  // idempotent
	uvc_error_t r = uvc_stream_stop(s->strmh);
	s->streaming = false;
	// Capture thread exits cleanly; queued frames are recycled.
	s->pipeline->stop();
	if (r != UVC_SUCCESS && !s->disconnected.load()) {
		throwUvcError(env, "uvc_stream_stop failed", r);
	}
}

// void nativeSetFormat(long ptr, int w, int h, int fps, int fmt, float bandwidth)
void nativeSetFormat(JNIEnv* env, jobject thiz, jlong ptr, jint w, jint h,
		jint fps, jint fmt, jfloat bandwidth) {
	Session* s = sessionOf(env, ptr);
	if (s == nullptr) return;
	if (s->streaming) {
		throwIllegalState(env, "stop streaming before changing format");
		return;
	}
	// Only camera-native formats can be requested. RGBX/I420 are
	// pipeline-derived (ConsumerEntry delivers them; the camera never
	// produces them).
	if (fmt != 0 && fmt != 1) {
		throwIllegalArgument(env,
				"RGBX/I420 are pipeline-derived formats; the camera "
				"accepts YUYV or MJPEG only");
		return;
	}
	if (w <= 0 || h <= 0 || fps <= 0) {
		throwIllegalArgument(env, "invalid format dimensions");
		return;
	}
	enum uvc_frame_format cf = (fmt == 1)
			? UVC_FRAME_FORMAT_MJPEG : UVC_FRAME_FORMAT_YUYV;
	uvc_stream_ctrl_t ctrl;
	uvc_error_t r = uvc_get_stream_ctrl_format_size(s->devh, &ctrl, cf,
			static_cast<int>(w), static_cast<int>(h), static_cast<int>(fps));
	if (r != UVC_SUCCESS) {
		throwUvcError(env, "camera did not accept format", r);
		return;
	}
	s->ctrl = ctrl;
	s->has_ctrl = true;
	s->negotiated_fmt = fmt;
	s->negotiated_w = static_cast<int>(w);
	s->negotiated_h = static_cast<int>(h);
	s->bandwidth = bandwidth;
	s->pipeline->setCameraFormat(static_cast<FrameFormat>(fmt));
	// Design: trim on format change so a switch to a smaller format does
	// not keep multi-megabyte buffers around. Idle frames sized for the
	// previous format are freed; frames held by consumers recycle into the
	// emptied pool when released.
	s->pool->trim();
	// Keep an already-opened stream handle in sync so a later
	// startStreaming() negotiates the new format (uvc_stream_stop/start
	// reuse strmh->cur_ctrl; open_ctrl ran with the previous one).
	if (s->strmh != nullptr) {
		s->strmh->cur_ctrl = ctrl;
	}
}

// UvcFormat nativeGetNegotiatedFormat(long ptr)
jobject nativeGetNegotiatedFormat(JNIEnv* env, jobject thiz, jlong ptr) {
	Session* s = sessionOf(env, ptr);
	if (s == nullptr) return nullptr;
	if (!s->has_ctrl) {
		throwIllegalState(env, "call setFormat() first");
		return nullptr;
	}
	// The camera may grant a different fps than requested (it clamps to
	// its frame descriptor range); report what was actually agreed.
	// libuvc stores intervals in 100ns units (libuvc.h: dwFrameInterval).
	int fps = (s->ctrl.dwFrameInterval > 0)
			? static_cast<int>(10000000 / s->ctrl.dwFrameInterval) : 0;
	jclass fmt_cls = env->FindClass("com/serenegiant/usb/UvcFrameFormat");
	if (fmt_cls == nullptr) {
		env->ExceptionClear();
		return nullptr;
	}
	jfieldID fid = env->GetStaticFieldID(fmt_cls,
			(s->negotiated_fmt == 1) ? "MJPEG" : "YUYV",
			"Lcom/serenegiant/usb/UvcFrameFormat;");
	jobject fmt_obj = (fid != nullptr)
			? env->GetStaticObjectField(fmt_cls, fid) : nullptr;
	env->DeleteLocalRef(fmt_cls);
	if (fmt_obj == nullptr) {
		throwIllegalState(env, "UvcFrameFormat enum unavailable");
		return nullptr;
	}
	jclass uf_cls = env->FindClass("com/serenegiant/usb/UvcFormat");
	if (uf_cls == nullptr) {
		env->ExceptionClear();
		env->DeleteLocalRef(fmt_obj);
		return nullptr;
	}
	jmethodID ctor = env->GetMethodID(uf_cls, "<init>",
			"(IILcom/serenegiant/usb/UvcFrameFormat;)V");
	jobject result = (ctor != nullptr)
			? env->NewObject(uf_cls, ctor, s->negotiated_w,
					s->negotiated_h, fps, fmt_obj) : nullptr;
	env->DeleteLocalRef(uf_cls);
	env->DeleteLocalRef(fmt_obj);
	if (result == nullptr || env->ExceptionCheck()) {
		env->ExceptionClear();
		throwIllegalState(env, "UvcFormat construction failed");
		return nullptr;
	}
	return result;
}

// void nativeAddConsumer(long ptr, UvcFrameConsumer consumer)
void nativeAddConsumer(JNIEnv* env, jobject thiz, jlong ptr,
		jobject consumer) {
	Session* s = sessionOf(env, ptr);
	if (s == nullptr) return;
	if (consumer == nullptr) {
		throwIllegalArgument(env, "consumer is null");
		return;
	}
	jclass consumer_cls = env->GetObjectClass(consumer);
	if (consumer_cls == nullptr) {
		env->ExceptionClear();
		throwIllegalArgument(env, "consumer is not a UvcFrameConsumer");
		return;
	}

	// onFrame(UvcFrame, FrameToken)V — resolved once, cached in the entry.
	jmethodID on_frame = env->GetMethodID(consumer_cls, "onFrame",
			"(Lcom/serenegiant/usb/UvcFrame;"
			"Lcom/serenegiant/usb/FrameToken;)V");
	if (on_frame == nullptr) {
		env->ExceptionClear();
		env->DeleteLocalRef(consumer_cls);
		throwIllegalArgument(env,
				"consumer does not implement UvcFrameConsumer.onFrame");
		return;
	}

	// acceptedFormats()Ljava/util/Set; -> toArray() -> ordinal() bits.
	// Read exactly once, on this thread (design Decision 5).
	jmethodID m_formats = env->GetMethodID(consumer_cls, "acceptedFormats",
			"()Ljava/util/Set;");
	if (m_formats == nullptr) {
		env->ExceptionClear();
		env->DeleteLocalRef(consumer_cls);
		throwIllegalArgument(env,
				"consumer does not implement UvcFrameConsumer"
				".acceptedFormats()");
		return;
	}
	jobject set = env->CallObjectMethod(consumer, m_formats);
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		env->DeleteLocalRef(consumer_cls);
		throwIllegalArgument(env, "acceptedFormats() threw");
		return;
	}
	if (set == nullptr) {
		env->DeleteLocalRef(consumer_cls);
		throwIllegalArgument(env, "acceptedFormats() returned null");
		return;
	}
	jmethodID m_toArray = env->GetMethodID(consumer_cls, "toArray",
			"()[Ljava/lang/Object;");
	jmethodID m_ordinal = nullptr;
	if (m_toArray != nullptr) {
		jobjectArray arr = static_cast<jobjectArray>(
				env->CallObjectMethod(set, m_toArray));
		if (env->ExceptionCheck()) {
			env->ExceptionClear();
			env->DeleteLocalRef(set);
			env->DeleteLocalRef(consumer_cls);
			throwIllegalArgument(env, "acceptedFormats() toArray() threw");
			return;
		}
		if (arr == nullptr) {
			env->DeleteLocalRef(set);
			env->DeleteLocalRef(consumer_cls);
			throwIllegalArgument(env,
					"acceptedFormats() toArray() returned null");
			return;
		}
		// ordinal() is declared on java.lang.Enum; one resolution works
		// for any enum instance.
		jclass enum_cls = env->FindClass("java/lang/Enum");
		if (enum_cls != nullptr) {
			m_ordinal = env->GetMethodID(enum_cls, "ordinal", "()I");
			env->DeleteLocalRef(enum_cls);
		}
		uint8_t mask = 0;
		const jsize n = env->GetArrayLength(arr);
		for (jsize i = 0; i < n; ++i) {
			jobject fmt = env->GetObjectArrayElement(arr, i);
			if (fmt != nullptr && m_ordinal != nullptr) {
				const jint ordinal = env->CallIntMethod(fmt, m_ordinal);
				if (!env->ExceptionCheck() && ordinal >= 0 && ordinal < 8) {
					mask |= static_cast<uint8_t>(1u << ordinal);
				}
			}
			env->DeleteLocalRef(fmt);
			if (env->ExceptionCheck()) break;
		}
		env->ExceptionClear();
		env->DeleteLocalRef(arr);
		env->DeleteLocalRef(set);
		if (m_ordinal == nullptr) {
			env->DeleteLocalRef(consumer_cls);
			throwIllegalState(env, "java.lang.Enum.ordinal unavailable");
			return;
		}
		// deliveryPolicy() -> Enum.ordinal(): 0=LATEST, 1=ALL.
		DeliveryPolicy policy = DeliveryPolicy::LATEST;
		jmethodID m_policy = env->GetMethodID(consumer_cls,
				"deliveryPolicy", "()Lcom/serenegiant/usb/DeliveryPolicy;");
		if (m_policy != nullptr) {
			jobject pol = env->CallObjectMethod(consumer, m_policy);
			if (env->ExceptionCheck()) {
				env->ExceptionClear();
				env->DeleteLocalRef(consumer_cls);
				throwIllegalArgument(env, "deliveryPolicy() threw");
				return;
			}
			if (pol != nullptr) {
				const jint p_ord = env->CallIntMethod(pol, m_ordinal);
				env->DeleteLocalRef(pol);
				if (!env->ExceptionCheck()) {
					policy = (p_ord == 1) ? DeliveryPolicy::ALL
							: DeliveryPolicy::LATEST;
				}
			}
		}
		env->DeleteLocalRef(consumer_cls);
		s->pipeline->addConsumer(std::make_shared<ConsumerEntry>(
				env, consumer, on_frame, getVM(), mask, policy));
		return;
	}
	// toArray() missing: the Set is not a Collection — reject.
	env->ExceptionClear();
	env->DeleteLocalRef(set);
	env->DeleteLocalRef(consumer_cls);
	throwIllegalArgument(env,
			"acceptedFormats() must return a java.util.Set");
}

// void nativeRemoveConsumer(long ptr, UvcFrameConsumer consumer)
void nativeRemoveConsumer(JNIEnv* env, jobject thiz, jlong ptr,
		jobject consumer) {
	Session* s = sessionOf(env, ptr);
	if (s == nullptr) return;
	if (consumer == nullptr) {
		throwIllegalArgument(env, "consumer is null");
		return;
	}
	// Matches by object identity (IsSameObject) inside the pipeline.
	s->pipeline->removeConsumer(env, consumer);
}

// List<UvcFormat> nativeGetFormats(long ptr)
jobject nativeGetFormats(JNIEnv* env, jobject thiz, jlong ptr) {
	Session* s = sessionOf(env, ptr);
	if (s == nullptr) return nullptr;
	// java.util.ArrayList<UvcFormat>
	jclass al_cls = env->FindClass("java/util/ArrayList");
	if (al_cls == nullptr) {
		env->ExceptionClear();
		return nullptr;
	}
	jmethodID al_ctor = env->GetMethodID(al_cls, "<init>", "()V");
	jobject list = env->NewObject(al_cls, al_ctor);
	jmethodID al_add = env->GetMethodID(al_cls, "add",
			"(Ljava/lang/Object;)Z");
	if (list == nullptr || al_ctor == nullptr || al_add == nullptr) {
		env->ExceptionClear();
		env->DeleteLocalRef(al_cls);
		throwIllegalState(env, "java.util.ArrayList unavailable");
		return nullptr;
	}
	// UvcFormat(int, int, int, UvcFrameFormat)
	jclass uf_cls = env->FindClass("com/serenegiant/usb/UvcFormat");
	jmethodID uf_ctor = (uf_cls != nullptr)
			? env->GetMethodID(uf_cls, "<init>",
					"(IILcom/serenegiant/usb/UvcFrameFormat;)V")
			: nullptr;
	if (uf_cls == nullptr || uf_ctor == nullptr) {
		env->ExceptionClear();
		if (uf_cls != nullptr) env->DeleteLocalRef(uf_cls);
		env->DeleteLocalRef(al_cls);
		throwIllegalState(env, "UvcFormat class unavailable");
		return nullptr;
	}
	// UvcFrameFormat enum constants (YUYV / MJPEG only — pipeline-derived
	// formats never appear in the camera's format list).
	jclass fmt_cls = env->FindClass("com/serenegiant/usb/UvcFrameFormat");
	jobject yuyv_const = nullptr, mjpeg_const = nullptr;
	if (fmt_cls != nullptr) {
		jfieldID yid = env->GetStaticFieldID(fmt_cls, "YUYV",
				"Lcom/serenegiant/usb/UvcFrameFormat;");
		jfieldID mid = env->GetStaticFieldID(fmt_cls, "MJPEG",
				"Lcom/serenegiant/usb/UvcFrameFormat;");
		if (yid != nullptr) yuyv_const = env->GetStaticObjectField(fmt_cls, yid);
		if (mid != nullptr) mjpeg_const = env->GetStaticObjectField(fmt_cls, mid);
		env->DeleteLocalRef(fmt_cls);
	}
	if ((yuyv_const == nullptr) != (mjpeg_const == nullptr)) {
		// One resolved, one not — inconsistent classloader state; fail
		// loudly rather than silently dropping formats.
		env->DeleteLocalRef(yuyv_const);
		env->DeleteLocalRef(mjpeg_const);
		env->DeleteLocalRef(uf_cls);
		env->DeleteLocalRef(al_cls);
		throwIllegalState(env, "UvcFrameFormat enum unavailable");
		return nullptr;
	}

	uvc_device_info_t* info = s->devh->info;
	if (info != nullptr) {
		uvc_streaming_interface_t* stream_if;
		DL_FOREACH(info->stream_ifs, stream_if) {
			uvc_format_desc_t* fmt_desc;
			DL_FOREACH(stream_if->format_descs, fmt_desc) {
				jobject fmt_obj;
				if (fmt_desc->bDescriptorSubtype
						== UVC_VS_FORMAT_UNCOMPRESSED) {
					fmt_obj = yuyv_const;
				} else if (fmt_desc->bDescriptorSubtype
						== UVC_VS_FORMAT_MJPEG) {
					fmt_obj = mjpeg_const;
				} else {
					continue;  // unknown/compressed formats not exposed
				}
				uvc_frame_desc_t* frame_desc;
				DL_FOREACH(fmt_desc->frame_descs, frame_desc) {
					// libuvc convention: intervals in 100ns units.
					int fps = (frame_desc->dwDefaultFrameInterval > 0)
							? static_cast<int>(10000000
									/ frame_desc->dwDefaultFrameInterval)
							: 0;
					jobject uf = env->NewObject(uf_cls, uf_ctor,
							static_cast<jint>(frame_desc->wWidth),
							static_cast<jint>(frame_desc->wHeight),
							static_cast<jint>(fps), fmt_obj);
					if (uf == nullptr || env->ExceptionCheck()) {
						env->ExceptionClear();
						continue;
					}
					env->CallBooleanMethod(list, al_add, uf);
					env->DeleteLocalRef(uf);
				}
			}
		}
	}
	env->DeleteLocalRef(yuyv_const);
	env->DeleteLocalRef(mjpeg_const);
	env->DeleteLocalRef(uf_cls);
	env->DeleteLocalRef(al_cls);
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		throwIllegalState(env, "format enumeration failed");
		return nullptr;
	}
	return list;
}

// void nativeSetDeviceListener(long ptr, UvcDeviceListener listener)
void nativeSetDeviceListener(JNIEnv* env, jobject thiz, jlong ptr,
		jobject listener) {
	Session* s = sessionOf(env, ptr);
	if (s == nullptr) return;
	// Duck typing: UvcDeviceListener.onButton(II)V and
	// onStatus(IIIILjava/nio/ByteBuffer;)V match the legacy
	// IButtonCallback / IStatusCallback descriptors exactly, so the
	// legacy status/button callback objects accept this listener
	// unchanged. A null listener clears both (setCallback handles null).
	s->camera->setStatusCallback(env, listener);
	s->camera->setButtonCallback(env, listener);
}

// ---------------------------------------------------------------------------
// FrameToken natives
// ---------------------------------------------------------------------------

// private static native void nativeRelease(long handle);
void nativeReleaseFrameToken(JNIEnv* env, jobject thiz, jlong handle) {
	if (handle == 0) return;  // defensive; tokens always carry a real handle
	uvccamera_frame_release(
			reinterpret_cast<UvcFrameHandle>(static_cast<uintptr_t>(handle)));
}

// private static native boolean nativeTryRetain(long handle);
jboolean nativeTryRetainFrameToken(JNIEnv* env, jobject thiz, jlong handle) {
	if (handle == 0) return JNI_FALSE;
	return uvccamera_frame_try_retain(
			reinterpret_cast<UvcFrameHandle>(static_cast<uintptr_t>(handle)))
			? JNI_TRUE : JNI_FALSE;
}

}  // namespace

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

static JNINativeMethod uvc_camera_methods[] = {
	{ "nativeOpen", "(JLcom/serenegiant/usb/UvcCamera;)J",
			reinterpret_cast<void*>(nativeOpen) },
	{ "nativeClose", "(J)V",
			reinterpret_cast<void*>(nativeClose) },
	{ "nativeStartStreaming", "(J)V",
			reinterpret_cast<void*>(nativeStartStreaming) },
	{ "nativeStopStreaming", "(J)V",
			reinterpret_cast<void*>(nativeStopStreaming) },
	{ "nativeSetFormat", "(JIIIIF)V",
			reinterpret_cast<void*>(nativeSetFormat) },
	{ "nativeGetNegotiatedFormat", "(J)Lcom/serenegiant/usb/UvcFormat;",
			reinterpret_cast<void*>(nativeGetNegotiatedFormat) },
	{ "nativeAddConsumer", "(JLcom/serenegiant/usb/UvcFrameConsumer;)V",
			reinterpret_cast<void*>(nativeAddConsumer) },
	{ "nativeRemoveConsumer", "(JLcom/serenegiant/usb/UvcFrameConsumer;)V",
			reinterpret_cast<void*>(nativeRemoveConsumer) },
	{ "nativeGetFormats", "(J)Ljava/util/List;",
			reinterpret_cast<void*>(nativeGetFormats) },
	{ "nativeSetDeviceListener",
			"(JLcom/serenegiant/usb/UvcDeviceListener;)V",
			reinterpret_cast<void*>(nativeSetDeviceListener) },
};

static JNINativeMethod frame_token_methods[] = {
	{ "nativeRelease", "(J)V",
			reinterpret_cast<void*>(nativeReleaseFrameToken) },
	{ "nativeTryRetain", "(J)Z",
			reinterpret_cast<void*>(nativeTryRetainFrameToken) },
};

/**
 * \brief Register the Task 4 JNI native method tables.
 *
 * Registers com.serenegiant.usb.UvcCamera and
 * com.serenegiant.usb.FrameToken. Called from JNI_OnLoad after the VM is
 * stored with setVM(). Failures are logged, not propagated — matching the
 * legacy register_uvccamera behavior.
 *
 * \param[in] env (JNIEnv *) JNI environment.
 * \return 0 on success, -1 if a class could not be found or registered.
 */
int register_uvc_camera(JNIEnv* env) {
	int result = 0;
	jclass clazz = env->FindClass("com/serenegiant/usb/UvcCamera");
	if (clazz != nullptr) {
		if (env->RegisterNatives(clazz, uvc_camera_methods,
				static_cast<jint>(sizeof(uvc_camera_methods)
						/ sizeof(uvc_camera_methods[0]))) < 0) {
			LOGE("register_uvc_camera: UvcCamera RegisterNatives failed");
			result = -1;
		}
		env->DeleteLocalRef(clazz);
	} else {
		LOGE("register_uvc_camera: class 'com/serenegiant/usb/UvcCamera' not found");
		result = -1;
		env->ExceptionClear();
	}
	clazz = env->FindClass("com/serenegiant/usb/FrameToken");
	if (clazz != nullptr) {
		if (env->RegisterNatives(clazz, frame_token_methods,
				static_cast<jint>(sizeof(frame_token_methods)
						/ sizeof(frame_token_methods[0]))) < 0) {
			LOGE("register_uvc_camera: FrameToken RegisterNatives failed");
			result = -1;
		}
		env->DeleteLocalRef(clazz);
	} else {
		LOGE("register_uvc_camera: class 'com/serenegiant/usb/FrameToken' not found");
		result = -1;
		env->ExceptionClear();
	}
	return result;
}
