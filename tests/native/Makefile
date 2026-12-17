# Host acceptance harnesses for the native frame layer.
#
#   make check          Task 2 (frame pool + C API), ASan+UBSan
#   make check-tsan     Task 2, ThreadSanitizer
#   make check3         Task 3 (frame pipeline + JNI delivery), ASan+UBSan
#   make check3-tsan    Task 3, ThreadSanitizer
#   make all            check + check3
#   make clean
#
# Requirements: a C++17 compiler and a JDK (jni.h; libjvm for the Task 3
# harness, which embeds a real JVM — the JNI delivery path is under test).
# Set JAVA_HOME if javac is not on PATH.

REPO := $(abspath $(dir $(MAKEFILE_LIST))../..)
JNI := $(REPO)/lib/src/main/jni
JT := $(JNI)/libjpeg-turbo-1.5.0
UV := $(JNI)/UVCCamera

JAVA_HOME ?= $(patsubst %/bin/javac,%,$(shell command -v javac 2>/dev/null))
CXX ?= g++
CC ?= gcc
CXXFLAGS := -std=c++17 -g -O1 -pthread \
	-I$(UV) -I$(JNI)/libuvc/include -I$(JNI)/libusb -I$(JNI) -I$(JT) \
	-I$(JT)/include -I$(REPO)/include \
	-I$(JAVA_HOME)/include -I$(JAVA_HOME)/include/linux

# libjpeg-turbo library sources: exactly the set the Android build compiles
# (its Android.mk is the authority). They are plain C — K&R-era code such as
# jccolext.c does not compile as C++ — so they go through $(CC) into
# per-sanitizer object directories. The jccolext/jdcolext/jdcol565/jdmrg565/
# jdmrgext/jstdhuff/jcstest files in the tree are optional/program files the
# Android build does not compile either; they are left out on purpose.
JT_LIB_SRCS := jaricom jcapimin jcapistd jcarith jccoefct jccolor jcdctmgr \
	jchuff jcinit jcmainct jcmarker jcmaster jcomapi jcparam jcphuff jcprepct \
	jcsample jctrans jdapimin jdapistd jdarith jdatadst jdatadst-tj jdatasrc \
	jdatasrc-tj jdcoefct jdcolor jddctmgr jdhuff jdinput jdmainct jdmarker \
	jdmaster jdmerge jdphuff jdpostct jdsample jdtrans jerror jfdctflt \
	jfdctfst jfdctint jidctflt jidctfst jidctint jidctred jmemmgr jmemnobs \
	jquant1 jquant2 jsimd_none jutils transupp turbojpeg
JT_SRC := $(addprefix $(JT)/,$(addsuffix .c,$(JT_LIB_SRCS)))
JT_CFLAGS := -std=gnu99 -g -O1 -I$(JT) -I$(JT)/include -DSIZEOF_SIZE_T=8

SRC2 := test_task2.cpp $(UV)/FramePool.cpp $(UV)/uvccamera_internal.cpp
SRC3_CPP := test_task3.cpp $(UV)/FramePool.cpp $(UV)/FramePipeline.cpp \
	$(UV)/TransformStage.cpp $(UV)/ConsumerEntry.cpp $(UV)/utilbase.cpp
SRC3_ASAN := $(SRC3_CPP) $(patsubst $(JT)/%.c,build/jt_asan/%.o,$(JT_SRC))
SRC3_TSAN := $(SRC3_CPP) $(patsubst $(JT)/%.c,build/jt_tsan/%.o,$(JT_SRC))

JVM_LIB := $(if $(wildcard $(JAVA_HOME)/lib/server/libjvm.so),$(JAVA_HOME)/lib/server,$(JAVA_HOME)/lib)
JVM_LDLIBS := -L$(JVM_LIB) -ljvm -Wl,-rpath,$(JVM_LIB)

CLASSES := $(abspath build/classes)

.PHONY: all check check-tsan check3 check3-tsan clean

all: check check3

check: build/test_task2_asan
	./build/test_task2_asan

check-tsan: build/test_task2_tsan
	./build/test_task2_tsan

check3: build/test_task3_asan $(CLASSES)/.stamp
	@# LSan off: the embedded JVM's internal native allocations (os::malloc)
	@# are flagged as leaks at exit; the harness's leak guarantees are the
	@# refcount assertions in the tests, which LSan cannot see anyway.
	@ASAN_OPTIONS=detect_leaks=0 ./build/test_task3_asan

check3-tsan: build/test_task3_tsan $(CLASSES)/.stamp
	./build/test_task3_tsan

build/test_task2_asan: $(SRC2)
	@mkdir -p build
	@test -f "$(JAVA_HOME)/include/jni.h" || { \
		echo "error: jni.h not found under '$(JAVA_HOME)' - set JAVA_HOME to a JDK installation"; \
		exit 1; }
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined $(SRC2) -o $@

build/test_task2_tsan: $(SRC2)
	@mkdir -p build
	@test -f "$(JAVA_HOME)/include/jni.h" || { \
		echo "error: jni.h not found under '$(JAVA_HOME)' - set JAVA_HOME to a JDK installation"; \
		exit 1; }
	$(CXX) $(CXXFLAGS) -fsanitize=thread $(SRC2) -o $@

build/test_task3_asan: $(SRC3_ASAN) $(CLASSES)/.stamp
	@mkdir -p build
	@test -f "$(JAVA_HOME)/include/jni.h" || { \
		echo "error: jni.h not found under '$(JAVA_HOME)' - set JAVA_HOME to a JDK installation"; \
		exit 1; }
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined \
		-DHARNESS_CLASSPATH='"$(CLASSES)"' $(SRC3_ASAN) $(JVM_LDLIBS) -o $@

build/test_task3_tsan: $(SRC3_TSAN) $(CLASSES)/.stamp
	@mkdir -p build
	@test -f "$(JAVA_HOME)/include/jni.h" || { \
		echo "error: jni.h not found under '$(JAVA_HOME)' - set JAVA_HOME to a JDK installation"; \
		exit 1; }
	$(CXX) $(CXXFLAGS) -fsanitize=thread \
		-DHARNESS_CLASSPATH='"$(CLASSES)"' $(SRC3_TSAN) $(JVM_LDLIBS) -o $@

build/jt_asan/%.o: $(JT)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(JT_CFLAGS) -fsanitize=address,undefined -c $< -o $@

build/jt_tsan/%.o: $(JT)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(JT_CFLAGS) -fsanitize=thread -c $< -o $@

$(CLASSES)/.stamp: $(wildcard java/com/serenegiant/usb/*.java)
	@mkdir -p $(CLASSES)
	"$(JAVA_HOME)/bin/javac" -d $(CLASSES) $(wildcard java/com/serenegiant/usb/*.java)
	@touch $@

clean:
	rm -rf build