# Host acceptance harness for the native frame layer (design Task 2).
#
#   make check        build + run under ASan+UBSan
#   make check-tsan   build + run under ThreadSanitizer
#   make clean
#
# Requirements: a C++17 compiler and a JDK for jni.h (pulled in transitively
# via libuvc_config.h -> utilbase.h). Set JAVA_HOME if javac is not on PATH.

REPO := $(abspath $(dir $(MAKEFILE_LIST))../..)
JNI := $(REPO)/lib/src/main/jni
SRC := test_task2.cpp $(JNI)/UVCCamera/FramePool.cpp $(JNI)/UVCCamera/uvccamera_internal.cpp

# JDK providing jni.h: JAVA_HOME if set, else javac on PATH.
JAVA_HOME ?= $(patsubst %/bin/javac,%,$(shell command -v javac 2>/dev/null))

CXX ?= g++
CXXFLAGS := -std=c++17 -g -O1 -pthread \
	-I$(JNI)/UVCCamera -I$(JNI)/libuvc/include -I$(JNI)/libusb -I$(JNI) \
	-I$(REPO)/include -I$(JAVA_HOME)/include -I$(JAVA_HOME)/include/linux

.PHONY: check check-tsan clean
check: build/test_task2_asan
	./build/test_task2_asan

check-tsan: build/test_task2_tsan
	./build/test_task2_tsan

build/test_task2_asan: $(SRC)
	@mkdir -p build
	@test -f "$(JAVA_HOME)/include/jni.h" || { \
		echo "error: jni.h not found under '$(JAVA_HOME)' - set JAVA_HOME to a JDK installation"; \
		exit 1; }
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined $(SRC) -o $@

build/test_task2_tsan: $(SRC)
	@mkdir -p build
	@test -f "$(JAVA_HOME)/include/jni.h" || { \
		echo "error: jni.h not found under '$(JAVA_HOME)' - set JAVA_HOME to a JDK installation"; \
		exit 1; }
	$(CXX) $(CXXFLAGS) -fsanitize=thread $(SRC) -o $@

clean:
	rm -rf build
