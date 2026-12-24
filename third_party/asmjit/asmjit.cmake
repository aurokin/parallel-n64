# asmjit as a static library for the unit tests. See UPSTREAM.md.
#
#   include("${CMAKE_SOURCE_DIR}/third_party/asmjit/asmjit.cmake")
#   target_link_libraries(<test> PRIVATE emu_asmjit)
#
# Linking it gives a target the include path, the definitions and C++20.

if(NOT TARGET emu_asmjit)
  file(GLOB emu_asmjit_sources CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/asmjit/*/*.cpp")
  add_library(emu_asmjit STATIC ${emu_asmjit_sources})
  target_include_directories(emu_asmjit PUBLIC "${CMAKE_CURRENT_LIST_DIR}")
  target_compile_definitions(emu_asmjit PUBLIC ASMJIT_STATIC ASMJIT_NO_FOREIGN)
  target_compile_features(emu_asmjit PUBLIC cxx_std_20)
  # The unit tests are configured without a build type; an unoptimized asmjit
  # makes every test that generates code several times slower.
  target_compile_options(emu_asmjit PRIVATE -O2)
  if(UNIX AND NOT APPLE AND NOT ANDROID)
    target_link_libraries(emu_asmjit PUBLIC rt)
  endif()
endif()
