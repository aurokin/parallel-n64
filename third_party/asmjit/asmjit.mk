# asmjit: the code emitter of the generated-code engines. See UPSTREAM.md.
#
# Included by Makefile.common when an engine that needs it is built. A source
# file that includes an asmjit header is added to ASMJIT_USER_SOURCES_CXX so
# that the top-level Makefile compiles it as C++20.

ASMJIT_DIR         := $(ROOT_DIR)/third_party/asmjit
ASMJIT_SOURCES_CXX := $(sort $(wildcard $(ASMJIT_DIR)/asmjit/*/*.cpp))
ASMJIT_DEFINES     := -DASMJIT_STATIC -DASMJIT_NO_FOREIGN
ASMJIT_INCFLAGS    := -I$(ASMJIT_DIR)
ASMJIT_STD         := -std=c++20
