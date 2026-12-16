DEBUG=0
WITH_CRC=brumme
HAVE_VULKAN_DEBUG=0
HAVE_RSP_DUMP=0
HAVE_PARALLEL?=1
# paraLLEl-RSP: 1 builds it in beside CXD4 (and the RSP option's "auto"
# selects it), 0 builds CXD4 only. "auto" resolves below: 1 where the build is
# made and tested (platform unix on x86-64), 0 for every other platform.
HAVE_PARALLEL_RSP?=auto
HAVE_LTCG ?= 0

DYNAFLAGS :=
INCFLAGS  :=
COREFLAGS :=
CPUFLAGS  :=

UNAME=$(shell uname -a)

ifeq ($(HAVE_VULKAN_DEBUG),1)
HAVE_RSP_DUMP=1
endif

# Dirs
ROOT_DIR := .
LIBRETRO_DIR := $(ROOT_DIR)/libretro

ifeq ($(platform),)
   platform = unix
   ifeq ($(UNAME),)
      platform = win
   else ifneq ($(findstring MINGW,$(UNAME)),)
      platform = win
   else ifneq ($(findstring Darwin,$(UNAME)),)
      platform = osx
   else ifneq ($(findstring win,$(UNAME)),)
      platform = win
   endif
endif

# Host CPU on macOS, for the cross-compile branch of the OS X section.
ifneq ($(findstring Darwin,$(UNAME)),)
   arch = intel
   ifeq ($(shell uname -p),arm)
      arch = arm
   endif
endif

# Cross compile ?

ifeq (,$(ARCH))
   ARCH = $(shell uname -m)
endif

# Target Dynarec. 32-bit x86 has no recompiler and runs the cached
# interpreter (docs/adr/0030-drop-the-32-bit-x86-recompiler.md); it keeps the
# SSE2 baseline the removed recompiler required, which CXD4's vector paths and
# the FPU's host rounding (fpu_ops.c) use.
WITH_DYNAREC = $(ARCH)

ifeq ($(ARCH), $(filter $(ARCH), i386 i686))
   WITH_DYNAREC =
   CPUFLAGS += -msse -msse2
   CFLAGS += -DARCH_MIN_SSE2
   CXXFLAGS += -DARCH_MIN_SSE2
else ifeq ($(ARCH), $(filter $(ARCH), aarch64))
   WITH_DYNAREC = aarch64
endif

ifeq ($(HAVE_VULKAN_DEBUG),1)
TARGET_NAME := paralleish_debug
else
TARGET_NAME := paralleish
endif

CC_AS ?= $(CC)

# Eight characters, not git's default: the default grows with the number of
# objects in the clone, which made the same commit build different binaries
# on different checkouts.
GIT_VERSION ?= " $(shell git rev-parse --short=8 HEAD || echo unknown)"
ifneq ($(GIT_VERSION)," unknown")
   COREFLAGS += -DGIT_VERSION=\"$(GIT_VERSION)\"
endif

# Unix
ifneq (,$(findstring unix,$(platform)))
   TARGET := $(TARGET_NAME)_libretro.so
   LDFLAGS += -shared -Wl,--no-undefined
   ifeq ($(DEBUG_JIT),)
      LDFLAGS += -Wl,--version-script=$(LIBRETRO_DIR)/link.T
   endif
   fpic = -fPIC
   LDFLAGS += -lpthread

# OS X
else ifneq (,$(findstring osx,$(platform)))
   TARGET := $(TARGET_NAME)_libretro.dylib
   LDFLAGS += -dynamiclib
   MINVERSION := -mmacosx-version-min=10.7
   OSXVER = `sw_vers -productVersion | cut -d. -f 2`
   OSX_LT_MAVERICKS = `(( $(OSXVER) <= 9)) && echo "YES"`
   LDFLAGS += $(MINVERSION)
   LDFLAGS += -stdlib=libc++
   fpic = -fPIC
   PLATCFLAGS += -D__MACOSX__ -DOSX
   PLATFORM_EXT := unix
   PLATCFLAGS += -DHAVE_POSIX_MEMALIGN

   ifeq ($(shell uname -p),arm)
	WITH_DYNAREC = 
	CFLAGS += -DDONT_WANT_ARM_OPTIMIZATIONS
   endif

   # Target Dynarec
   ifeq ($(ARCH), $(filter $(ARCH), ppc))
      WITH_DYNAREC =
   endif

   ifeq ($(CROSS_COMPILE),1)
		TARGET_RULE   = -target $(LIBRETRO_APPLE_PLATFORM) -isysroot $(LIBRETRO_APPLE_ISYSROOT)
		CFLAGS   += $(TARGET_RULE)
		CPPFLAGS += $(TARGET_RULE)
		CXXFLAGS += $(TARGET_RULE)
		LDFLAGS  += $(TARGET_RULE)

       ifeq ($(arch),arm)
	WITH_DYNAREC = 
	CFLAGS += -DDONT_WANT_ARM_OPTIMIZATIONS
       endif
   endif

	CFLAGS  += $(ARCHFLAGS)
	CXXFLAGS  += $(ARCHFLAGS)
	LDFLAGS += $(ARCHFLAGS)

# Windows
else ifneq (,$(findstring win,$(platform)))
   TARGET := $(TARGET_NAME)_libretro.dll
   LDFLAGS += -shared -static-libgcc -static-libstdc++ -lwinmm -lgdi32 -Wl,-Bstatic,--whole-archive -lwinpthread -Wl,--no-whole-archive,-Bdynamic
   PLATFORM_EXT := win32
   CC ?= gcc
   CXX ?= g++

endif

# Only x86-64 Linux/Unix is built and tested with paraLLEl-RSP; macOS, MinGW
# and other architectures stay CXD4-only until someone builds and tests them.
# Pass HAVE_PARALLEL_RSP=1 to opt in. (Android builds from jni/Android.mk.)
ifeq ($(HAVE_PARALLEL_RSP),auto)
   ifeq ($(platform)/$(WITH_DYNAREC),unix/x86_64)
      override HAVE_PARALLEL_RSP = 1
   else
      override HAVE_PARALLEL_RSP = 0
   endif
endif

ifneq ($(SANITIZER),)
    CFLAGS   += -fsanitize=$(SANITIZER)
    CXXFLAGS += -fsanitize=$(SANITIZER)
    LDFLAGS  += -fsanitize=$(SANITIZER)
endif

ifneq ($(HAVE_PARALLEL),1)
   $(error ParaLLEl-RDP (HAVE_PARALLEL=1) is required)
endif

include Makefile.common

# Diagnostic VR4300 timing instrument (docs/CPU_TIMING_INSTRUMENT.md). Never
# set for a build that ships. Objects are built in the tree, so clean when
# switching it on or off.
ifeq ($(CPU_TIMING_INSTRUMENT), 1)
   COREFLAGS += -DCPU_TIMING_INSTRUMENT
   SOURCES_C += $(CORE_DIR)/src/r4300/cpu_timing_instrument.c
endif

# Parameter values of the VR4300 cost model for this build, over the nominal
# table: the list syntax of r4300/cpu_time_model.h, for example
# CPU_TIME_COSTS=high or CPU_TIME_COSTS=icache_fill=46,store_busy=0. They
# apply only while the development switch PARALLEL_N64_CPU_TIME turns the
# model on, and the core logs the values it uses. Clean when changing it.
ifneq ($(CPU_TIME_COSTS),)
   COREFLAGS += -DCPU_TIME_BUILD_COSTS='"$(CPU_TIME_COSTS)"'
endif

COREFLAGS += -D__LIBRETRO__ -DM64P_PLUGIN_API -DM64P_CORE_PROTOTYPES -D_ENDUSER_RELEASE -DSINC_LOWER_QUALITY

LD = $(CXX)

ifeq ($(DEBUG), 1)
   CPUOPTS += -O0 -g
else
   CPUOPTS += -Ofast -DNDEBUG
ifneq ($(findstring Darwin,$(UNAME)),)
   CPUOPTS += -flto
else ifneq ($(shell $(CC) -v 2>&1 | grep -c "clang"),1)
   CPUOPTS += -fipa-pta
endif
endif

# -MP keeps a deleted header from breaking incremental builds.
CFLAGS   += -MMD -MP
CXXFLAGS += -MMD -MP -std=c++0x

CFLAGS += -DINLINE="inline"
CXXFLAGS += -DINLINE="inline"

# Fix for GCC 10, make sure its added to all stages of the compiler
ifeq "$(shell expr `gcc -dumpversion` \>= 10)" "1"
  CPUFLAGS += -fcommon
endif
CFLAGS += -fcommon

# LTO
ifeq ($(HAVE_LTCG),1)
  CPUFLAGS += -flto
endif

# 1: the recompiler also checks bits 63:32 of load/store base registers on its
# inline RDRAM path (off by default; see hacktarux_dynarec.c genbase_sign_check).
ifeq ($(DYNAREC_CHECK_BASE_SIGN_EXTENSION), 1)
  DYNAFLAGS += -DDYNAREC_CHECK_BASE_SIGN_EXTENSION
endif
# 0: the recompiler calls the shared COP1 implementation for every arithmetic
# operation instead of running the common case inline (see gen_fpu_binary).
ifeq ($(DYNAREC_FPU_INLINE), 0)
  DYNAFLAGS += -DDYNAREC_FPU_INLINE=0
endif

ASFLAGS     := $(ASFLAGS) $(CFLAGS) $(CPUFLAGS)

### Finalize ###
OBJECTS     += $(SOURCES_CXX:.cpp=.o) $(SOURCES_C:.c=.o) $(SOURCES_ASM:.S=.o)
CXXFLAGS    += $(CPUOPTS) $(COREFLAGS) $(INCFLAGS) $(INCFLAGS_PLATFORM) $(fpic) $(PLATCFLAGS) $(CPUFLAGS) $(DYNAFLAGS)
CFLAGS      += $(CPUOPTS) $(COREFLAGS) $(INCFLAGS) $(INCFLAGS_PLATFORM) $(fpic) $(PLATCFLAGS) $(CPUFLAGS) $(DYNAFLAGS)

LDFLAGS    += -lm $(fpic) $(CPUFLAGS)

# asmjit needs C++20, and so does every source that includes its headers. The
# later -std wins, so the rest of the tree keeps the standard set above.
ifeq ($(HAVE_ASMJIT), 1)
$(ASMJIT_SOURCES_CXX:.cpp=.o) $(ASMJIT_USER_SOURCES_CXX:.cpp=.o): CXXFLAGS += $(ASMJIT_STD)
endif

all: $(TARGET)
$(TARGET): $(OBJECTS)
	$(LD) -o $@ $(OBJECTS) $(LDFLAGS) $(LIBS)

%.o: %.S
	$(CC_AS) $(ASFLAGS) -c $< -o $@

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

%.o: %.cpp
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f $(OBJECTS) $(TARGET) $(OBJECTS:.o=.d)

.PHONY: clean
-include $(OBJECTS:.o=.d)

print-%:
	@echo '$*=$($*)'
