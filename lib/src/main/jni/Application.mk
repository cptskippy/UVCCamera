#/*
# * UVCCamera
# * library and sample to access to UVC web camera on non-rooted Android device
# * 
# * Copyright (c) 2014-2017 saki t_saki@serenegiant.com
# * 
# * File name: Application.mk
# * 
# * Licensed under the Apache License, Version 2.0 (the "License");
# * you may not use this file except in compliance with the License.
# *  You may obtain a copy of the License at
# * 
# *     http://www.apache.org/licenses/LICENSE-2.0
# * 
# *  Unless required by applicable law or agreed to in writing, software
# *  distributed under the License is distributed on an "AS IS" BASIS,
# *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# *  See the License for the specific language governing permissions and
# *  limitations under the License.
# * 
# * All files in the folder are under this Apache License, Version 2.0.
# * Files in the jni/libjpeg, jni/libusb, jin/libuvc, jni/rapidjson folder may have a different license, see the respective files.
#*/

# This is just for mips, if you really needs MSA, un-comment and build with GCC.
# Note: Supporting GCC on NDK is already deprecated and GCC will be removed from NDK soon.
#NDK_TOOLCHAIN_VERSION := 4.9

# Bumped to android-29 to match the library minSdk (design doc Platform
# Requirements) — also the API level at which bionic exposes aligned_alloc(),
# which FramePool uses. 16 KB page alignment comes from APP_LDFLAGS below.
APP_PLATFORM := android-29
APP_ABI := armeabi-v7a arm64-v8a x86_64
#APP_OPTIM := debug
APP_OPTIM := release

# Force 16 KB page alignment for Android 15+ compatibility
# https://developer.android.com/guide/practices/page-sizes
APP_LDFLAGS := -Wl,-z,max-page-size=16384

# C++17 (design doc Platform Requirements; ndk-build equivalent of CMAKE_CXX_STANDARD 17)
APP_CPPFLAGS := -std=c++17

# Static libc++. The ndk-build default (APP_STL=system) links no C++ runtime,
# which is fine only while no out-of-line STL symbols are used; the frame-pool
# code needs libc++'s (std::mutex, __throw_length_error, ...). Static keeps
# libUVCCamera.so self-contained with no libc++_shared.so runtime coupling.
APP_STL := c++_static
