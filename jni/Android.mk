LOCAL_PATH := $(call my-dir)

ROOT_DIR      := $(abspath $(LOCAL_PATH)/..)
LIBRETRO_DIR  := $(ROOT_DIR)/libretro

SOURCES_C     :=
SOURCES_CXX   :=
SOURCES_ASM   :=
INCFLAGS      :=
CFLAGS        :=
CXXFLAGS      :=
DYNAFLAGS     :=
WITH_DYNAREC  :=
# This file is read once for each ABI: nothing may stay from the last one.
HAVE_ASMJIT             :=
BJIT_NATIVE_BACKEND     :=
ASMJIT_SOURCES_CXX      :=
ASMJIT_USER_SOURCES_CXX :=
platform                := android
ARCH                    := $(TARGET_ARCH_ABI)

HAVE_PARALLEL := 1
# Off until paraLLEl-RSP is measured on a device; enabling it makes the binary
# GPLv3, see docs/RELEASE.md.
HAVE_PARALLEL_RSP := 0

# The 64-bit ABIs run the block JIT (Makefile.common), the others the cached
# interpreter. new_dynarec stays beside it until the block JIT has run on a
# device (ADR-0039).
ifeq ($(TARGET_ARCH_ABI),arm64-v8a)
  WITH_DYNAREC := aarch64
endif
ifeq ($(TARGET_ARCH_ABI),x86_64)
  CFLAGS   += -DARCH_MIN_SSE2
  CXXFLAGS += -DARCH_MIN_SSE2
endif

include $(ROOT_DIR)/Makefile.common

COREFLAGS := -ffast-math -DM64P_CORE_PROTOTYPES -D_ENDUSER_RELEASE -DM64P_PLUGIN_API -D__LIBRETRO__ -DINLINE="inline" -DANDROID $(INCFLAGS) $(DYNAFLAGS)

GIT_VERSION := " $(shell git rev-parse --short=8 HEAD || echo unknown)"
ifneq ($(GIT_VERSION)," unknown")
  COREFLAGS += -DGIT_VERSION=\"$(GIT_VERSION)\"
endif

# asmjit and the sources that include it need C++20 (see the Makefile); ndk-build
# takes one standard per module.
ifeq ($(HAVE_ASMJIT),1)
include $(CLEAR_VARS)
LOCAL_MODULE       := paralleish_jit
LOCAL_SRC_FILES    := $(ASMJIT_SOURCES_CXX) $(ASMJIT_USER_SOURCES_CXX)
LOCAL_CFLAGS       := $(COREFLAGS) $(CFLAGS)
LOCAL_CXXFLAGS     := $(ASMJIT_STD) $(COREFLAGS) $(CXXFLAGS)
LOCAL_CPP_FEATURES := exceptions
include $(BUILD_STATIC_LIBRARY)
endif

include $(CLEAR_VARS)
LOCAL_MODULE       := paralleish_libretro
LOCAL_MODULE_FILENAME := paralleish_libretro
LOCAL_SRC_FILES    := $(filter-out $(ASMJIT_SOURCES_CXX) $(ASMJIT_USER_SOURCES_CXX),$(SOURCES_CXX)) $(SOURCES_C) $(SOURCES_ASM)
LOCAL_STATIC_LIBRARIES := $(if $(HAVE_ASMJIT),paralleish_jit)
LOCAL_CFLAGS       := $(COREFLAGS) $(CFLAGS)
LOCAL_CXXFLAGS     := -std=c++11 $(COREFLAGS) $(CXXFLAGS)
# Devices with 16 KB pages need segments aligned to them; NDK 27 still uses 4 KB.
LOCAL_LDFLAGS      := -Wl,-version-script=$(LIBRETRO_DIR)/link.T -Wl,-z,max-page-size=16384
LOCAL_LDLIBS       := -lz -llog
LOCAL_CPP_FEATURES := exceptions
LOCAL_ARM_NEON     := true
LOCAL_ARM_MODE     := arm
include $(BUILD_SHARED_LIBRARY)
