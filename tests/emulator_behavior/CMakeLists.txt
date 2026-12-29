add_test(
  NAME emu.support.benchmark_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_benchmark_contract.py"
)

add_test(
  NAME emu.support.rom_cache_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_rom_cache_contract.py"
)

add_test(
  NAME emu.support.runtime_lock_path_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_runtime_lock_path_contract.py"
)

add_test(
  NAME emu.support.run_tests_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_run_tests_contract.py"
)

add_test(
  NAME emu.support.interactive_load_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_interactive_load_contract.py"
)

add_test(
  NAME emu.support.interactive_lifecycle_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_interactive_lifecycle_contract.py"
)

add_test(
  NAME emu.support.adapter_config_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_adapter_config_contract.py"
)

add_test(
  NAME emu.support.savestate_bridge_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_savestate_bridge_contract.py"
)

add_test(
  NAME emu.support.regression_runner_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_regression_runner_contract.py"
)

add_test(
  NAME emu.support.option_profiles_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_option_profiles_contract.py"
)

add_test(
  NAME emu.support.regression_compare_arms_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_regression_compare_arms_contract.py"
)

add_test(
  NAME emu.support.regression_compare_modes_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_regression_compare_modes_contract.py"
)

add_test(
  NAME emu.support.regression_compare_audio_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_regression_compare_audio_contract.py"
)

add_test(
  NAME emu.support.regression_rdp_coverage_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_regression_rdp_coverage_contract.py"
)

add_test(
  NAME emu.support.regression_state_ledger_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_regression_state_ledger_contract.py"
)

add_test(
  NAME emu.support.conformance_roms_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_conformance_roms_contract.py"
)

add_test(
  NAME emu.support.sweep_input_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_sweep_input_contract.py"
)

add_test(
  NAME emu.support.sweep_verdicts_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_sweep_verdicts_contract.py"
)

add_test(
  NAME emu.support.sweep_run_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_sweep_run_contract.py"
)

add_test(
  NAME emu.support.sweep_report_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_sweep_report_contract.py"
)

# The class E taint variant is a patch that never ships (tools/taint-variants); this fails once the tree moves under it.
add_test(
  NAME emu.support.taint_variant_edge_applies
  COMMAND bash "${CMAKE_SOURCE_DIR}/tools/taint-variants/apply.sh" --check edge
)
set_tests_properties(emu.support.taint_variant_edge_applies PROPERTIES SKIP_RETURN_CODE 77)

# Class E's mask classifier (tools/masks), in the emu-required profile. Both skip (77) where numpy or Pillow is not
# importable; the label optional-deps lets the emu-required gate name that skip instead of failing the run, and a
# landing that cites class E must show a run where they passed.
add_test(
  NAME tools.masks.edge_classify
  COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/masks/run_tests.py" test_edge_classify
)
add_test(
  NAME tools.masks.edge_classify_mutants
  COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/masks/run_tests.py" edge_classify_mutants
)
set_tests_properties(tools.masks.edge_classify tools.masks.edge_classify_mutants PROPERTIES SKIP_RETURN_CODE 77
  LABELS optional-deps)

# The class P taint variant (tools/taint-variants/rrect.patch, never ships): on this tree the patch applies; the
# variant's tree passes --variant and checks that it is exactly the patch applied.
add_test(
  NAME emu.support.taint_variant_rrect
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_taint_variant_rrect_contract.py"
)

# Class P's mask classifier (tools/masks), as class E's: optional-deps, skips (77) without numpy or Pillow.
add_test(
  NAME tools.masks.rrect_classify
  COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/masks/run_tests.py" test_rrect_classify
)
add_test(
  NAME tools.masks.rrect_classify_mutants
  COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/masks/run_tests.py" rrect_classify_mutants
)
set_tests_properties(tools.masks.rrect_classify tools.masks.rrect_classify_mutants PROPERTIES SKIP_RETURN_CODE 77
  LABELS optional-deps)

# The class G taint variant (tools/taint-variants/nspan.patch, never ships): on this tree the patch applies; the
# variant's tree passes --variant and checks that it is exactly the patch applied.
add_test(
  NAME emu.support.taint_variant_nspan
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_taint_variant_nspan_contract.py"
)

# Class G's mask classifier (tools/masks), as class E's: optional-deps, skips (77) without numpy or Pillow.
add_test(
  NAME tools.masks.nspan_classify
  COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/masks/run_tests.py" test_nspan_classify
)
add_test(
  NAME tools.masks.nspan_classify_mutants
  COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/masks/run_tests.py" nspan_classify_mutants
)
set_tests_properties(tools.masks.nspan_classify tools.masks.nspan_classify_mutants PROPERTIES SKIP_RETURN_CODE 77
  LABELS optional-deps)

set(EMU_BEHAVIOR_SUPPORT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/support")

add_test(
  NAME emu.support.hts2phrb_round_trip
  COMMAND bash "${EMU_BEHAVIOR_SUPPORT_DIR}/emu_hts2phrb_round_trip.sh" "$<TARGET_FILE:emu_unit_texture_replacement_provider_test>"
)

add_test(
  NAME emu.support.hts2phrb_loose_inputs_contract
  COMMAND python3 "${EMU_BEHAVIOR_SUPPORT_DIR}/emu_hts2phrb_loose_inputs_contract.py"
)

add_test(
  NAME emu.support.hts2phrb_jabo_contract
  COMMAND python3 "${EMU_BEHAVIOR_SUPPORT_DIR}/emu_hts2phrb_jabo_contract.py"
)

add_test(
  NAME emu.support.hts2phrb_install_contract
  COMMAND python3 "${EMU_BEHAVIOR_SUPPORT_DIR}/emu_hts2phrb_install_contract.py"
)

add_test(
  NAME emu.support.hts2phrb_bounded_memory_contract
  COMMAND python3 "${EMU_BEHAVIOR_SUPPORT_DIR}/emu_hts2phrb_bounded_memory_contract.py"
)


add_test(
  NAME emu.support.gliden64_reference_guardrails
  COMMAND bash "${EMU_BEHAVIOR_SUPPORT_DIR}/emu_gliden64_reference_guardrails.sh"
)

add_test(
  NAME emu.support.rdp_lod_frac_defined_contract
  COMMAND python3 "${EMU_BEHAVIOR_SUPPORT_DIR}/emu_rdp_lod_frac_defined_contract.py"
)

# The class L taint variant still applies to this tree, and no shipped build carries a taint variant.
add_test(
  NAME emu.support.taint_variant_lod
  COMMAND python3 "${EMU_BEHAVIOR_SUPPORT_DIR}/emu_taint_variant_lod_contract.py"
)

add_executable(emu_unit_input_analog_test
  emu_unit_input_analog_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/plugin/emulate_game_controller_via_libretro.c"
)
target_include_directories(emu_unit_input_analog_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
)
target_compile_features(emu_unit_input_analog_test PRIVATE c_std_99)
if(UNIX)
  target_link_libraries(emu_unit_input_analog_test PRIVATE m)
endif()
add_test(NAME emu.unit.input_analog COMMAND emu_unit_input_analog_test)

add_executable(emu_unit_controller_pak_test
  emu_unit_controller_pak_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/game_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/mempak.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/rumblepak.c"
)
target_include_directories(emu_unit_controller_pak_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
)
target_compile_features(emu_unit_controller_pak_test PRIVATE c_std_99)
add_test(NAME emu.unit.controller_pak COMMAND emu_unit_controller_pak_test)

add_executable(emu_unit_pak_choice_test
  emu_unit_pak_choice_test.c
  "${CMAKE_SOURCE_DIR}/libretro/pak_choice.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/game_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/mempak.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/rumblepak.c"
)
target_include_directories(emu_unit_pak_choice_test PRIVATE
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
)
target_compile_features(emu_unit_pak_choice_test PRIVATE c_std_99)
add_test(NAME emu.unit.pak_choice COMMAND emu_unit_pak_choice_test)

add_executable(emu_unit_ahead_saves_test
  emu_unit_ahead_saves_test.c
  "${CMAKE_SOURCE_DIR}/libretro/ahead_saves.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/gb/gb_cart.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/af_rtc.c"
)
target_include_directories(emu_unit_ahead_saves_test PRIVATE
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
)
target_compile_features(emu_unit_ahead_saves_test PRIVATE c_std_99)
add_test(NAME emu.unit.ahead_saves COMMAND emu_unit_ahead_saves_test)

add_executable(emu_unit_transfer_pak_test
  emu_unit_transfer_pak_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/transferpak.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/gb/gb_cart.c"
)
target_include_directories(emu_unit_transfer_pak_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
)
target_compile_features(emu_unit_transfer_pak_test PRIVATE c_std_99)
add_test(NAME emu.unit.transfer_pak COMMAND emu_unit_transfer_pak_test)

add_executable(emu_unit_pif_bounds_test
  emu_unit_pif_bounds_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/pif.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/si_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/game_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/mempak.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/rumblepak.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c"
)
target_include_directories(emu_unit_pif_bounds_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro"
)
target_compile_definitions(emu_unit_pif_bounds_test PRIVATE M64P_CORE_PROTOTYPES M64P_PLUGIN_API __LIBRETRO__)
target_compile_features(emu_unit_pif_bounds_test PRIVATE c_std_99)
add_test(NAME emu.unit.pif_bounds COMMAND emu_unit_pif_bounds_test)

add_executable(emu_unit_rom_settings_test
  emu_unit_rom_settings_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/md5.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/util.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/eeprom.c"
)
target_include_directories(emu_unit_rom_settings_test PRIVATE
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
)
target_compile_features(emu_unit_rom_settings_test PRIVATE c_std_99)
add_test(NAME emu.unit.rom_settings COMMAND emu_unit_rom_settings_test)

add_executable(emu_unit_vi_timing_test
  emu_unit_vi_timing_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/vi/vi_controller.c"
)
target_include_directories(emu_unit_vi_timing_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/include"
)
target_compile_features(emu_unit_vi_timing_test PRIVATE c_std_99)
add_test(NAME emu.unit.vi_timing COMMAND emu_unit_vi_timing_test)

add_executable(emu_unit_vi_raster_test
  emu_unit_vi_raster_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/vi/vi_controller.c"
)
target_include_directories(emu_unit_vi_raster_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/include"
)
target_compile_features(emu_unit_vi_raster_test PRIVATE c_std_99)
add_test(NAME emu.unit.vi_raster COMMAND emu_unit_vi_raster_test)

add_executable(emu_unit_rom_timing_test
  emu_unit_rom_timing_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/rom.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/md5.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/util.c"
)
target_include_directories(emu_unit_rom_timing_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/include"
)
target_compile_features(emu_unit_rom_timing_test PRIVATE c_std_99)
add_test(NAME emu.unit.rom_timing COMMAND emu_unit_rom_timing_test)

set(cxd4_dispatch_variants predecode portable)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
  list(APPEND cxd4_dispatch_variants sse2)
endif()
foreach(dispatch IN LISTS cxd4_dispatch_variants)
  set(target "emu_unit_cxd4_dispatch_${dispatch}_test")
  add_executable(${target} emu_unit_cxd4_dispatch_test.c)
  target_include_directories(${target} PRIVATE "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4")
  target_compile_features(${target} PRIVATE c_std_99)
  if(dispatch STREQUAL "portable")
    target_compile_definitions(${target} PRIVATE CXD4_PORTABLE_DISPATCH)
  elseif(dispatch STREQUAL "sse2")
    target_compile_definitions(${target} PRIVATE ARCH_MIN_SSE2)
  endif()
  add_test(NAME emu.unit.cxd4_dispatch_${dispatch} COMMAND ${target})
  set_tests_properties(emu.unit.cxd4_dispatch_${dispatch} PROPERTIES TIMEOUT 10)
endforeach()

add_executable(emu_unit_cxd4_task_vs_slice_test
  emu_unit_cxd4_task_vs_slice_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4/rsp.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c")
target_include_directories(emu_unit_cxd4_task_vs_slice_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_definitions(emu_unit_cxd4_task_vs_slice_test PRIVATE M64P_PLUGIN_API __LIBRETRO__)
target_compile_options(emu_unit_cxd4_task_vs_slice_test PRIVATE -fcommon)
add_test(NAME emu.unit.cxd4_task_vs_slice COMMAND emu_unit_cxd4_task_vs_slice_test)
set_tests_properties(emu.unit.cxd4_task_vs_slice PROPERTIES TIMEOUT 10)

add_executable(emu_unit_rdram_guard_test
  emu_unit_rdram_guard_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c")
target_include_directories(emu_unit_rdram_guard_test PRIVATE "${CMAKE_SOURCE_DIR}/mupen64plus-core/src")
target_compile_features(emu_unit_rdram_guard_test PRIVATE c_std_99)
add_test(NAME emu.unit.rdram_guard COMMAND emu_unit_rdram_guard_test)
set_tests_properties(emu.unit.rdram_guard PROPERTIES TIMEOUT 10)

add_executable(emu_unit_cxd4_dma_test emu_unit_cxd4_dma_test.c)
target_include_directories(emu_unit_cxd4_dma_test PRIVATE "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4")
target_compile_features(emu_unit_cxd4_dma_test PRIVATE c_std_99)
add_test(NAME emu.unit.cxd4_dma COMMAND emu_unit_cxd4_dma_test)
set_tests_properties(emu.unit.cxd4_dma PROPERTIES TIMEOUT 10)

# CXD4's SIMD vector unit against its plain C one, on the two processors whose
# cores are built with SIMD (Makefile, rsp.c).
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|aarch64|arm64|ARM64)$")
  foreach(variant scalar simd)
    set(target "emu_unit_cxd4_vector_unit_${variant}")
    add_executable(${target} emu_unit_cxd4_vector_unit_test.c)
    target_include_directories(${target} PRIVATE
      "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4"
      "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
      "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
      "${CMAKE_SOURCE_DIR}/include")
    target_compile_options(${target} PRIVATE -O2 -fcommon)
  endforeach()
  target_compile_definitions(emu_unit_cxd4_vector_unit_scalar PRIVATE CXD4_VU_SCALAR)
  target_compile_definitions(emu_unit_cxd4_vector_unit_simd PRIVATE __LIBRETRO__ M64P_PLUGIN_API)
  if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    target_compile_definitions(emu_unit_cxd4_vector_unit_simd PRIVATE ARCH_MIN_SSE2)
  endif()
  add_test(NAME emu.unit.cxd4_vector_unit
    COMMAND emu_unit_cxd4_vector_unit_simd $<TARGET_FILE:emu_unit_cxd4_vector_unit_scalar>)
  set_tests_properties(emu.unit.cxd4_vector_unit PROPERTIES TIMEOUT 60)
endif()

# paraLLEl-RSP's JIT (asmjit) on the hosts it has a backend for.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|aarch64|arm64|ARM64)$")
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(parallel_rsp_simd_options "")   # NEON, through SSE2NEON.h
    set(parallel_rsp_simd_definitions "")
  else()
    set(parallel_rsp_simd_options -msse2)
    set(parallel_rsp_simd_definitions ARCH_MIN_SSE2)
  endif()
  include("${CMAKE_SOURCE_DIR}/third_party/asmjit/asmjit.cmake")
  set(parallel_rsp_dir "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-paraLLEl")
  file(GLOB parallel_rsp_core_sources "${parallel_rsp_dir}/rsp/*.cpp")
  set(parallel_rsp_sources
    "${parallel_rsp_dir}/parallel.cpp"
    "${parallel_rsp_dir}/rsp_disasm.cpp"
    "${parallel_rsp_dir}/rsp_jit.cpp"
    "${parallel_rsp_dir}/rsp_jit_vu.cpp"
    "${parallel_rsp_dir}/arch/simd/rsp/rsp_core.cpp"
    ${parallel_rsp_core_sources})
  add_executable(emu_unit_parallel_rsp_halt_gate_test
    emu_unit_parallel_rsp_halt_gate_test.cpp
    ${parallel_rsp_sources})
  target_include_directories(emu_unit_parallel_rsp_halt_gate_test PRIVATE
    "${parallel_rsp_dir}"
    "${parallel_rsp_dir}/arch/simd/rsp"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
    "${CMAKE_SOURCE_DIR}/libretro-common/include")
  target_compile_definitions(emu_unit_parallel_rsp_halt_gate_test PRIVATE
    PARALLEL_INTEGRATION HAVE_PARALLEL_RSP M64P_PLUGIN_API ${parallel_rsp_simd_definitions})
  target_compile_options(emu_unit_parallel_rsp_halt_gate_test PRIVATE ${parallel_rsp_simd_options} -fcommon)
  target_link_libraries(emu_unit_parallel_rsp_halt_gate_test PRIVATE emu_asmjit pthread)
  add_test(NAME emu.unit.parallel_rsp_halt_gate COMMAND emu_unit_parallel_rsp_halt_gate_test)
  set_tests_properties(emu.unit.parallel_rsp_halt_gate PROPERTIES TIMEOUT 10)

  # Both LLE RSPs in one binary, to move a yielded task between them.
  add_executable(emu_unit_rsp_state_roundtrip_test
    emu_unit_rsp_state_roundtrip_test.cpp
    "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4/rsp.c"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c"
    ${parallel_rsp_sources})
  target_include_directories(emu_unit_rsp_state_roundtrip_test PRIVATE
    "${parallel_rsp_dir}"
    "${parallel_rsp_dir}/arch/simd/rsp"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
    "${CMAKE_SOURCE_DIR}/libretro-common/include"
    "${CMAKE_SOURCE_DIR}/libretro")
  target_compile_definitions(emu_unit_rsp_state_roundtrip_test PRIVATE
    PARALLEL_INTEGRATION HAVE_PARALLEL_RSP M64P_PLUGIN_API ${parallel_rsp_simd_definitions} __LIBRETRO__)
  target_compile_options(emu_unit_rsp_state_roundtrip_test PRIVATE ${parallel_rsp_simd_options} -fcommon)
  target_link_libraries(emu_unit_rsp_state_roundtrip_test PRIVATE emu_asmjit pthread)
  add_test(NAME emu.unit.rsp_state_roundtrip COMMAND emu_unit_rsp_state_roundtrip_test)
  set_tests_properties(emu.unit.rsp_state_roundtrip PROPERTIES TIMEOUT 10)

  # Generated RSP programs: the JIT against CXD4, the JIT's code generation
  # levels against each other, and the JIT under the instruction budget
  # against itself with the slices cut elsewhere. Optimized, because the
  # number of cases a run covers is what the test is worth.
  add_executable(emu_unit_rsp_jit_differential_test
    emu_unit_rsp_jit_differential_test.cpp
    "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4/rsp.c"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c"
    ${parallel_rsp_sources})
  target_include_directories(emu_unit_rsp_jit_differential_test PRIVATE
    "${parallel_rsp_dir}"
    "${parallel_rsp_dir}/arch/simd/rsp"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
    "${CMAKE_SOURCE_DIR}/libretro-common/include"
    "${CMAKE_SOURCE_DIR}/libretro")
  target_compile_definitions(emu_unit_rsp_jit_differential_test PRIVATE
    PARALLEL_INTEGRATION HAVE_PARALLEL_RSP M64P_PLUGIN_API ${parallel_rsp_simd_definitions} __LIBRETRO__)
  target_compile_options(emu_unit_rsp_jit_differential_test PRIVATE ${parallel_rsp_simd_options} -fcommon -O2)
  target_link_libraries(emu_unit_rsp_jit_differential_test PRIVATE emu_asmjit pthread)
  add_test(NAME emu.unit.rsp_jit_differential COMMAND emu_unit_rsp_jit_differential_test)
  set_tests_properties(emu.unit.rsp_jit_differential PROPERTIES TIMEOUT 120)

  # Compare both LLE RSPs at every stall timing boundary.
  add_executable(emu_unit_rsp_stall_timing_test
    emu_unit_rsp_stall_timing_test.cpp
    "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4/rsp.c"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c"
    ${parallel_rsp_sources})
  target_include_directories(emu_unit_rsp_stall_timing_test PRIVATE
    "${parallel_rsp_dir}"
    "${parallel_rsp_dir}/arch/simd/rsp"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
    "${CMAKE_SOURCE_DIR}/libretro-common/include"
    "${CMAKE_SOURCE_DIR}/libretro")
  target_compile_definitions(emu_unit_rsp_stall_timing_test PRIVATE
    PARALLEL_INTEGRATION HAVE_PARALLEL_RSP M64P_PLUGIN_API ${parallel_rsp_simd_definitions} __LIBRETRO__)
  target_compile_options(emu_unit_rsp_stall_timing_test PRIVATE ${parallel_rsp_simd_options} -fcommon -O2)
  target_link_libraries(emu_unit_rsp_stall_timing_test PRIVATE emu_asmjit pthread)
  add_test(NAME emu.unit.rsp_stall_timing COMMAND emu_unit_rsp_stall_timing_test)
  set_tests_properties(emu.unit.rsp_stall_timing PROPERTIES TIMEOUT 60)

  # The recompiler running ahead of its slices against CXD4, which does not.
  add_executable(emu_unit_rsp_run_ahead_test
    emu_unit_rsp_run_ahead_test.cpp
    "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4/rsp.c"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c"
    ${parallel_rsp_sources})
  target_include_directories(emu_unit_rsp_run_ahead_test PRIVATE
    "${parallel_rsp_dir}"
    "${parallel_rsp_dir}/arch/simd/rsp"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
    "${CMAKE_SOURCE_DIR}/libretro-common/include"
    "${CMAKE_SOURCE_DIR}/libretro")
  target_compile_definitions(emu_unit_rsp_run_ahead_test PRIVATE
    PARALLEL_INTEGRATION HAVE_PARALLEL_RSP M64P_PLUGIN_API ${parallel_rsp_simd_definitions} __LIBRETRO__)
  target_compile_options(emu_unit_rsp_run_ahead_test PRIVATE ${parallel_rsp_simd_options} -fcommon -O2)
  target_link_libraries(emu_unit_rsp_run_ahead_test PRIVATE emu_asmjit pthread)
  add_test(NAME emu.unit.rsp_run_ahead COMMAND emu_unit_rsp_run_ahead_test)
  set_tests_properties(emu.unit.rsp_run_ahead PROPERTIES TIMEOUT 60)

  # The recompiler's stall-timing charge table against the model it
  # remembers. RSP_CHARGE_TEST_HOOKS compiles the plugin with the hooks these
  # two need (rsp_jit.hpp); no other target, and no core, defines it. The
  # first is the table's own test. The second is the stall timing test again
  # with every charge of the table checked on the spot.
  foreach(charge_test rsp_charge_cache rsp_stall_timing_shadow)
    if(charge_test STREQUAL "rsp_charge_cache")
      set(charge_test_source emu_unit_rsp_charge_cache_test.cpp)
    else()
      set(charge_test_source emu_unit_rsp_stall_timing_test.cpp)
    endif()
    add_executable(emu_unit_${charge_test}_test
      ${charge_test_source}
      "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4/rsp.c"
      "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c"
      ${parallel_rsp_sources})
    target_include_directories(emu_unit_${charge_test}_test PRIVATE
      "${parallel_rsp_dir}"
      "${parallel_rsp_dir}/arch/simd/rsp"
      "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
      "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
      "${CMAKE_SOURCE_DIR}/libretro-common/include"
      "${CMAKE_SOURCE_DIR}/libretro")
    target_compile_definitions(emu_unit_${charge_test}_test PRIVATE
      PARALLEL_INTEGRATION HAVE_PARALLEL_RSP M64P_PLUGIN_API ${parallel_rsp_simd_definitions} __LIBRETRO__
      RSP_CHARGE_TEST_HOOKS)
    target_compile_options(emu_unit_${charge_test}_test PRIVATE ${parallel_rsp_simd_options} -fcommon -O2)
    target_link_libraries(emu_unit_${charge_test}_test PRIVATE emu_asmjit pthread)
  endforeach()
  add_test(NAME emu.unit.rsp_charge_cache COMMAND emu_unit_rsp_charge_cache_test)
  set_tests_properties(emu.unit.rsp_charge_cache PROPERTIES TIMEOUT 300)
  add_test(NAME emu.unit.rsp_stall_timing.shadow COMMAND emu_unit_rsp_stall_timing_shadow_test)
  set_tests_properties(emu.unit.rsp_stall_timing.shadow PROPERTIES TIMEOUT 120)

  # Both LLE RSPs, task mode and slice mode: one result per instruction.
  add_executable(emu_unit_rsp_run_mode_semantics_test
    emu_unit_rsp_run_mode_semantics_test.cpp
    "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4/rsp.c"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c"
    ${parallel_rsp_sources})
  target_include_directories(emu_unit_rsp_run_mode_semantics_test PRIVATE
    "${parallel_rsp_dir}"
    "${parallel_rsp_dir}/arch/simd/rsp"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
    "${CMAKE_SOURCE_DIR}/libretro-common/include"
    "${CMAKE_SOURCE_DIR}/libretro")
  target_compile_definitions(emu_unit_rsp_run_mode_semantics_test PRIVATE
    PARALLEL_INTEGRATION HAVE_PARALLEL_RSP M64P_PLUGIN_API ${parallel_rsp_simd_definitions} __LIBRETRO__)
  target_compile_options(emu_unit_rsp_run_mode_semantics_test PRIVATE ${parallel_rsp_simd_options} -fcommon)
  target_link_libraries(emu_unit_rsp_run_mode_semantics_test PRIVATE emu_asmjit pthread)
  add_test(NAME emu.unit.rsp_run_mode_semantics COMMAND emu_unit_rsp_run_mode_semantics_test)
  set_tests_properties(emu.unit.rsp_run_mode_semantics PROPERTIES TIMEOUT 30)
endif()

add_executable(emu_unit_cxd4_halt_gate_test emu_unit_cxd4_halt_gate_test.c)
target_include_directories(emu_unit_cxd4_halt_gate_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_definitions(emu_unit_cxd4_halt_gate_test PRIVATE __LIBRETRO__ M64P_PLUGIN_API)
add_test(NAME emu.unit.cxd4_halt_gate COMMAND emu_unit_cxd4_halt_gate_test)
set_tests_properties(emu.unit.cxd4_halt_gate PROPERTIES TIMEOUT 10)

add_executable(emu_unit_dpc_registers_test emu_unit_dpc_registers_test.c)
target_include_directories(emu_unit_dpc_registers_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_dpc_registers_test PRIVATE c_std_99)
add_test(NAME emu.unit.dpc_registers COMMAND emu_unit_dpc_registers_test)
set_tests_properties(emu.unit.dpc_registers PROPERTIES TIMEOUT 10)

add_executable(emu_unit_cxd4_dpc_registers_test emu_unit_cxd4_dpc_registers_test.c)
target_include_directories(emu_unit_cxd4_dpc_registers_test PRIVATE "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4")
target_compile_features(emu_unit_cxd4_dpc_registers_test PRIVATE c_std_99)
add_test(NAME emu.unit.cxd4_dpc_registers COMMAND emu_unit_cxd4_dpc_registers_test)
set_tests_properties(emu.unit.cxd4_dpc_registers PROPERTIES TIMEOUT 10)

add_executable(emu_unit_cp0_exception_cause_test
  emu_unit_cp0_exception_cause_test.c
  support/cpu_time_model_off.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/exception.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/interrupt.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/scheduler.c"
)
target_include_directories(emu_unit_cp0_exception_cause_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
)
target_compile_definitions(emu_unit_cp0_exception_cause_test PRIVATE M64P_CORE_PROTOTYPES)
target_compile_features(emu_unit_cp0_exception_cause_test PRIVATE c_std_99)
add_test(NAME emu.unit.cp0_exception_cause COMMAND emu_unit_cp0_exception_cause_test)

# The master clock's arithmetic and the event queue on their own.
add_executable(emu_unit_scheduler_test
  emu_unit_scheduler_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/scheduler.c"
)
target_include_directories(emu_unit_scheduler_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
)
target_compile_features(emu_unit_scheduler_test PRIVATE c_std_99)
add_test(NAME emu.unit.scheduler COMMAND emu_unit_scheduler_test)

# The queue in interrupt.c against the Count-based queue it replaced.
add_executable(emu_unit_event_queue_count_order_test
  emu_unit_event_queue_count_order_test.c
  support/cpu_time_model_off.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/interrupt.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/scheduler.c"
)
target_include_directories(emu_unit_event_queue_count_order_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
)
target_compile_definitions(emu_unit_event_queue_count_order_test PRIVATE M64P_CORE_PROTOTYPES)
target_compile_features(emu_unit_event_queue_count_order_test PRIVATE c_std_99)
add_test(NAME emu.unit.event_queue_count_order COMMAND emu_unit_event_queue_count_order_test)

# COP1's short way for ordinary single-precision operands against the one
# that asks the host's flags. Built as the core is: -Ofast is what could
# break it.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|aarch64|arm64")
  add_executable(emu_unit_fpu_ordinary_test emu_unit_fpu_ordinary_test.c)
  target_include_directories(emu_unit_fpu_ordinary_test PRIVATE
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
    "${CMAKE_SOURCE_DIR}/libretro"
    "${CMAKE_SOURCE_DIR}/libretro-common/include"
  )
  target_compile_definitions(emu_unit_fpu_ordinary_test PRIVATE M64P_CORE_PROTOTYPES)
  target_compile_options(emu_unit_fpu_ordinary_test PRIVATE -Ofast)
  add_test(NAME emu.unit.fpu_ordinary COMMAND emu_unit_fpu_ordinary_test)
  set_tests_properties(emu.unit.fpu_ordinary PROPERTIES TIMEOUT 60)
endif()

# Savestates record the queue's wrap phase and every load applies the saving
# run's: the real savestates.c, interrupt.c and scheduler.c.
add_executable(emu_unit_savestate_wrap_phase_test
  emu_unit_savestate_wrap_phase_test.c
  support/cpu_time_model_off.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/savestates.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_bus.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/scheduler.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/util.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/interrupt.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c")
target_include_directories(emu_unit_savestate_wrap_phase_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/libretro-common/include")
target_compile_definitions(emu_unit_savestate_wrap_phase_test PRIVATE M64P_CORE_PROTOTYPES)
target_compile_features(emu_unit_savestate_wrap_phase_test PRIVATE c_std_99)
add_test(NAME emu.unit.savestate_wrap_phase COMMAND emu_unit_savestate_wrap_phase_test)

# The same sources configured as the ARM/AArch64 new_dynarec builds compile
# them, which takes interrupt.c's new_dynarec delivery branch.
add_executable(emu_unit_cp0_exception_cause_new_dynarec_test
  emu_unit_cp0_exception_cause_test.c
  support/cpu_time_model_off.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/exception.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/interrupt.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/scheduler.c"
)
target_include_directories(emu_unit_cp0_exception_cause_new_dynarec_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
)
target_compile_definitions(emu_unit_cp0_exception_cause_new_dynarec_test PRIVATE
  M64P_CORE_PROTOTYPES NEW_DYNAREC=4)
target_compile_features(emu_unit_cp0_exception_cause_new_dynarec_test PRIVATE c_std_99)
add_test(NAME emu.unit.cp0_exception_cause_new_dynarec
  COMMAND emu_unit_cp0_exception_cause_new_dynarec_test)

add_executable(emu_unit_hires_cache_path_test emu_unit_hires_cache_path_test.cpp)
target_include_directories(emu_unit_hires_cache_path_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_cache_path_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_cache_path COMMAND emu_unit_hires_cache_path_test)
add_test(NAME emu.unit.hires_game_ident
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_hires_game_ident_vectors.py"
    "$<TARGET_FILE:emu_unit_hires_cache_path_test>"
    "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/hires_game_ident.json")

add_executable(emu_unit_utf8_file_test
  emu_unit_utf8_file_test.cpp
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/utf8_file.cpp"
)
target_include_directories(emu_unit_utf8_file_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_utf8_file_test PRIVATE cxx_std_11)
add_test(NAME emu.unit.utf8_file COMMAND emu_unit_utf8_file_test)

find_package(Threads REQUIRED)
add_executable(emu_unit_texture_replacement_provider_test
  emu_unit_texture_replacement_provider_test.cpp
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/texture_replacement.cpp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/utf8_file.cpp"
  # LOGI/LOGW/LOGE route through Util::interface_log.
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util/logging.cpp"
)
target_include_directories(emu_unit_texture_replacement_provider_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util"
)
# Exercise the renderer's resident-image key without constructing a Vulkan device.
target_include_directories(emu_unit_texture_replacement_provider_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/vulkan"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/volk"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/vulkan-headers/include"
)
target_compile_options(emu_unit_texture_replacement_provider_test PRIVATE -fno-access-control)
target_compile_features(emu_unit_texture_replacement_provider_test PRIVATE cxx_std_17)
target_link_libraries(emu_unit_texture_replacement_provider_test PRIVATE Threads::Threads z)
add_test(NAME emu.unit.texture_replacement_provider COMMAND emu_unit_texture_replacement_provider_test)

add_executable(emu_unit_hires_hts_cache_test
  emu_unit_hires_hts_cache_test.cpp
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/texture_replacement.cpp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/utf8_file.cpp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util/logging.cpp"
)
target_include_directories(emu_unit_hires_hts_cache_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util"
)
target_compile_options(emu_unit_hires_hts_cache_test PRIVATE -fno-access-control)
target_compile_features(emu_unit_hires_hts_cache_test PRIVATE cxx_std_17)
target_link_libraries(emu_unit_hires_hts_cache_test PRIVATE Threads::Threads z)
add_test(NAME emu.unit.hires_hts_cache COMMAND emu_unit_hires_hts_cache_test)

add_executable(emu_unit_hires_folder_pack_test
  emu_unit_hires_folder_pack_test.cpp
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/texture_replacement.cpp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/utf8_file.cpp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util/logging.cpp"
)
target_include_directories(emu_unit_hires_folder_pack_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util"
)
target_compile_options(emu_unit_hires_folder_pack_test PRIVATE -fno-access-control)
target_compile_features(emu_unit_hires_folder_pack_test PRIVATE cxx_std_17)
target_link_libraries(emu_unit_hires_folder_pack_test PRIVATE Threads::Threads z)
add_test(NAME emu.unit.hires_folder_pack COMMAND emu_unit_hires_folder_pack_test)

add_executable(emu_unit_hires_residency_test
  emu_unit_hires_residency_test.cpp
)
target_include_directories(emu_unit_hires_residency_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_residency_test PRIVATE cxx_std_11)
add_test(NAME emu.unit.hires_residency COMMAND emu_unit_hires_residency_test)

add_executable(emu_unit_hires_loader_test
  emu_unit_hires_loader_test.cpp
  # The loader's worker thread registers its thread index
  # (Util::register_thread_index); thread_id.cpp logs through Util::interface_log.
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util/thread_id.cpp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util/logging.cpp"
)
target_include_directories(emu_unit_hires_loader_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util"
)
target_compile_features(emu_unit_hires_loader_test PRIVATE cxx_std_11)
target_link_libraries(emu_unit_hires_loader_test PRIVATE pthread)
add_test(NAME emu.unit.hires_loader COMMAND emu_unit_hires_loader_test)

add_executable(emu_unit_hires_mip_filter_test
  emu_unit_hires_mip_filter_test.cpp
)
target_include_directories(emu_unit_hires_mip_filter_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_mip_filter_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_mip_filter COMMAND emu_unit_hires_mip_filter_test)

# Replacement mip chain: area reduce on NPOT sizes, 2x2 box identity on POT sizes.
add_executable(emu_unit_hires_edge_fill_test emu_unit_hires_edge_fill_test.cpp)
target_include_directories(emu_unit_hires_edge_fill_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_edge_fill_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_edge_fill COMMAND emu_unit_hires_edge_fill_test)

add_executable(emu_unit_hires_mip_chain_test emu_unit_hires_mip_chain_test.cpp)
target_include_directories(emu_unit_hires_mip_chain_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_mip_chain_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_mip_chain COMMAND emu_unit_hires_mip_chain_test)

add_executable(emu_unit_hires_jabo_key_test
  emu_unit_hires_jabo_key_test.cpp
)
target_include_directories(emu_unit_hires_jabo_key_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_jabo_key_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_jabo_key COMMAND emu_unit_hires_jabo_key_test)

add_executable(emu_unit_hires_addressing_test
  emu_unit_hires_addressing_test.cpp
)
target_include_directories(emu_unit_hires_addressing_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_addressing_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_addressing COMMAND emu_unit_hires_addressing_test)

add_executable(emu_unit_hires_copy_addressing_test
  emu_unit_hires_copy_addressing_test.cpp
)
target_include_directories(emu_unit_hires_copy_addressing_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_copy_addressing_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_copy_addressing COMMAND emu_unit_hires_copy_addressing_test)

add_executable(emu_unit_hires_tile_levels_test emu_unit_hires_tile_levels_test.cpp)
target_include_directories(emu_unit_hires_tile_levels_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_tile_levels_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_tile_levels COMMAND emu_unit_hires_tile_levels_test)

# The whole renderer as the core builds it (parallel-rdp/config.mk), for tests
# that drive a CommandProcessor on lavapipe.
set(EMU_PARALLEL_RDP_DIR "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp")
file(GLOB EMU_PARALLEL_RDP_RENDERER_SOURCES CONFIGURE_DEPENDS "${EMU_PARALLEL_RDP_DIR}/parallel-rdp/*.cpp")
set(EMU_PARALLEL_RDP_SOURCES ${EMU_PARALLEL_RDP_RENDERER_SOURCES})
foreach(source
    vulkan/buffer.cpp vulkan/buffer_pool.cpp vulkan/command_buffer.cpp vulkan/command_pool.cpp
    vulkan/context.cpp vulkan/cookie.cpp vulkan/descriptor_set.cpp vulkan/device.cpp
    vulkan/event_manager.cpp vulkan/fence.cpp vulkan/fence_manager.cpp vulkan/image.cpp
    vulkan/indirect_layout.cpp vulkan/memory_allocator.cpp vulkan/pipeline_event.cpp
    vulkan/query_pool.cpp vulkan/render_pass.cpp vulkan/sampler.cpp vulkan/semaphore.cpp
    vulkan/semaphore_manager.cpp vulkan/shader.cpp vulkan/texture/texture_format.cpp
    util/arena_allocator.cpp util/logging.cpp util/thread_id.cpp util/aligned_alloc.cpp
    util/timer.cpp util/timeline_trace_file.cpp util/environment.cpp util/thread_name.cpp
    volk/volk.c)
  list(APPEND EMU_PARALLEL_RDP_SOURCES "${EMU_PARALLEL_RDP_DIR}/${source}")
endforeach()
add_library(emu_parallel_rdp STATIC EXCLUDE_FROM_ALL ${EMU_PARALLEL_RDP_SOURCES})
target_include_directories(emu_parallel_rdp PUBLIC
  "${EMU_PARALLEL_RDP_DIR}/parallel-rdp"
  "${EMU_PARALLEL_RDP_DIR}/volk"
  "${EMU_PARALLEL_RDP_DIR}/vulkan"
  "${EMU_PARALLEL_RDP_DIR}/vulkan-headers/include"
  "${EMU_PARALLEL_RDP_DIR}/util"
)
target_compile_features(emu_parallel_rdp PUBLIC cxx_std_17)
# Test builds only: compiles in the upscaling fit override (rdp_renderer.cpp),
# which PARALLEL_RDP_TEST_UPSCALING_FIT=off engages so the 8x lavapipe tests keep
# 8x. No shipped build defines it; emu.support.upscaling_fit_override_test_only
# checks that.
target_compile_definitions(emu_parallel_rdp PRIVATE PARALLEL_RDP_TEST_UPSCALING_FIT_OVERRIDE=1)
target_link_libraries(emu_parallel_rdp PUBLIC Threads::Threads ${CMAKE_DL_LIBS} z)

# The replacement rasterizer through the real renderer (upload, binding and
# barrier of every table it reads), on lavapipe only. Skips without lavapipe.
add_executable(emu_unit_hires_renderer_lavapipe_test emu_unit_hires_renderer_lavapipe_test.cpp)
target_link_libraries(emu_unit_hires_renderer_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.hires_renderer_lavapipe COMMAND emu_unit_hires_renderer_lavapipe_test)
set_tests_properties(emu.unit.hires_renderer_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)

# The edge clamp of upscaled texture rectangles through the real renderer, on
# lavapipe only. Skips without lavapipe.
add_executable(emu_unit_tex_rect_edge_clamp_lavapipe_test emu_unit_tex_rect_edge_clamp_lavapipe_test.cpp)
target_link_libraries(emu_unit_tex_rect_edge_clamp_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.tex_rect_edge_clamp_lavapipe COMMAND emu_unit_tex_rect_edge_clamp_lavapipe_test)
set_tests_properties(emu.unit.tex_rect_edge_clamp_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
# 8x alone peaks at about 5.5 GB on lavapipe, over the default suite's 4 GB cap:
# the heavy tier (run-tests.sh --profile emu-heavy) runs it.
# It sets the test-only upscaling fit override, so lavapipe keeps 8x.
add_test(NAME emu.unit.tex_rect_edge_clamp_lavapipe.8x COMMAND emu_unit_tex_rect_edge_clamp_lavapipe_test --scales 8)
set_tests_properties(emu.unit.tex_rect_edge_clamp_lavapipe.8x PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600 LABELS heavy
  ENVIRONMENT PARALLEL_RDP_TEST_UPSCALING_FIT=off)

add_executable(emu_unit_fb_effect_tracker_test emu_unit_fb_effect_tracker_test.cpp)
target_include_directories(emu_unit_fb_effect_tracker_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/vulkan"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/volk"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/vulkan-headers/include"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util")
target_compile_features(emu_unit_fb_effect_tracker_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.fb_effect_tracker COMMAND emu_unit_fb_effect_tracker_test)

# Draws that sample the game's own picture (ADR-0045) at 2x and 4x, on
# lavapipe only. Skips without lavapipe.
add_executable(emu_unit_fb_effect_lavapipe_test emu_unit_fb_effect_lavapipe_test.cpp)
target_link_libraries(emu_unit_fb_effect_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.fb_effect_lavapipe COMMAND emu_unit_fb_effect_lavapipe_test)
set_tests_properties(emu.unit.fb_effect_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
# 8x needs more than the default suite's 4 GB cap on lavapipe: the heavy tier runs it,
# with the test-only upscaling fit override so lavapipe keeps 8x.
add_test(NAME emu.unit.fb_effect_lavapipe.8x COMMAND emu_unit_fb_effect_lavapipe_test --scales 8)
set_tests_properties(emu.unit.fb_effect_lavapipe.8x PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600 LABELS heavy
  ENVIRONMENT PARALLEL_RDP_TEST_UPSCALING_FIT=off)

# The texels of the second combiner cycle through the real renderer, on lavapipe
# only: TEXEL1 is the next pixel's TEXEL0. Skips without lavapipe.
add_executable(emu_unit_second_cycle_texels_lavapipe_test emu_unit_second_cycle_texels_lavapipe_test.cpp)
target_link_libraries(emu_unit_second_cycle_texels_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.second_cycle_texels_lavapipe COMMAND emu_unit_second_cycle_texels_lavapipe_test)
set_tests_properties(emu.unit.second_cycle_texels_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)

# The footprint clamp of upscaled, replaced texture rectangles through the real
# renderer, on lavapipe only: no replacement tap past the native footprint at
# 2x and 4x, pack-off and 1x images pinned. Skips without lavapipe.
add_executable(emu_unit_replaced_rect_clamp_lavapipe_test emu_unit_replaced_rect_clamp_lavapipe_test.cpp)
target_link_libraries(emu_unit_replaced_rect_clamp_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.replaced_rect_clamp_lavapipe COMMAND emu_unit_replaced_rect_clamp_lavapipe_test)
set_tests_properties(emu.unit.replaced_rect_clamp_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
# 8x needs more than the default suite's 4 GB cap on lavapipe: the heavy tier runs it,
# with the test-only upscaling fit override so lavapipe keeps 8x.
add_test(NAME emu.unit.replaced_rect_clamp_lavapipe.8x COMMAND emu_unit_replaced_rect_clamp_lavapipe_test --scales 8)
set_tests_properties(emu.unit.replaced_rect_clamp_lavapipe.8x PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600 LABELS heavy
  ENVIRONMENT PARALLEL_RDP_TEST_UPSCALING_FIT=off)

# Copy-mode texture rectangles at 2x and 4x: with native-tex-rect off they are
# still snapped and equal 1x scaled; with it on, their image is pinned. On
# lavapipe only. Skips without lavapipe.
add_executable(emu_unit_tex_rect_copy_bleed_lavapipe_test emu_unit_tex_rect_copy_bleed_lavapipe_test.cpp)
target_link_libraries(emu_unit_tex_rect_copy_bleed_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.tex_rect_copy_bleed_lavapipe COMMAND emu_unit_tex_rect_copy_bleed_lavapipe_test)
set_tests_properties(emu.unit.tex_rect_copy_bleed_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)

# Bars and panels drawn as flat triangle pairs cover whole native pixels above
# 1x (rdp_screen_triangle_policy.hpp). Lavapipe only; skips without it.
add_executable(emu_unit_screen_triangle_footprint_lavapipe_test emu_unit_screen_triangle_footprint_lavapipe_test.cpp)
target_link_libraries(emu_unit_screen_triangle_footprint_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.screen_triangle_footprint_lavapipe COMMAND emu_unit_screen_triangle_footprint_lavapipe_test)
set_tests_properties(emu.unit.screen_triangle_footprint_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
# 8x needs more than the default suite's 4 GB cap on lavapipe: the heavy tier runs it,
# with the test-only upscaling fit override so lavapipe keeps 8x.
add_test(NAME emu.unit.screen_triangle_footprint_lavapipe.8x COMMAND emu_unit_screen_triangle_footprint_lavapipe_test --scales 8)
set_tests_properties(emu.unit.screen_triangle_footprint_lavapipe.8x PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600 LABELS heavy
  ENVIRONMENT PARALLEL_RDP_TEST_UPSCALING_FIT=off)

# Snapped texture rectangles (copy mode with fractional edges, 1- and 2-cycle
# controls) at 2x and 4x equal 1x scaled, and 1x RDRAM is pinned; with
# native-tex-rect off, the copy-mode and flip ones still do. Lavapipe only;
# skips without it.
add_executable(emu_unit_tex_rect_copy_snap_lavapipe_test emu_unit_tex_rect_copy_snap_lavapipe_test.cpp)
target_link_libraries(emu_unit_tex_rect_copy_snap_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.tex_rect_copy_snap_lavapipe COMMAND emu_unit_tex_rect_copy_snap_lavapipe_test)
set_tests_properties(emu.unit.tex_rect_copy_snap_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)

# Replacement trilinear LOD against the native LOD at 1x, 2x, 4x and 8x, on lavapipe.
add_executable(emu_unit_hires_lod_lavapipe_test emu_unit_hires_lod_lavapipe_test.cpp)
target_link_libraries(emu_unit_hires_lod_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.hires_lod_lavapipe COMMAND emu_unit_hires_lod_lavapipe_test --scales 124)
set_tests_properties(emu.unit.hires_lod_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
# 8x alone peaks at about 4.8 GB on lavapipe, over the default suite's 4 GB cap:
# the heavy tier (run-tests.sh --profile emu-heavy) runs it.
# It sets the test-only upscaling fit override, so lavapipe keeps 8x.
add_test(NAME emu.unit.hires_lod_lavapipe.8x COMMAND emu_unit_hires_lod_lavapipe_test --scales 8)
set_tests_properties(emu.unit.hires_lod_lavapipe.8x PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600 LABELS heavy
  ENVIRONMENT PARALLEL_RDP_TEST_UPSCALING_FIT=off)

# Native texture LOD where S or T crosses the 16-bit wrap inside a primitive,
# on lavapipe only. Skips without lavapipe.
add_executable(emu_unit_native_lod_wrap_lavapipe_test emu_unit_native_lod_wrap_lavapipe_test.cpp)
target_link_libraries(emu_unit_native_lod_wrap_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.native_lod_wrap_lavapipe COMMAND emu_unit_native_lod_wrap_lavapipe_test)
set_tests_properties(emu.unit.native_lod_wrap_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)

# Interlaced (serrated) scanout through the real VI, from an RDP-drawn
# framebuffer: row order, rows shown, field identity, alternating buffers and
# save/load. Lavapipe only; skips without it. The ctest runs 1x, 2x and 4x
# (about 1.6 GB); 8x needs about 5.4 GB, over the default suite's 4 GB cap: the
# heavy tier (run-tests.sh --profile emu-heavy) runs it. Its renderers set the
# upscaling fit's test-only override, so lavapipe keeps 8x.
add_executable(emu_unit_vi_weave_lavapipe_test emu_unit_vi_weave_lavapipe_test.cpp)
target_link_libraries(emu_unit_vi_weave_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.vi_weave_lavapipe COMMAND emu_unit_vi_weave_lavapipe_test)
set_tests_properties(emu.unit.vi_weave_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
add_test(NAME emu.unit.vi_weave_lavapipe.8x COMMAND emu_unit_vi_weave_lavapipe_test)
set_tests_properties(emu.unit.vi_weave_lavapipe.8x PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 900
  ENVIRONMENT VI_WEAVE_SCALES=8 LABELS heavy)

# The VI's dither filter against its arithmetic, in 16-bit and 32-bit pictures.
# Lavapipe only; skips without it.
add_executable(emu_unit_vi_dither_filter_lavapipe_test emu_unit_vi_dither_filter_lavapipe_test.cpp)
target_link_libraries(emu_unit_vi_dither_filter_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.vi_dither_filter_lavapipe COMMAND emu_unit_vi_dither_filter_lavapipe_test)
set_tests_properties(emu.unit.vi_dither_filter_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)

# LOD_FRACTION as a combiner input in 1-cycle mode, with texture LOD off and on,
# on lavapipe only. Skips without lavapipe.
add_executable(emu_unit_one_cycle_lod_fraction_lavapipe_test emu_unit_one_cycle_lod_fraction_lavapipe_test.cpp)
target_link_libraries(emu_unit_one_cycle_lod_fraction_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.one_cycle_lod_fraction_lavapipe COMMAND emu_unit_one_cycle_lod_fraction_lavapipe_test)
set_tests_properties(emu.unit.one_cycle_lod_fraction_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)

# VI scanout reuse through the real VI: every step's image with reuse equals
# the image without it, and reuse is taken exactly when expected. Lavapipe
# only; skips without it.
add_executable(emu_unit_vi_reuse_lavapipe_test emu_unit_vi_reuse_lavapipe_test.cpp)
target_link_libraries(emu_unit_vi_reuse_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.vi_reuse_lavapipe COMMAND emu_unit_vi_reuse_lavapipe_test)
set_tests_properties(emu.unit.vi_reuse_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)

# One CommandProcessor per Vulkan device (rdp_device.hpp): the test build
# refuses a second live processor on a device, as a debug build does; a release
# build only warns. The test constructs two on one device and expects the
# refusal. Lavapipe only; skips without it.
target_compile_definitions(emu_parallel_rdp PRIVATE PARALLEL_RDP_REFUSE_SHARED_DEVICE=1)
add_executable(emu_unit_processor_per_device_lavapipe_test emu_unit_processor_per_device_lavapipe_test.cpp)
target_link_libraries(emu_unit_processor_per_device_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.processor_per_device_lavapipe COMMAND emu_unit_processor_per_device_lavapipe_test)
set_tests_properties(emu.unit.processor_per_device_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)

# The renderer on a driver that runs out of memory or refuses a submission,
# played by wrapped Vulkan functions. Lavapipe only; skips without it.
add_executable(emu_unit_driver_failure_lavapipe_test emu_unit_driver_failure_lavapipe_test.cpp)
target_link_libraries(emu_unit_driver_failure_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.driver_failure_lavapipe COMMAND emu_unit_driver_failure_lavapipe_test)
set_tests_properties(emu.unit.driver_failure_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)

add_executable(emu_unit_rdram_write_log_test emu_unit_rdram_write_log_test.cpp)
target_include_directories(emu_unit_rdram_write_log_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_rdram_write_log_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdram_write_log COMMAND emu_unit_rdram_write_log_test)

# The upscaling factor fit through a CommandProcessor on lavapipe (128 MiB
# storage buffer range), without the test-only override: the clamp as it
# ships. Skips without lavapipe.
add_executable(emu_unit_upscaling_fit_lavapipe_test emu_unit_upscaling_fit_lavapipe_test.cpp)
target_link_libraries(emu_unit_upscaling_fit_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.upscaling_fit_lavapipe COMMAND emu_unit_upscaling_fit_lavapipe_test)
set_tests_properties(emu.unit.upscaling_fit_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)

# The upscaling fit override above is compiled only into test builds: no
# shipped build file or core source defines its macro, and every core source
# line that names its variable sits under the macro.
add_test(
  NAME emu.support.upscaling_fit_override_test_only
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_upscaling_fit_override_contract.py"
)
set_tests_properties(emu.support.upscaling_fit_override_test_only PROPERTIES SKIP_RETURN_CODE 77)

# Texture dump (ADR-0038): names, decode, directories and the writer without a
# GPU; then dump, edit, convert with hts2phrb and reload through the renderer on
# lavapipe. The round trip skips without lavapipe.
add_executable(emu_unit_hires_dump_test
  emu_unit_hires_dump_test.cpp
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/utf8_file.cpp"
)
target_include_directories(emu_unit_hires_dump_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_dump_test PRIVATE cxx_std_17)
target_link_libraries(emu_unit_hires_dump_test PRIVATE Threads::Threads z)
add_test(NAME emu.unit.hires_dump COMMAND emu_unit_hires_dump_test)

add_executable(emu_unit_hires_dump_lavapipe_test emu_unit_hires_dump_lavapipe_test.cpp)
target_include_directories(emu_unit_hires_dump_lavapipe_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_link_libraries(emu_unit_hires_dump_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.hires_dump_roundtrip_lavapipe
  COMMAND bash "${EMU_BEHAVIOR_SUPPORT_DIR}/emu_hires_dump_roundtrip.sh" "$<TARGET_FILE:emu_unit_hires_dump_lavapipe_test>")
set_tests_properties(emu.unit.hires_dump_roundtrip_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)

add_executable(emu_unit_hires_cutout_policy_test
  emu_unit_hires_cutout_policy_test.cpp
)
target_include_directories(emu_unit_hires_cutout_policy_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_cutout_policy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_cutout_policy COMMAND emu_unit_hires_cutout_policy_test)

add_executable(emu_unit_hires_pass_policy_test
  emu_unit_hires_pass_policy_test.cpp
)
target_include_directories(emu_unit_hires_pass_policy_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_pass_policy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_pass_policy COMMAND emu_unit_hires_pass_policy_test)

add_executable(emu_unit_tile_work_list_bindings_test
  emu_unit_tile_work_list_bindings_test.cpp
)
target_include_directories(emu_unit_tile_work_list_bindings_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_tile_work_list_bindings_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.tile_work_list_bindings COMMAND emu_unit_tile_work_list_bindings_test)

add_executable(emu_unit_message_repeats_test
  emu_unit_message_repeats_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api/callbacks.c")
target_include_directories(emu_unit_message_repeats_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src")
add_test(NAME emu.unit.message_repeats COMMAND emu_unit_message_repeats_test)

add_executable(emu_unit_x_range_test emu_unit_x_range_test.cpp)
target_include_directories(emu_unit_x_range_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_x_range_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.x_range COMMAND emu_unit_x_range_test)

add_executable(emu_unit_tile_binning_left_edge_lavapipe_test emu_unit_tile_binning_left_edge_lavapipe_test.cpp)
target_link_libraries(emu_unit_tile_binning_left_edge_lavapipe_test PRIVATE emu_parallel_rdp)
add_test(NAME emu.unit.tile_binning_left_edge_lavapipe COMMAND emu_unit_tile_binning_left_edge_lavapipe_test)
set_tests_properties(emu.unit.tile_binning_left_edge_lavapipe PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)

add_executable(emu_unit_upscaling_fit_test emu_unit_upscaling_fit_test.cpp)
target_include_directories(emu_unit_upscaling_fit_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_upscaling_fit_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.upscaling_fit COMMAND emu_unit_upscaling_fit_test)

add_executable(emu_unit_hires_tex_rect_lift_test
  emu_unit_hires_tex_rect_lift_test.cpp
)
target_include_directories(emu_unit_hires_tex_rect_lift_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_hires_tex_rect_lift_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_tex_rect_lift COMMAND emu_unit_hires_tex_rect_lift_test)

add_executable(emu_unit_hires_rect_read_test emu_unit_hires_rect_read_test.cpp)
target_include_directories(emu_unit_hires_rect_read_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_hires_rect_read_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_rect_read COMMAND emu_unit_hires_rect_read_test)

add_executable(emu_unit_hires_picture_copy_test emu_unit_hires_picture_copy_test.cpp)
target_include_directories(emu_unit_hires_picture_copy_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_hires_picture_copy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_picture_copy COMMAND emu_unit_hires_picture_copy_test)

add_executable(emu_unit_hires_ci_palette_policy_test
  emu_unit_hires_ci_palette_policy_test.cpp
)
target_include_directories(emu_unit_hires_ci_palette_policy_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_hires_ci_palette_policy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_ci_palette_policy COMMAND emu_unit_hires_ci_palette_policy_test)

add_executable(emu_unit_hires_ci_binding_test emu_unit_hires_ci_binding_test.cpp)
target_include_directories(emu_unit_hires_ci_binding_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_ci_binding_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_ci_binding COMMAND emu_unit_hires_ci_binding_test)

add_executable(emu_unit_hires_compat_view_test emu_unit_hires_compat_view_test.cpp)
target_include_directories(emu_unit_hires_compat_view_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_compat_view_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_compat_view COMMAND emu_unit_hires_compat_view_test)

add_executable(emu_unit_rdp_command_ingest_test
  emu_unit_rdp_command_ingest_test.cpp
)
target_include_directories(emu_unit_rdp_command_ingest_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
)
target_compile_features(emu_unit_rdp_command_ingest_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdp_command_ingest COMMAND emu_unit_rdp_command_ingest_test)

add_executable(emu_unit_rdp_rdram_access_test
  emu_unit_rdp_rdram_access_test.cpp
)
target_include_directories(emu_unit_rdp_rdram_access_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl"
)
# C++11, as the core's Makefile builds the renderer integration.
target_compile_features(emu_unit_rdp_rdram_access_test PRIVATE cxx_std_11)
add_test(NAME emu.unit.rdp_rdram_access COMMAND emu_unit_rdp_rdram_access_test)

add_executable(emu_unit_rdp_load_scissor_test
  emu_unit_rdp_load_scissor_test.cpp
)
target_include_directories(emu_unit_rdp_load_scissor_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl"
)
target_compile_features(emu_unit_rdp_load_scissor_test PRIVATE cxx_std_11)
add_test(NAME emu.unit.rdp_load_scissor COMMAND emu_unit_rdp_load_scissor_test)

add_executable(emu_unit_rdp_async_sync_test
  emu_unit_rdp_async_sync_test.cpp
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c"
)
target_include_directories(emu_unit_rdp_async_sync_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
)
target_compile_features(emu_unit_rdp_async_sync_test PRIVATE cxx_std_11)
add_test(NAME emu.unit.rdp_async_sync COMMAND emu_unit_rdp_async_sync_test)

add_executable(emu_unit_rdp_frame_mapping_test
  emu_unit_rdp_frame_mapping_test.cpp
  "${EMU_BEHAVIOR_SUPPORT_DIR}/rdp_memory_fixture.cpp"
)
target_include_directories(emu_unit_rdp_frame_mapping_test PRIVATE
  "${EMU_BEHAVIOR_SUPPORT_DIR}"
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/vulkan"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/volk"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/vulkan-headers/include"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
)
target_compile_features(emu_unit_rdp_frame_mapping_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdp_frame_mapping COMMAND emu_unit_rdp_frame_mapping_test)

add_executable(emu_unit_vi_frame_state_test emu_unit_vi_frame_state_test.cpp)
target_include_directories(emu_unit_vi_frame_state_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp")
target_compile_features(emu_unit_vi_frame_state_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.vi_frame_state COMMAND emu_unit_vi_frame_state_test)

add_library(emu_obj_rdp_renderer_compile OBJECT EXCLUDE_FROM_ALL
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_renderer.cpp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_hires.cpp"
)
target_include_directories(emu_obj_rdp_renderer_compile PRIVATE
  "${EMU_BEHAVIOR_SUPPORT_DIR}"
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/vulkan"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/volk"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/vulkan-headers/include"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
)
target_compile_features(emu_obj_rdp_renderer_compile PRIVATE cxx_std_17)
add_custom_target(emu_compile_rdp_renderer DEPENDS emu_obj_rdp_renderer_compile)

# The files that join the core to the frontend and to the renderer. Compile
# them with renderer support on every build of the suite so that a
# compile error in them fails the suite, not just the next build of the core.
add_library(emu_obj_core_glue_compile OBJECT
  "${CMAKE_SOURCE_DIR}/libretro/libretro.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel.cpp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/rdp.cpp"
)
target_include_directories(emu_obj_core_glue_compile PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/include"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/plugin/audio_libretro"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/volk"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/vulkan"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/vulkan-headers/include"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util")
target_compile_definitions(emu_obj_core_glue_compile PRIVATE
  HAVE_PARALLEL __LIBRETRO__ M64P_PLUGIN_API M64P_CORE_PROTOTYPES)
target_compile_options(emu_obj_core_glue_compile PRIVATE -fcommon)
target_compile_features(emu_obj_core_glue_compile PRIVATE cxx_std_11)

add_executable(emu_unit_rdp_init_policy_test
  emu_unit_rdp_init_policy_test.cpp
)
target_include_directories(emu_unit_rdp_init_policy_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/vulkan-headers/include"
)
target_compile_features(emu_unit_rdp_init_policy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdp_init_policy COMMAND emu_unit_rdp_init_policy_test)
add_test(
  NAME emu.support.shader_requirements
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_shader_requirements_contract.py" "${CMAKE_SOURCE_DIR}")

add_executable(emu_unit_rdp_device_capability_policy_test
  emu_unit_rdp_device_capability_policy_test.cpp
)
target_include_directories(emu_unit_rdp_device_capability_policy_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/vulkan-headers/include"
)
target_compile_features(emu_unit_rdp_device_capability_policy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdp_device_capability_policy COMMAND emu_unit_rdp_device_capability_policy_test)

add_executable(emu_unit_rdp_memory_path_policy_test
  emu_unit_rdp_memory_path_policy_test.cpp
)
target_include_directories(emu_unit_rdp_memory_path_policy_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
)
target_compile_features(emu_unit_rdp_memory_path_policy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdp_memory_path_policy COMMAND emu_unit_rdp_memory_path_policy_test)

add_executable(emu_unit_rdp_data_structures_test
  emu_unit_rdp_data_structures_test.cpp
)
target_include_directories(emu_unit_rdp_data_structures_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_rdp_data_structures_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdp_data_structures COMMAND emu_unit_rdp_data_structures_test)

add_executable(emu_unit_rdp_triangle_setup_policy_test
  emu_unit_rdp_triangle_setup_policy_test.cpp
)
target_include_directories(emu_unit_rdp_triangle_setup_policy_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_rdp_triangle_setup_policy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdp_triangle_setup_policy COMMAND emu_unit_rdp_triangle_setup_policy_test)

add_executable(emu_unit_rdp_other_modes_policy_test
  emu_unit_rdp_other_modes_policy_test.cpp
)
target_include_directories(emu_unit_rdp_other_modes_policy_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_rdp_other_modes_policy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdp_other_modes_policy COMMAND emu_unit_rdp_other_modes_policy_test)

add_executable(emu_unit_rdp_coverage_test
  emu_unit_rdp_coverage_test.cpp
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_coverage.cpp"
)
target_include_directories(emu_unit_rdp_coverage_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_rdp_coverage_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdp_coverage COMMAND emu_unit_rdp_coverage_test)

add_executable(emu_unit_rdp_scissor_policy_test
  emu_unit_rdp_scissor_policy_test.cpp
)
target_include_directories(emu_unit_rdp_scissor_policy_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_rdp_scissor_policy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdp_scissor_policy COMMAND emu_unit_rdp_scissor_policy_test)

add_executable(emu_unit_rdp_rect_setup_policy_test
  emu_unit_rdp_rect_setup_policy_test.cpp
)
target_include_directories(emu_unit_rdp_rect_setup_policy_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_rdp_rect_setup_policy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdp_rect_setup_policy COMMAND emu_unit_rdp_rect_setup_policy_test)

add_executable(emu_unit_rdp_tex_rect_policy_test
  emu_unit_rdp_tex_rect_policy_test.cpp
)
target_include_directories(emu_unit_rdp_tex_rect_policy_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_rdp_tex_rect_policy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdp_tex_rect_policy COMMAND emu_unit_rdp_tex_rect_policy_test)

add_executable(emu_unit_rdp_screen_triangle_policy_test
  emu_unit_rdp_screen_triangle_policy_test.cpp
)
target_include_directories(emu_unit_rdp_screen_triangle_policy_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_rdp_screen_triangle_policy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.rdp_screen_triangle_policy COMMAND emu_unit_rdp_screen_triangle_policy_test)

add_executable(emu_unit_command_ring_policy_test
  emu_unit_command_ring_policy_test.cpp
)
target_include_directories(emu_unit_command_ring_policy_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_command_ring_policy_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.command_ring_policy COMMAND emu_unit_command_ring_policy_test)

add_executable(emu_unit_command_queue_test
  emu_unit_command_queue_test.cpp
)
target_include_directories(emu_unit_command_queue_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_command_queue_test PRIVATE cxx_std_17)
target_link_libraries(emu_unit_command_queue_test PRIVATE Threads::Threads)
add_test(NAME emu.unit.command_queue COMMAND emu_unit_command_queue_test)
# A lost wake hangs the test.
set_tests_properties(emu.unit.command_queue PROPERTIES TIMEOUT 120)

add_executable(emu_unit_luts_hash_test
  emu_unit_luts_hash_test.cpp
)
target_include_directories(emu_unit_luts_hash_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
)
target_compile_features(emu_unit_luts_hash_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.luts_hash COMMAND emu_unit_luts_hash_test)

add_executable(emu_unit_worker_thread_test
  emu_unit_worker_thread_test.cpp
  # The worker thread registers its thread index (Util::register_thread_index);
  # thread_id.cpp logs through Util::interface_log.
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util/thread_id.cpp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util/logging.cpp"
)
target_include_directories(emu_unit_worker_thread_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/util"
)
target_compile_features(emu_unit_worker_thread_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.worker_thread COMMAND emu_unit_worker_thread_test)

add_test(
  NAME emu.conformance.runtime_smoke_lavapipe
  COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_conformance_runtime_smoke.sh"
)
set_tests_properties(emu.conformance.runtime_smoke_lavapipe PROPERTIES SKIP_RETURN_CODE 77)






# Public conformance test ROMs (tools/conformance), one test per suite. Opt-in
# runtime lanes: they skip unless EMU_ENABLE_RUNTIME_CONFORMANCE=1 and the
# suite's ROMs are staged, and run every CPU engine serially.
foreach(suite krom krom_text dillon systemtest krom_rdp)
  add_test(
    NAME emu.conformance.test_roms_${suite}
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_conformance_test_roms.sh" ${suite}
  )
  set_tests_properties(emu.conformance.test_roms_${suite} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 7200 RUN_SERIAL TRUE)
endforeach()

add_executable(emu_unit_hires_strong_hash_test emu_unit_hires_strong_hash_test.cpp)
target_include_directories(emu_unit_hires_strong_hash_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_hires_strong_hash_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hires_strong_hash COMMAND emu_unit_hires_strong_hash_test)

add_executable(emu_unit_compat_checksum_test emu_unit_compat_checksum_test.cpp)
target_include_directories(emu_unit_compat_checksum_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_compat_checksum_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.compat_checksum COMMAND emu_unit_compat_checksum_test)

# Isolate the production TLBWrite from the other cached-interpreter instructions.
# GNU/LLVM ELF section GC lets this test link only the code it exercises.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  add_executable(emu_unit_replay_state_test
    emu_unit_replay_state_test.c
    "${CMAKE_SOURCE_DIR}/libretro/ahead_saves.c"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/gb/gb_cart.c"
  )
  target_include_directories(emu_unit_replay_state_test PRIVATE
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/libretro"
    "${CMAKE_SOURCE_DIR}/libretro-common/include"
  )
  target_compile_definitions(emu_unit_replay_state_test PRIVATE __LIBRETRO__ M64P_PLUGIN_API M64P_CORE_PROTOTYPES)
  target_compile_features(emu_unit_replay_state_test PRIVATE c_std_99)
  target_compile_options(emu_unit_replay_state_test PRIVATE -ffunction-sections -fdata-sections)
  target_link_options(emu_unit_replay_state_test PRIVATE -Wl,--gc-sections)
  add_test(NAME emu.unit.replay_state COMMAND emu_unit_replay_state_test)

  add_executable(emu_unit_tlb_code_hash_test
    emu_unit_tlb_code_hash_test.c
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/tlb.c"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c"
  )
  target_include_directories(emu_unit_tlb_code_hash_test PRIVATE
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
    "${CMAKE_SOURCE_DIR}/libretro"
    "${CMAKE_SOURCE_DIR}/libretro-common/include"
  )
  target_compile_definitions(emu_unit_tlb_code_hash_test PRIVATE M64P_CORE_PROTOTYPES)
  target_compile_features(emu_unit_tlb_code_hash_test PRIVATE c_std_99)
  target_compile_options(emu_unit_tlb_code_hash_test PRIVATE -ffunction-sections -fdata-sections)
  target_link_options(emu_unit_tlb_code_hash_test PRIVATE -Wl,--gc-sections)
  add_test(NAME emu.unit.tlb_code_hash COMMAND emu_unit_tlb_code_hash_test)

  add_executable(emu_unit_ll_lladdr_test
    emu_unit_ll_lladdr_test.c
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/tlb.c"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/cp0.c"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c"
  )
  target_include_directories(emu_unit_ll_lladdr_test PRIVATE
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
    "${CMAKE_SOURCE_DIR}/libretro"
    "${CMAKE_SOURCE_DIR}/libretro-common/include"
  )
  target_compile_definitions(emu_unit_ll_lladdr_test PRIVATE M64P_CORE_PROTOTYPES)
  target_compile_features(emu_unit_ll_lladdr_test PRIVATE c_std_99)
  target_compile_options(emu_unit_ll_lladdr_test PRIVATE -ffunction-sections -fdata-sections)
  target_link_options(emu_unit_ll_lladdr_test PRIVATE -Wl,--gc-sections)
  add_test(NAME emu.unit.ll_lladdr COMMAND emu_unit_ll_lladdr_test)

  add_executable(emu_unit_ll_lladdr_pure_test
    emu_unit_ll_lladdr_pure_test.c
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/tlb.c"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/cp0.c"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c"
  )
  target_include_directories(emu_unit_ll_lladdr_pure_test PRIVATE
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
    "${CMAKE_SOURCE_DIR}/libretro"
    "${CMAKE_SOURCE_DIR}/libretro-common/include"
  )
  target_compile_definitions(emu_unit_ll_lladdr_pure_test PRIVATE M64P_CORE_PROTOTYPES)
  target_compile_features(emu_unit_ll_lladdr_pure_test PRIVATE c_std_99)
  target_compile_options(emu_unit_ll_lladdr_pure_test PRIVATE -ffunction-sections -fdata-sections)
  target_link_options(emu_unit_ll_lladdr_pure_test PRIVATE -Wl,--gc-sections)
  add_test(NAME emu.unit.ll_lladdr_pure COMMAND emu_unit_ll_lladdr_pure_test)
endif()

add_executable(emu_unit_xkphys_alias_test
  emu_unit_xkphys_alias_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/tlb.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/cp0.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c"
)
target_include_directories(emu_unit_xkphys_alias_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
)
target_compile_definitions(emu_unit_xkphys_alias_test PRIVATE M64P_CORE_PROTOTYPES)
target_compile_features(emu_unit_xkphys_alias_test PRIVATE c_std_99)
target_compile_options(emu_unit_xkphys_alias_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(emu_unit_xkphys_alias_test PRIVATE -Wl,--gc-sections)
add_test(NAME emu.unit.xkphys_alias COMMAND emu_unit_xkphys_alias_test)

add_executable(emu_unit_tlb_high_physical_test
  emu_unit_tlb_high_physical_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/tlb.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/cp0.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c"
)
target_include_directories(emu_unit_tlb_high_physical_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
)
target_compile_definitions(emu_unit_tlb_high_physical_test PRIVATE M64P_CORE_PROTOTYPES)
target_compile_features(emu_unit_tlb_high_physical_test PRIVATE c_std_99)
target_compile_options(emu_unit_tlb_high_physical_test PRIVATE -ffunction-sections -fdata-sections)
target_link_options(emu_unit_tlb_high_physical_test PRIVATE -Wl,--gc-sections)
add_test(NAME emu.unit.tlb_high_physical COMMAND emu_unit_tlb_high_physical_test)

add_executable(emu_unit_cp0_random_test emu_unit_cp0_random_test.c)
target_include_directories(emu_unit_cp0_random_test PRIVATE "${CMAKE_SOURCE_DIR}/mupen64plus-core/src")
target_compile_features(emu_unit_cp0_random_test PRIVATE c_std_99)
add_test(NAME emu.unit.cp0_random COMMAND emu_unit_cp0_random_test)

add_executable(emu_unit_ai_dma_bounds_test
  emu_unit_ai_dma_bounds_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ai/ai_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c")
target_include_directories(emu_unit_ai_dma_bounds_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_ai_dma_bounds_test PRIVATE c_std_99)
add_test(NAME emu.unit.ai_dma_bounds COMMAND emu_unit_ai_dma_bounds_test)

# The libretro audio backend with the bundled resampler; the machine is a
# zeroed device.
set(AUDIO_BACKEND_SOURCES
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/plugin/audio_libretro/audio_backend_libretro.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/plugin/audio_libretro/audio_record.c"
  "${CMAKE_SOURCE_DIR}/libretro-common/audio/resampler/audio_resampler.c"
  "${CMAKE_SOURCE_DIR}/libretro-common/audio/resampler/drivers/sinc_resampler.c"
  "${CMAKE_SOURCE_DIR}/libretro-common/audio/resampler/drivers/nearest_resampler.c"
  "${CMAKE_SOURCE_DIR}/libretro-common/audio/resampler/drivers/null_resampler.c"
  "${CMAKE_SOURCE_DIR}/libretro-common/audio/conversion/float_to_s16.c"
  "${CMAKE_SOURCE_DIR}/libretro-common/audio/conversion/s16_to_float.c"
  "${CMAKE_SOURCE_DIR}/libretro-common/features/features_cpu.c"
  "${CMAKE_SOURCE_DIR}/libretro-common/memmap/memalign.c"
  "${CMAKE_SOURCE_DIR}/libretro-common/compat/compat_strl.c")
# features_cpu.c reads /proc/cpuinfo through the file streams on ARM.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
  list(APPEND AUDIO_BACKEND_SOURCES
    "${CMAKE_SOURCE_DIR}/libretro-common/streams/file_stream.c"
    "${CMAKE_SOURCE_DIR}/libretro-common/vfs/vfs_implementation.c"
    "${CMAKE_SOURCE_DIR}/libretro-common/file/file_path.c"
    "${CMAKE_SOURCE_DIR}/libretro-common/string/stdstring.c"
    "${CMAKE_SOURCE_DIR}/libretro-common/encodings/encoding_utf.c"
    "${CMAKE_SOURCE_DIR}/libretro-common/compat/compat_strcasestr.c")
endif()
add_executable(emu_unit_audio_idle_test emu_unit_audio_idle_test.c ${AUDIO_BACKEND_SOURCES})
target_include_directories(emu_unit_audio_idle_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
set_target_properties(emu_unit_audio_idle_test PROPERTIES C_STANDARD 99 C_EXTENSIONS ON)
target_link_libraries(emu_unit_audio_idle_test PRIVATE m)
add_test(NAME emu.unit.audio_idle COMMAND emu_unit_audio_idle_test)

add_executable(emu_unit_audio_idle_rate_test emu_unit_audio_idle_rate_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ai/ai_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c"
  ${AUDIO_BACKEND_SOURCES})
target_include_directories(emu_unit_audio_idle_rate_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
set_target_properties(emu_unit_audio_idle_rate_test PROPERTIES C_STANDARD 99 C_EXTENSIONS ON)
target_link_libraries(emu_unit_audio_idle_rate_test PRIVATE m)
add_test(NAME emu.unit.audio_idle_rate COMMAND emu_unit_audio_idle_rate_test)

add_executable(emu_unit_audio_resample_test emu_unit_audio_resample_test.c ${AUDIO_BACKEND_SOURCES})
target_include_directories(emu_unit_audio_resample_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
set_target_properties(emu_unit_audio_resample_test PROPERTIES C_STANDARD 99 C_EXTENSIONS ON)
target_link_libraries(emu_unit_audio_resample_test PRIVATE m)
add_test(NAME emu.unit.audio_resample COMMAND emu_unit_audio_resample_test)

add_executable(emu_unit_device_time_switch_test
  emu_unit_device_time_switch_test.c)
target_include_directories(emu_unit_device_time_switch_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src")
target_compile_features(emu_unit_device_time_switch_test PRIVATE c_std_99)
add_test(NAME emu.unit.device_time_switch COMMAND emu_unit_device_time_switch_test)

add_executable(emu_unit_accurate_timing_option_test
  emu_unit_accurate_timing_option_test.c)
target_include_directories(emu_unit_accurate_timing_option_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src")
target_compile_features(emu_unit_accurate_timing_option_test PRIVATE c_std_99)
add_test(NAME emu.unit.accurate_timing_option COMMAND emu_unit_accurate_timing_option_test)

add_test(
  NAME emu.support.accurate_timing_option_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_accurate_timing_option_contract.py"
)

add_executable(emu_unit_ai_device_time_test
  emu_unit_ai_device_time_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ai/ai_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c")
target_include_directories(emu_unit_ai_device_time_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_ai_device_time_test PRIVATE c_std_99)
add_test(NAME emu.unit.ai_device_time COMMAND emu_unit_ai_device_time_test)

add_executable(emu_unit_pi_dma_bounds_test
  emu_unit_pi_dma_bounds_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/sram.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_detection_hack.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/pi_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/is_viewer.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/flashram.c")
target_include_directories(emu_unit_pi_dma_bounds_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_pi_dma_bounds_test PRIVATE c_std_99)
add_test(NAME emu.unit.pi_dma_bounds COMMAND emu_unit_pi_dma_bounds_test)

add_executable(emu_unit_flashram_test
  emu_unit_flashram_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/flashram.c")
target_include_directories(emu_unit_flashram_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_flashram_test PRIVATE c_std_99)
add_test(NAME emu.unit.flashram COMMAND emu_unit_flashram_test)

add_executable(emu_unit_af_rtc_test
  emu_unit_af_rtc_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/af_rtc.c")
target_include_directories(emu_unit_af_rtc_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_af_rtc_test PRIVATE c_std_99)
add_test(NAME emu.unit.af_rtc COMMAND emu_unit_af_rtc_test)

add_executable(emu_unit_expansion_pak_option_test
  emu_unit_expansion_pak_option_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api/config.c")
target_include_directories(emu_unit_expansion_pak_option_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include")
target_compile_definitions(emu_unit_expansion_pak_option_test PRIVATE _GNU_SOURCE)
target_compile_features(emu_unit_expansion_pak_option_test PRIVATE c_std_99)
add_test(NAME emu.unit.expansion_pak_option COMMAND emu_unit_expansion_pak_option_test)

add_executable(emu_unit_core_options_log_test emu_unit_core_options_log_test.c)
target_include_directories(emu_unit_core_options_log_test PRIVATE
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/libretro-common/include")
target_compile_features(emu_unit_core_options_log_test PRIVATE c_std_99)
add_test(NAME emu.unit.core_options_log COMMAND emu_unit_core_options_log_test)

add_executable(emu_unit_frontend_log_test emu_unit_frontend_log_test.c)
target_include_directories(emu_unit_frontend_log_test PRIVATE
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/libretro-common/include")
target_compile_features(emu_unit_frontend_log_test PRIVATE c_std_99)
add_test(NAME emu.unit.frontend_log COMMAND emu_unit_frontend_log_test)

add_executable(emu_unit_second_instance_test
  emu_unit_second_instance_test.c
  "${CMAKE_SOURCE_DIR}/libretro/second_instance.c")
target_include_directories(emu_unit_second_instance_test PRIVATE
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/libretro-common/include")
target_compile_features(emu_unit_second_instance_test PRIVATE c_std_99)
target_link_libraries(emu_unit_second_instance_test PRIVATE ${CMAKE_DL_LIBS})
add_test(NAME emu.unit.second_instance COMMAND emu_unit_second_instance_test)

# The option table with every feature it can name, and with none.
foreach(variant full minimal)
  add_executable(emu_unit_core_options_${variant}_test emu_unit_core_options_test.c)
  target_include_directories(emu_unit_core_options_${variant}_test PRIVATE
    "${CMAKE_SOURCE_DIR}/libretro"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
    "${CMAKE_SOURCE_DIR}/libretro-common/include")
  target_compile_features(emu_unit_core_options_${variant}_test PRIVATE c_std_99)
  add_test(NAME emu.unit.core_options_${variant} COMMAND emu_unit_core_options_${variant}_test)
endforeach()
target_compile_definitions(emu_unit_core_options_full_test PRIVATE
  BJIT_NATIVE_BACKEND NEW_DYNAREC=4 HAVE_PARALLEL HAVE_PARALLEL_RSP)

# The default CPU engine under each flag set the core's Makefile gives a
# platform (Makefile.common; emu_cpu_core_default_contract.py checks which
# platforms get which).
function(emu_cpu_core_default_test name expected)
  add_executable(emu_unit_cpu_core_default_${name}_test
    emu_unit_cpu_core_default_test.c
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api/config.c")
  target_include_directories(emu_unit_cpu_core_default_${name}_test PRIVATE
    "${CMAKE_SOURCE_DIR}/libretro"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
    "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
    "${CMAKE_SOURCE_DIR}/libretro-common/include")
  target_compile_definitions(emu_unit_cpu_core_default_${name}_test PRIVATE
    _GNU_SOURCE EXPECT_DEFAULT="${expected}" ${ARGN})
  target_compile_features(emu_unit_cpu_core_default_${name}_test PRIVATE c_std_99)
  add_test(NAME emu.unit.cpu_core_default.${name} COMMAND emu_unit_cpu_core_default_${name}_test)
endfunction()
emu_cpu_core_default_test(native block_jit BJIT_NATIVE_BACKEND)
emu_cpu_core_default_test(native_dynarec block_jit BJIT_NATIVE_BACKEND NEW_DYNAREC=4)
emu_cpu_core_default_test(dynarec dynamic_recompiler NEW_DYNAREC=4)
emu_cpu_core_default_test(none cached_interpreter)
add_test(
  NAME emu.support.cpu_core_default_contract
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_cpu_core_default_contract.py")

add_executable(emu_unit_savestate_rsp_lock_test
  emu_unit_savestate_rsp_lock_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/savestates.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_bus.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/util.c")
target_include_directories(emu_unit_savestate_rsp_lock_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_savestate_rsp_lock_test PRIVATE c_std_99)
add_test(NAME emu.unit.savestate_rsp_lock COMMAND emu_unit_savestate_rsp_lock_test)

add_executable(emu_unit_savestate_vi_state_test
  emu_unit_savestate_vi_state_test.c
  "${EMU_BEHAVIOR_SUPPORT_DIR}/vi_frame_state_model.cpp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/savestates.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_bus.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/util.c")
target_include_directories(emu_unit_savestate_vi_state_test PRIVATE
  "${EMU_BEHAVIOR_SUPPORT_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp")
target_compile_features(emu_unit_savestate_vi_state_test PRIVATE c_std_99 cxx_std_17)
add_test(NAME emu.unit.savestate_vi_state COMMAND emu_unit_savestate_vi_state_test)

add_executable(emu_unit_dd_disk_test
  emu_unit_dd_disk_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/dd/dd_disk.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/dd/dd_rom.c")
target_include_directories(emu_unit_dd_disk_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_dd_disk_test PRIVATE c_std_99)
add_test(NAME emu.unit.dd_disk COMMAND emu_unit_dd_disk_test)

add_executable(emu_unit_poweron_renderer_test
  emu_unit_poweron_renderer_test.c
  "${EMU_BEHAVIOR_SUPPORT_DIR}/vi_frame_state_model.cpp"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/device.c")
target_include_directories(emu_unit_poweron_renderer_test PRIVATE
  "${EMU_BEHAVIOR_SUPPORT_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro"
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp")
target_compile_features(emu_unit_poweron_renderer_test PRIVATE c_std_99 cxx_std_17)
add_test(NAME emu.unit.poweron_renderer COMMAND emu_unit_poweron_renderer_test)

add_executable(emu_unit_savestate_renderer_chunks_test
  emu_unit_savestate_renderer_chunks_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/savestates.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_bus.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/util.c")
target_include_directories(emu_unit_savestate_renderer_chunks_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_savestate_renderer_chunks_test PRIVATE c_std_99)
add_test(NAME emu.unit.savestate_renderer_chunks COMMAND emu_unit_savestate_renderer_chunks_test)

add_executable(emu_unit_savestate_queue_size_test
  emu_unit_savestate_queue_size_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/savestates.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_bus.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/util.c")
target_include_directories(emu_unit_savestate_queue_size_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_savestate_queue_size_test PRIVATE c_std_99)
add_test(NAME emu.unit.savestate_queue_size COMMAND emu_unit_savestate_queue_size_test)

add_executable(emu_unit_savestate_device_state_test
  emu_unit_savestate_device_state_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/savestates.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_bus.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/util.c")
target_include_directories(emu_unit_savestate_device_state_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_savestate_device_state_test PRIVATE c_std_99)
add_test(NAME emu.unit.savestate_device_state COMMAND emu_unit_savestate_device_state_test)

add_executable(emu_unit_savestate_early_size_test
  emu_unit_savestate_early_size_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/savestates.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_bus.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/util.c")
target_include_directories(emu_unit_savestate_early_size_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_savestate_early_size_test PRIVATE c_std_99)
add_test(NAME emu.unit.savestate_early_size COMMAND emu_unit_savestate_early_size_test)

add_executable(emu_unit_savestate_timing_test emu_unit_savestate_timing_test.cpp)
target_include_directories(emu_unit_savestate_timing_test PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_features(emu_unit_savestate_timing_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.savestate_timing COMMAND emu_unit_savestate_timing_test)

add_executable(emu_unit_hidden_rdram_pack_test emu_unit_hidden_rdram_pack_test.cpp)
target_include_directories(emu_unit_hidden_rdram_pack_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp")
target_compile_features(emu_unit_hidden_rdram_pack_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.hidden_rdram_pack COMMAND emu_unit_hidden_rdram_pack_test)

add_executable(emu_unit_dp_ingest_savestate_test emu_unit_dp_ingest_savestate_test.cpp)
target_include_directories(emu_unit_dp_ingest_savestate_test PRIVATE
  "${CMAKE_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api")
target_compile_features(emu_unit_dp_ingest_savestate_test PRIVATE cxx_std_17)
add_test(NAME emu.unit.dp_ingest_savestate COMMAND emu_unit_dp_ingest_savestate_test)

add_executable(emu_unit_rsp_completion_irq_test
  emu_unit_rsp_completion_irq_test.c
  support/cpu_time_model_off.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_core.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rsp/rsp_state.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rdp/rdp_core.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rdp/rdp_time.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/interrupt.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/scheduler.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/mi_controller.c")
target_include_directories(emu_unit_rsp_completion_irq_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_definitions(emu_unit_rsp_completion_irq_test PRIVATE M64P_CORE_PROTOTYPES)
target_compile_features(emu_unit_rsp_completion_irq_test PRIVATE c_std_99)
add_test(NAME emu.unit.rsp_completion_irq COMMAND emu_unit_rsp_completion_irq_test)

add_executable(emu_unit_rdram_bus_test
  emu_unit_rdram_bus_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_bus.c")
target_include_directories(emu_unit_rdram_bus_test PRIVATE "${CMAKE_SOURCE_DIR}/mupen64plus-core/src")
target_compile_features(emu_unit_rdram_bus_test PRIVATE c_std_99)
add_test(NAME emu.unit.rdram_bus COMMAND emu_unit_rdram_bus_test)

add_executable(emu_unit_rdp_time_test
  emu_unit_rdp_time_test.c
  support/cpu_time_model_off.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_bus.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_bus_machine.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rdp/rdp_core.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/rdp/rdp_time.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/interrupt.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/main/scheduler.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/mi_controller.c")
target_include_directories(emu_unit_rdp_time_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_definitions(emu_unit_rdp_time_test PRIVATE M64P_CORE_PROTOTYPES)
target_compile_features(emu_unit_rdp_time_test PRIVATE c_std_99)
add_test(NAME emu.unit.rdp_time COMMAND emu_unit_rdp_time_test)

add_executable(emu_unit_recomp_block_end_test
  emu_unit_recomp_block_end_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/r4300/recomp.c")
target_include_directories(emu_unit_recomp_block_end_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_definitions(emu_unit_recomp_block_end_test PRIVATE M64P_CORE_PROTOTYPES)
target_compile_features(emu_unit_recomp_block_end_test PRIVATE c_std_99)
add_test(NAME emu.unit.recomp_block_end COMMAND emu_unit_recomp_block_end_test)

add_executable(emu_unit_pi_cart_io_test
  emu_unit_pi_cart_io_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/pi_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/cart_rom.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/is_viewer.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/flashram.c")
target_include_directories(emu_unit_pi_cart_io_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_pi_cart_io_test PRIVATE c_std_99)
add_test(NAME emu.unit.pi_cart_io COMMAND emu_unit_pi_cart_io_test)

add_executable(emu_unit_si_transfer_time_test
  emu_unit_si_transfer_time_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/si_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/si/pif.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c")
target_include_directories(emu_unit_si_transfer_time_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_definitions(emu_unit_si_transfer_time_test PRIVATE M64P_CORE_PROTOTYPES M64P_PLUGIN_API __LIBRETRO__)
target_compile_features(emu_unit_si_transfer_time_test PRIVATE c_std_99)
add_test(NAME emu.unit.si_transfer_time COMMAND emu_unit_si_transfer_time_test)

add_executable(emu_unit_pi_dma_time_test
  emu_unit_pi_dma_time_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/pi_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/cart_rom.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/is_viewer.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/flashram.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c")
target_include_directories(emu_unit_pi_dma_time_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_pi_dma_time_test PRIVATE c_std_99)
add_test(NAME emu.unit.pi_dma_time COMMAND emu_unit_pi_dma_time_test)

add_executable(emu_unit_pi_status_interrupt_test
  emu_unit_pi_status_interrupt_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/pi_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/cart_rom.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/is_viewer.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/flashram.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c")
target_include_directories(emu_unit_pi_status_interrupt_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_pi_status_interrupt_test PRIVATE c_std_99)
add_test(NAME emu.unit.pi_status_interrupt COMMAND emu_unit_pi_status_interrupt_test)

add_executable(emu_unit_pi_dma_blocks_test
  emu_unit_pi_dma_blocks_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/pi_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/cart_rom.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/is_viewer.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/flashram.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c")
target_include_directories(emu_unit_pi_dma_blocks_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_pi_dma_blocks_test PRIVATE c_std_99)
add_test(NAME emu.unit.pi_dma_blocks COMMAND emu_unit_pi_dma_blocks_test)

add_executable(emu_unit_pi_len_readback_test
  emu_unit_pi_len_readback_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/pi_controller.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/cart_rom.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/is_viewer.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/flashram.c"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/ri/rdram_guard.c")
target_include_directories(emu_unit_pi_len_readback_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_pi_len_readback_test PRIVATE c_std_99)
add_test(NAME emu.unit.pi_len_readback COMMAND emu_unit_pi_len_readback_test)

add_executable(emu_unit_is_viewer_test
  emu_unit_is_viewer_test.c
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/pi/is_viewer.c")
target_include_directories(emu_unit_is_viewer_test PRIVATE
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src"
  "${CMAKE_SOURCE_DIR}/mupen64plus-core/src/api"
  "${CMAKE_SOURCE_DIR}/libretro-common/include"
  "${CMAKE_SOURCE_DIR}/libretro")
target_compile_features(emu_unit_is_viewer_test PRIVATE c_std_99)
target_compile_definitions(emu_unit_is_viewer_test PRIVATE _POSIX_C_SOURCE=200112L)
add_test(NAME emu.unit.is_viewer COMMAND emu_unit_is_viewer_test)

# CPU engine harness (support/cpu_harness.h): the core's r4300, memory and
# device sources run short MIPS programs on the pure interpreter, the cached
# interpreter and the block JIT, with frontend and plugins stubbed. The block
# JIT's backend is the host's (x86-64 or AArch64). The AArch64 harness is for a
# cross build run under an emulator such as qemu-user, and the Windows one
# (MinGW-w64, x86-64) for the block JIT's Win64 calling convention, run
# under wine or on Windows.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
  set(CPU_HARNESS_HOST x64)
  set(CPU_HARNESS_BJIT_BACKEND bjit_x64.cpp)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
  set(CPU_HARNESS_HOST a64)
  set(CPU_HARNESS_BJIT_BACKEND bjit_a64.cpp)
else()
  set(CPU_HARNESS_HOST "")
endif()
if(((CMAKE_SYSTEM_NAME MATCHES "^(Linux|Android)$" AND CPU_HARNESS_HOST)
    OR (CMAKE_SYSTEM_NAME STREQUAL "Windows" AND CPU_HARNESS_HOST STREQUAL "x64"))
   AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  set(CPU_HARNESS_CORE "${CMAKE_SOURCE_DIR}/mupen64plus-core/src")
  set(CPU_HARNESS_SOURCES
    ${CPU_HARNESS_CORE}/api/callbacks.c ${CPU_HARNESS_CORE}/api/common.c
    ${CPU_HARNESS_CORE}/api/config.c ${CPU_HARNESS_CORE}/api/frontend.c
    ${CPU_HARNESS_CORE}/main/cheat.c ${CPU_HARNESS_CORE}/main/eventloop.c
    ${CPU_HARNESS_CORE}/main/main.c ${CPU_HARNESS_CORE}/main/device.c
    ${CPU_HARNESS_CORE}/main/profile.c ${CPU_HARNESS_CORE}/main/md5.c
    ${CPU_HARNESS_CORE}/main/rom.c ${CPU_HARNESS_CORE}/main/savestates.c
    ${CPU_HARNESS_CORE}/main/scheduler.c ${CPU_HARNESS_CORE}/main/title_code.c
    ${CPU_HARNESS_CORE}/main/util.c ${CPU_HARNESS_CORE}/memory/m64p_memory.c
    ${CPU_HARNESS_CORE}/gb/gb_cart.c ${CPU_HARNESS_CORE}/si/n64_cic_nus_6105.c
    ${CPU_HARNESS_CORE}/si/pif.c ${CPU_HARNESS_CORE}/si/af_rtc.c
    ${CPU_HARNESS_CORE}/si/cic.c ${CPU_HARNESS_CORE}/si/eeprom.c
    ${CPU_HARNESS_CORE}/si/game_controller.c ${CPU_HARNESS_CORE}/si/mempak.c
    ${CPU_HARNESS_CORE}/si/rumblepak.c ${CPU_HARNESS_CORE}/si/transferpak.c
    ${CPU_HARNESS_CORE}/si/si_controller.c
    ${CPU_HARNESS_CORE}/plugin/plugin.c
    ${CPU_HARNESS_CORE}/plugin/get_time_using_C_localtime.c
    ${CPU_HARNESS_CORE}/plugin/rumble_via_input_plugin.c
    ${CPU_HARNESS_CORE}/pifbootrom/pifbootrom.c
    ${CPU_HARNESS_CORE}/r4300/r4300.c ${CPU_HARNESS_CORE}/r4300/cached_interp.c
    ${CPU_HARNESS_CORE}/r4300/cp0.c ${CPU_HARNESS_CORE}/r4300/cp1.c
    ${CPU_HARNESS_CORE}/r4300/cpu_time_model.c
    ${CPU_HARNESS_CORE}/r4300/fpu_ops.c
    ${CPU_HARNESS_CORE}/r4300/exception.c ${CPU_HARNESS_CORE}/r4300/instr_counters.c
    ${CPU_HARNESS_CORE}/r4300/idle_yield.c
    ${CPU_HARNESS_CORE}/r4300/interrupt.c ${CPU_HARNESS_CORE}/r4300/mi_controller.c
    ${CPU_HARNESS_CORE}/r4300/pure_interp.c ${CPU_HARNESS_CORE}/r4300/r4300_core.c
    ${CPU_HARNESS_CORE}/r4300/recomp.c ${CPU_HARNESS_CORE}/r4300/reset.c
    ${CPU_HARNESS_CORE}/r4300/tlb.c
    ${CPU_HARNESS_CORE}/r4300/bjit/bjit.c ${CPU_HARNESS_CORE}/r4300/bjit/${CPU_HARNESS_BJIT_BACKEND}
    ${CPU_HARNESS_CORE}/dd/dd_controller.c ${CPU_HARNESS_CORE}/dd/dd_rom.c
    ${CPU_HARNESS_CORE}/dd/dd_disk.c
    ${CPU_HARNESS_CORE}/ri/ri_controller.c ${CPU_HARNESS_CORE}/ri/rdram.c
    ${CPU_HARNESS_CORE}/ri/rdram_detection_hack.c ${CPU_HARNESS_CORE}/ri/rdram_guard.c
    ${CPU_HARNESS_CORE}/ri/rdram_bus.c ${CPU_HARNESS_CORE}/ri/rdram_bus_machine.c
    ${CPU_HARNESS_CORE}/vi/vi_controller.c
    ${CPU_HARNESS_CORE}/rdp/rdp_core.c ${CPU_HARNESS_CORE}/rdp/rdp_time.c ${CPU_HARNESS_CORE}/rdp/fb.c
    ${CPU_HARNESS_CORE}/rsp/rsp_core.c ${CPU_HARNESS_CORE}/rsp/rsp_state.c
    ${CPU_HARNESS_CORE}/ai/ai_controller.c
    ${CPU_HARNESS_CORE}/pi/pi_controller.c ${CPU_HARNESS_CORE}/pi/sram.c
    ${CPU_HARNESS_CORE}/pi/flashram.c ${CPU_HARNESS_CORE}/pi/is_viewer.c
    ${CPU_HARNESS_CORE}/pi/cart_rom.c
    support/cpu_harness.c
    support/cpu_harness_rsp_stubs_cxd4.c
    support/cpu_harness_rsp_stubs_parallel.c
  )
  add_library(emu_cpu_harness STATIC ${CPU_HARNESS_SOURCES})
  target_include_directories(emu_cpu_harness PUBLIC
    "${CPU_HARNESS_CORE}" "${CPU_HARNESS_CORE}/api"
    "${CMAKE_SOURCE_DIR}/libretro" "${CMAKE_SOURCE_DIR}/libretro-common/include"
    "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_definitions(emu_cpu_harness PUBLIC
    M64P_CORE_PROTOTYPES M64P_PLUGIN_API __LIBRETRO__ INLINE=inline
    HAVE_PARALLEL HAVE_PARALLEL_RSP PARALLEL_INTEGRATION BJIT_NATIVE_BACKEND)
  target_compile_options(emu_cpu_harness PUBLIC -fcommon -w)
  if(CPU_HARNESS_HOST STREQUAL "x64")
    target_compile_definitions(emu_cpu_harness PUBLIC ARCH_MIN_SSE2)
    target_compile_options(emu_cpu_harness PUBLIC -msse2)
  endif()
  # Every entry into block JIT code goes through the harness's check of the
  # callee-saved registers (cpu_harness.c, checked_call).
  if(CPU_HARNESS_HOST STREQUAL "x64")
    target_link_options(emu_cpu_harness INTERFACE -Wl,--wrap=bjit_backend_enter)
  endif()
  include("${CMAKE_SOURCE_DIR}/third_party/asmjit/asmjit.cmake")
  if(WIN32)
    target_link_libraries(emu_cpu_harness PUBLIC emu_asmjit)
  elseif(ANDROID)
    # Its C library contains the thread functions.
    target_link_libraries(emu_cpu_harness PUBLIC emu_asmjit m dl)
  else()
    target_link_libraries(emu_cpu_harness PUBLIC emu_asmjit m pthread dl)
  endif()

  # Tests that fork, which Windows cannot.
  set(CPU_TESTS_POSIX_ONLY
    compile_history opaque_resume frame_end_savestate present_time reset_state start_state
    reset_frame_end reset_cheats pi_load_savestate ai_savestate ai_rate_savestate)
  # Under an emulator (the AArch64 harness under qemu-user, the Windows one
  # under wine) everything may run several times slower, and code generation
  # slower still: longer limits.
  if(CMAKE_CROSSCOMPILING_EMULATOR)
    set(CPU_TEST_TIMEOUT 600)
    set(CPU_FUZZ_TIMEOUT 1800)
    set(CPU_TEST_ENV "CPU_HARNESS_ALARM=30")
  else()
    set(CPU_TEST_TIMEOUT 60)
    set(CPU_FUZZ_TIMEOUT 300)
    # Wall-clock seconds before a run counts as a hang. A fuzz case that keeps
    # rewriting its own code takes 2.4 s on an idle desktop, more on a busy host.
    set(CPU_TEST_ENV "CPU_HARNESS_ALARM=30")
  endif()
  foreach(cpu_test rdram_guard fpu_slow_path rsp_idle_batch rsp_task_end code_store_interrupt opaque_resume branch_matrix interior_entry word_access sp_memory link_in_delay_slot self_modifying_code delay_slot_fetch_fault mult overflow_trap lwr_upper_word software_interrupt random_wired half_count exception_count compile_history savestate_resume mtc0_interrupt_boundary dma_code_invalidation tlb_code_store start_state frame_end_savestate present_time count_write reset_state reset_frame_end interrupt_cause_ce load_into_r0 cop0_width tlb_entry address_error fpu_fcsr fpu_compare_nan fpu_fr_mode cop0_unusable move_into_r0 mtc0_source tlb_asid fpu_arith fpu_inline cop1_fast_paths savestate_cop0 tlb_address_width merge_store dpc_clock pi_write_savestate master_clock_state mi_repeat unreported_code_write jump_target_fetch_interrupt interpreted_branch_slot_fault page_end_branch eret_target_fetch_interrupt tlb_alias_stale_code empty_memory_fetch savestate_tlb_table fault_in_handler eret_loop dma_storm late_frame_end cached_page_bounds savestate_frame_end branch_in_slot store_conditional wide_address watch div_wide device_store_width pi_cart_write repeated_load
    reset_code reset_cheats frontend_rdram_code title_code device_time_savestate pi_load_savestate ai_savestate ai_rate_savestate idle_yield)
    if(WIN32 AND cpu_test IN_LIST CPU_TESTS_POSIX_ONLY)
      continue()
    endif()
    add_executable(emu_unit_cpu_${cpu_test}_test emu_unit_cpu_${cpu_test}_test.c)
    target_link_libraries(emu_unit_cpu_${cpu_test}_test PRIVATE emu_cpu_harness)
    add_test(NAME emu.unit.cpu_${cpu_test} COMMAND emu_unit_cpu_${cpu_test}_test)
    set_tests_properties(emu.unit.cpu_${cpu_test} PROPERTIES TIMEOUT ${CPU_TEST_TIMEOUT}
      ENVIRONMENT "${CPU_TEST_ENV}")
    # The block JIT must do everything the pure interpreter does, so each of
    # these tests runs a second time with the interpreter's runs given to it.
    add_test(NAME emu.unit.cpu_${cpu_test}.block_jit COMMAND emu_unit_cpu_${cpu_test}_test)
    set_tests_properties(emu.unit.cpu_${cpu_test}.block_jit PROPERTIES TIMEOUT ${CPU_TEST_TIMEOUT}
      ENVIRONMENT "CPU_HARNESS_PURE_AS_BLOCK_JIT=1;${CPU_TEST_ENV}")
    # The same program with every RDRAM access on the RDRAM guard's slow
    # paths (rdram_guard_route_all): the guard turns rarely used slow paths
    # into hot ones, so they must agree with the inline paths. The guard's
    # own test manages the routing itself.
    if(NOT cpu_test STREQUAL "rdram_guard")
      add_test(NAME emu.unit.cpu_${cpu_test}.all_guarded COMMAND emu_unit_cpu_${cpu_test}_test)
      set_tests_properties(emu.unit.cpu_${cpu_test}.all_guarded PROPERTIES
        TIMEOUT ${CPU_TEST_TIMEOUT} ENVIRONMENT "EMU_CPU_HARNESS_GUARD_ALL=1;${CPU_TEST_ENV}")
    endif()
  endforeach()
  # The block JIT's way past the guard in a page without marks: every inline
  # access goes through its page check (EMU_CPU_HARNESS_GUARD_ALL=2). The
  # tests of memory accesses and of stores that change code.
  foreach(cpu_test word_access merge_store lwr_upper_word load_into_r0 address_error cop1_fast_paths mi_repeat tlb_entry tlb_code_store tlb_alias_stale_code self_modifying_code code_store_interrupt)
    add_test(NAME emu.unit.cpu_${cpu_test}.guarded_clean COMMAND emu_unit_cpu_${cpu_test}_test)
    set_tests_properties(emu.unit.cpu_${cpu_test}.guarded_clean PROPERTIES TIMEOUT ${CPU_TEST_TIMEOUT}
      ENVIRONMENT "EMU_CPU_HARNESS_GUARD_ALL=2;CPU_HARNESS_PURE_AS_BLOCK_JIT=1;${CPU_TEST_ENV}")
  endforeach()

  # SP DMA that RSP microcode starts, run by the real RSPs: they are linked
  # here, so the linker leaves out the harness's stubs of them
  # (support/cpu_harness_rsp_stubs_*.c). paraLLEl-RSP where it is built
  # above (x86-64).
  add_executable(emu_unit_cpu_rsp_dma_code_test emu_unit_cpu_rsp_dma_code_test.c
    "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4/rsp.c")
  if(CPU_HARNESS_HOST STREQUAL "x64" AND DEFINED parallel_rsp_sources)
    target_sources(emu_unit_cpu_rsp_dma_code_test PRIVATE ${parallel_rsp_sources})
    target_include_directories(emu_unit_cpu_rsp_dma_code_test PRIVATE
      "${parallel_rsp_dir}" "${parallel_rsp_dir}/arch/simd/rsp")
    target_compile_definitions(emu_unit_cpu_rsp_dma_code_test PRIVATE
      CPU_HARNESS_PARALLEL_RSP ARCH_MIN_SSE2)
  endif()
  target_link_libraries(emu_unit_cpu_rsp_dma_code_test PRIVATE emu_cpu_harness)
  add_test(NAME emu.unit.cpu_rsp_dma_code COMMAND emu_unit_cpu_rsp_dma_code_test)
  set_tests_properties(emu.unit.cpu_rsp_dma_code PROPERTIES TIMEOUT ${CPU_TEST_TIMEOUT}
    ENVIRONMENT "${CPU_TEST_ENV}")

  # States saved while the RDP is frozen, with the real RSPs.
  add_executable(emu_unit_cpu_frozen_rdp_savestate_test emu_unit_cpu_frozen_rdp_savestate_test.c
    "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4/rsp.c")
  if(CPU_HARNESS_HOST STREQUAL "x64" AND DEFINED parallel_rsp_sources)
    target_sources(emu_unit_cpu_frozen_rdp_savestate_test PRIVATE ${parallel_rsp_sources})
    target_include_directories(emu_unit_cpu_frozen_rdp_savestate_test PRIVATE
      "${parallel_rsp_dir}" "${parallel_rsp_dir}/arch/simd/rsp")
    target_compile_definitions(emu_unit_cpu_frozen_rdp_savestate_test PRIVATE
      CPU_HARNESS_PARALLEL_RSP ARCH_MIN_SSE2)
  endif()
  target_link_libraries(emu_unit_cpu_frozen_rdp_savestate_test PRIVATE emu_cpu_harness)
  add_test(NAME emu.unit.cpu_frozen_rdp_savestate COMMAND emu_unit_cpu_frozen_rdp_savestate_test)
  set_tests_properties(emu.unit.cpu_frozen_rdp_savestate PROPERTIES TIMEOUT ${CPU_TEST_TIMEOUT}
    ENVIRONMENT "${CPU_TEST_ENV}")
  add_test(NAME emu.unit.cpu_frozen_rdp_savestate.block_jit COMMAND emu_unit_cpu_frozen_rdp_savestate_test)
  set_tests_properties(emu.unit.cpu_frozen_rdp_savestate.block_jit PROPERTIES TIMEOUT ${CPU_TEST_TIMEOUT}
    ENVIRONMENT "CPU_HARNESS_PURE_AS_BLOCK_JIT=1;${CPU_TEST_ENV}")

  add_executable(emu_bench_rsp_dma_invalidate emu_bench_rsp_dma_invalidate.c
    "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4/rsp.c")
  if(CPU_HARNESS_HOST STREQUAL "x64" AND DEFINED parallel_rsp_sources)
    target_sources(emu_bench_rsp_dma_invalidate PRIVATE ${parallel_rsp_sources})
    target_include_directories(emu_bench_rsp_dma_invalidate PRIVATE
      "${parallel_rsp_dir}" "${parallel_rsp_dir}/arch/simd/rsp")
    target_compile_definitions(emu_bench_rsp_dma_invalidate PRIVATE
      CPU_HARNESS_PARALLEL_RSP ARCH_MIN_SSE2)
  endif()
  target_link_libraries(emu_bench_rsp_dma_invalidate PRIVATE emu_cpu_harness)

  # Writers outside the CPU must report what they change; the block JIT's
  # source check (on by default) would find what they do not. These run the
  # block JIT with the check off, so only the reports keep it right.
  foreach(cpu_test rsp_dma_code reset_code frontend_rdram_code)
    add_test(NAME emu.unit.cpu_${cpu_test}.bjit_noverify COMMAND emu_unit_cpu_${cpu_test}_test)
    set_tests_properties(emu.unit.cpu_${cpu_test}.bjit_noverify PROPERTIES
      TIMEOUT ${CPU_TEST_TIMEOUT} ENVIRONMENT "PARALLEL_N64_BJIT_VERIFY=0;${CPU_TEST_ENV}")
  endforeach()

  add_executable(emu_unit_cheat_bounds_test emu_unit_cheat_bounds_test.c)
  target_link_libraries(emu_unit_cheat_bounds_test PRIVATE emu_cpu_harness)
  add_test(NAME emu.unit.cheat_bounds COMMAND emu_unit_cheat_bounds_test)
  set_tests_properties(emu.unit.cheat_bounds PROPERTIES TIMEOUT 60)

  add_executable(emu_unit_cheat_conditions_test emu_unit_cheat_conditions_test.c)
  target_link_libraries(emu_unit_cheat_conditions_test PRIVATE emu_cpu_harness)
  add_test(NAME emu.unit.cheat_conditions COMMAND emu_unit_cheat_conditions_test)
  set_tests_properties(emu.unit.cheat_conditions PROPERTIES TIMEOUT 60)

  # Not a test: runs a test ROM on the harness, for tools/conformance/headless_roms.py.
  add_executable(emu_run_test_rom emu_run_test_rom.c emu_run_test_rom_rdp.cpp
    "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4/rsp.c")
  target_include_directories(emu_run_test_rom PRIVATE "${CMAKE_SOURCE_DIR}/mupen64plus-video-paraLLEl")
  if(CPU_HARNESS_HOST STREQUAL "x64" AND DEFINED parallel_rsp_sources)
    target_sources(emu_run_test_rom PRIVATE ${parallel_rsp_sources})
    target_include_directories(emu_run_test_rom PRIVATE
      "${parallel_rsp_dir}" "${parallel_rsp_dir}/arch/simd/rsp")
    target_compile_definitions(emu_run_test_rom PRIVATE CPU_HARNESS_PARALLEL_RSP ARCH_MIN_SSE2)
  endif()
  target_link_libraries(emu_run_test_rom PRIVATE emu_cpu_harness)

  # Cartridge ROM reads in a partly filled last 64 KiB region.
  add_executable(emu_unit_cpu_cart_rom_tail_test emu_unit_cpu_cart_rom_tail_test.c)
  target_link_libraries(emu_unit_cpu_cart_rom_tail_test PRIVATE emu_cpu_harness)
  add_test(NAME emu.unit.cpu_cart_rom_tail COMMAND emu_unit_cpu_cart_rom_tail_test)
  set_tests_properties(emu.unit.cpu_cart_rom_tail PROPERTIES TIMEOUT 60)

  # Diagnostic VR4300 timing instrument (docs/CPU_TIMING_INSTRUMENT.md): the
  # same harness built with CPU_TIMING_INSTRUMENT, which no shipping build
  # defines. The model test restates the console's measured cycle counts; the
  # parity test runs one workload on both harness builds and requires the
  # same emulated Count and machine state from each.
  add_library(emu_cpu_harness_timing STATIC ${CPU_HARNESS_SOURCES}
    ${CPU_HARNESS_CORE}/r4300/cpu_timing_instrument.c)
  get_target_property(CPU_HARNESS_INCLUDES emu_cpu_harness INTERFACE_INCLUDE_DIRECTORIES)
  get_target_property(CPU_HARNESS_DEFINITIONS emu_cpu_harness INTERFACE_COMPILE_DEFINITIONS)
  get_target_property(CPU_HARNESS_OPTIONS emu_cpu_harness INTERFACE_COMPILE_OPTIONS)
  get_target_property(CPU_HARNESS_LIBRARIES emu_cpu_harness INTERFACE_LINK_LIBRARIES)
  target_include_directories(emu_cpu_harness_timing PUBLIC ${CPU_HARNESS_INCLUDES})
  target_compile_definitions(emu_cpu_harness_timing PUBLIC
    ${CPU_HARNESS_DEFINITIONS} CPU_TIMING_INSTRUMENT)
  target_compile_options(emu_cpu_harness_timing PUBLIC ${CPU_HARNESS_OPTIONS})
  target_link_libraries(emu_cpu_harness_timing PUBLIC ${CPU_HARNESS_LIBRARIES})
  # The block JIT's entry check wraps bjit_backend_enter at link time.
  get_target_property(CPU_HARNESS_LINK_OPTIONS emu_cpu_harness INTERFACE_LINK_OPTIONS)
  if(CPU_HARNESS_LINK_OPTIONS)
    target_link_options(emu_cpu_harness_timing INTERFACE ${CPU_HARNESS_LINK_OPTIONS})
  endif()

  add_executable(emu_unit_cpu_timing_model_test emu_unit_cpu_timing_model_test.c)
  target_link_libraries(emu_unit_cpu_timing_model_test PRIVATE emu_cpu_harness_timing)
  add_test(NAME emu.unit.cpu_timing_model COMMAND emu_unit_cpu_timing_model_test)
  set_tests_properties(emu.unit.cpu_timing_model PROPERTIES TIMEOUT 60)

  add_executable(emu_unit_cpu_timing_count_trace_off emu_unit_cpu_timing_count_trace.c)
  target_link_libraries(emu_unit_cpu_timing_count_trace_off PRIVATE emu_cpu_harness)
  add_executable(emu_unit_cpu_timing_count_trace_on emu_unit_cpu_timing_count_trace.c)
  target_link_libraries(emu_unit_cpu_timing_count_trace_on PRIVATE emu_cpu_harness_timing)
  add_test(NAME emu.unit.cpu_timing_count_parity
    COMMAND "${CMAKE_COMMAND}"
      -DTRACE_OFF=$<TARGET_FILE:emu_unit_cpu_timing_count_trace_off>
      -DTRACE_ON=$<TARGET_FILE:emu_unit_cpu_timing_count_trace_on>
      -DINSTRUMENT_OUT=${CMAKE_CURRENT_BINARY_DIR}/cpu_timing_count_trace.jsonl
      -P "${CMAKE_CURRENT_SOURCE_DIR}/support/cpu_timing_count_parity.cmake")
  set_tests_properties(emu.unit.cpu_timing_count_parity PROPERTIES TIMEOUT 120
    FIXTURES_SETUP cpu_timing_instrument_output)

  # The decision rule on synthetic windows, and the analyzer reading what the
  # instrumented trace above actually wrote.
  add_test(NAME emu.unit.cpu_timing_analysis
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/support/emu_cpu_timing_analysis_contract.py")
  set_tests_properties(emu.unit.cpu_timing_analysis PROPERTIES TIMEOUT 60
    FIXTURES_REQUIRED cpu_timing_instrument_output
    ENVIRONMENT "CPU_TIMING_INSTRUMENT_OUTPUT=${CMAKE_CURRENT_BINARY_DIR}/cpu_timing_count_trace.jsonl")

  # 30 to 40 s each on an idle desktop, 60 to 85 s on a loaded one or a shared
  # CI runner.
  if(CPU_TEST_TIMEOUT LESS 300)
    set_tests_properties(emu.unit.cpu_branch_matrix emu.unit.cpu_branch_matrix.block_jit
      emu.unit.cpu_branch_matrix.all_guarded PROPERTIES TIMEOUT 300)
  endif()

  if(CPU_HARNESS_HOST STREQUAL "x64")
    add_executable(emu_unit_bjit_x64_reach_test emu_unit_bjit_x64_reach_test.c)
    target_link_libraries(emu_unit_bjit_x64_reach_test PRIVATE emu_cpu_harness)
    add_test(NAME emu.unit.bjit_x64_reach COMMAND emu_unit_bjit_x64_reach_test)
    set_tests_properties(emu.unit.bjit_x64_reach PROPERTIES TIMEOUT ${CPU_TEST_TIMEOUT})
  endif()

  # Differential fuzzer: random machine states and instruction streams, an
  # engine against the pure interpreter. Longer runs and other engines:
  #   emu_unit_cpu_engine_fuzz_test --engine NAME --seed N --count N
  add_executable(emu_unit_cpu_engine_fuzz_test emu_unit_cpu_engine_fuzz_test.c)
  target_link_libraries(emu_unit_cpu_engine_fuzz_test PRIVATE emu_cpu_harness)
  # The reference against itself: a case must be deterministic for a
  # comparison with another engine to mean anything.
  # Not a test: times the engines on one integer workload.
  add_executable(emu_bench_cpu_engines emu_bench_cpu_engines.c)
  target_link_libraries(emu_bench_cpu_engines PRIVATE emu_cpu_harness)

  add_test(NAME emu.unit.cpu_engine_fuzz_reference
    COMMAND emu_unit_cpu_engine_fuzz_test --engine pure_interpreter --count 400)
  # The commit gate of the block JIT: host code with everything inline; the
  # same without the per-run source check, so that invalidation alone keeps
  # blocks current; and blocks run through the interpreter, which checks
  # block formation and the dispatcher apart from the host backend.
  add_test(NAME emu.unit.cpu_engine_fuzz_block_jit
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --count 2000)
  add_test(NAME emu.unit.cpu_engine_fuzz_block_jit_unverified
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --bjit-no-verify --seed 100001 --count 1000)
  add_test(NAME emu.unit.cpu_engine_fuzz_block_jit_threaded
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --bjit-threaded --seed 200001 --count 500)
  # The cached interpreter, which may stop elsewhere when a case is cut short:
  # its last PC and Count are not compared, but the handler's log is, which has
  # the Count of every exception.
  add_test(NAME emu.unit.cpu_engine_fuzz_cached
    COMMAND emu_unit_cpu_engine_fuzz_test --engine cached_interpreter --seed 600001 --count 1000)
  add_test(NAME emu.unit.cpu_engine_fuzz_cached_wide
    COMMAND emu_unit_cpu_engine_fuzz_test --engine cached_interpreter --wide --seed 700001 --count 1000)
  # An interrupt at a branch in the slot of a branch, which used to crash it.
  add_test(NAME emu.unit.cpu_engine_fuzz_cached_branch_in_slot
    COMMAND emu_unit_cpu_engine_fuzz_test --engine cached_interpreter --seed 10009502 --count 1)
  # A TLBWI that covers the page it runs from with a second entry.
  add_test(NAME emu.unit.cpu_engine_fuzz_cached_tlb_over_itself
    COMMAND emu_unit_cpu_engine_fuzz_test --engine cached_interpreter --wide --seed 902316 --count 1)
  # 64-bit addresses, which every engine leaves to the interpreter's checks.
  add_test(NAME emu.unit.cpu_engine_fuzz_wide
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --wide --seed 500001 --count 1000)
  # The first such TLB entry comes and the last one goes while blocks run.
  add_test(NAME emu.unit.cpu_engine_fuzz_extended_tlb
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --bjit-no-verify --extended-tlb --seed 1300001 --count 2000)
  # Watched addresses, the MI's modes, LL and SC, conversions at the edges.
  add_test(NAME emu.unit.cpu_engine_fuzz_rare
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --rare --seed 1100001 --count 1000)
  add_test(NAME emu.unit.cpu_engine_fuzz_cached_rare
    COMMAND emu_unit_cpu_engine_fuzz_test --engine cached_interpreter --rare --seed 1200001 --count 1000)
  add_test(NAME emu.unit.cpu_engine_fuzz_mapped
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --mapped --seed 0)
  add_test(NAME emu.unit.cpu_engine_fuzz_mapped_unverified
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --mapped --bjit-no-verify --seed 0)
  # Interpreted until it has been met twice, as short programs need it to
  # have both; the emulator waits longer (BJIT_WARM_UP).
  add_test(NAME emu.unit.cpu_engine_fuzz_warm_up
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --bjit-warm-up 2 --seed 700001 --count 1000)
  add_test(NAME emu.unit.cpu_engine_fuzz_mapped_warm_up
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --mapped --bjit-no-verify --bjit-warm-up 2 --seed 0)
  # Half a Count tick an instruction, whose remainder goes from block to block.
  add_test(NAME emu.unit.cpu_engine_fuzz_half_count
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --half-count --seed 500001 --count 1000)
  add_test(NAME emu.unit.cpu_engine_fuzz_mapped_half_count
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --mapped --half-count --seed 0)
  # The same cases through the interpreter, and with host code that does not
  # chain (0xbfbf leaves out BJIT_INLINE_CHAIN), where only the dispatcher
  # keeps mapped blocks current.
  add_test(NAME emu.unit.cpu_engine_fuzz_mapped_threaded
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --mapped --bjit-threaded --seed 0)
  add_test(NAME emu.unit.cpu_engine_fuzz_mapped_unchained
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --mapped --bjit-no-verify --bjit-inline 0xbfbf --seed 0)
  set_tests_properties(emu.unit.cpu_engine_fuzz_mapped emu.unit.cpu_engine_fuzz_mapped_unverified
    emu.unit.cpu_engine_fuzz_mapped_threaded emu.unit.cpu_engine_fuzz_mapped_unchained
    emu.unit.cpu_engine_fuzz_half_count emu.unit.cpu_engine_fuzz_mapped_half_count
    emu.unit.cpu_engine_fuzz_warm_up emu.unit.cpu_engine_fuzz_mapped_warm_up
    emu.unit.cpu_engine_fuzz_reference emu.unit.cpu_engine_fuzz_block_jit emu.unit.cpu_engine_fuzz_wide
    emu.unit.cpu_engine_fuzz_rare emu.unit.cpu_engine_fuzz_cached_rare
    emu.unit.cpu_engine_fuzz_cached emu.unit.cpu_engine_fuzz_cached_wide emu.unit.cpu_engine_fuzz_cached_branch_in_slot
    emu.unit.cpu_engine_fuzz_block_jit_unverified emu.unit.cpu_engine_fuzz_block_jit_threaded
    PROPERTIES TIMEOUT ${CPU_FUZZ_TIMEOUT} ENVIRONMENT "${CPU_TEST_ENV}")

  # Every RDRAM access through the RDRAM guard's handlers, in pages without
  # marks: plain, mapped and with the cost model.
  add_test(NAME emu.unit.cpu_engine_fuzz_guarded_clean
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --seed 500001 --count 1000)
  add_test(NAME emu.unit.cpu_engine_fuzz_guarded_clean_mapped
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --mapped --seed 0)
  add_test(NAME emu.unit.cpu_time_fuzz_guarded_clean
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --cpu-time 1 --cpu-bus --seed 600001 --count 1000)
  add_test(NAME emu.unit.cpu_time_fuzz_guarded_clean_mapped
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --mapped --cpu-time 1 --cpu-bus --seed 0)
  set_tests_properties(emu.unit.cpu_engine_fuzz_guarded_clean emu.unit.cpu_engine_fuzz_guarded_clean_mapped
    emu.unit.cpu_time_fuzz_guarded_clean emu.unit.cpu_time_fuzz_guarded_clean_mapped PROPERTIES TIMEOUT ${CPU_FUZZ_TIMEOUT}
    ENVIRONMENT "EMU_CPU_HARNESS_GUARD_ALL=2;${CPU_TEST_ENV}")

  # The same fuzzer with the VR4300 cost model driving Count
  # (r4300/cpu_time_model.h, --cpu-time): the block JIT has to charge every
  # instruction as the interpreter does, so the model's state and totals are
  # part of what is compared. The nominal values with everything inline; the
  # two ends of the range, where a dirty line's write-back stalls or costs
  # nothing; the mapped and self-modifying cases; and blocks run through the
  # interpreter, which is what a host whose backend does not charge gets.
  # The reference against itself shows that the model is deterministic.
  add_test(NAME emu.unit.cpu_time_fuzz_reference
    COMMAND emu_unit_cpu_engine_fuzz_test --engine pure_interpreter --cpu-time 1 --count 300)
  add_test(NAME emu.unit.cpu_time_fuzz_block_jit
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --cpu-time 1 --count 2000)
  add_test(NAME emu.unit.cpu_time_fuzz_block_jit_high
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --cpu-time high --bjit-no-verify --seed 100001 --count 1000)
  add_test(NAME emu.unit.cpu_time_fuzz_block_jit_low
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --cpu-time low --seed 300001 --count 1000)
  add_test(NAME emu.unit.cpu_time_fuzz_block_jit_threaded
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --bjit-threaded --cpu-time 1 --seed 200001 --count 300)
  add_test(NAME emu.unit.cpu_time_fuzz_mapped
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --mapped --cpu-time 1 --seed 0)
  add_test(NAME emu.unit.cpu_time_fuzz_warm_up
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --cpu-time 1 --cpu-bus --bjit-warm-up 2 --seed 800001 --count 1000)
  add_test(NAME emu.unit.cpu_time_fuzz_mapped_warm_up
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --mapped --cpu-time 1 --cpu-bus --bjit-warm-up 2 --seed 0)
  # With a bus model attached (cpu_time_bus_wait): both report every access.
  add_test(NAME emu.unit.cpu_time_fuzz_bus
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --cpu-time 1 --cpu-bus --seed 400001 --count 1000)
  add_test(NAME emu.unit.cpu_time_fuzz_bus_mapped
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --mapped --cpu-time 1 --cpu-bus --seed 0)
  # 250028627 loops for 2 million instructions with a watch address set. The
  # limit on interpreted code must not count those.
  add_test(NAME emu.unit.cpu_time_fuzz_watched_loop
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --cpu-time 1 --cpu-bus --seed 250028600 --count 100)
  # 620000756 does the same while a watch exception waits.
  add_test(NAME emu.unit.cpu_time_fuzz_waiting_watch_loop
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --rare --cpu-time 1 --cpu-bus --seed 620000700 --count 100)
  # 430020860 makes kseg0 uncached (Config.K0) and reads, from mapped code, a
  # line that is still in the D-cache.
  add_test(NAME emu.unit.cpu_time_fuzz_kseg0_uncached
    COMMAND emu_unit_cpu_engine_fuzz_test --engine block_jit --rare --cpu-time 1 --seed 430020800 --count 100)
  set_tests_properties(emu.unit.cpu_time_fuzz_bus emu.unit.cpu_time_fuzz_bus_mapped
    emu.unit.cpu_time_fuzz_watched_loop emu.unit.cpu_time_fuzz_waiting_watch_loop
    emu.unit.cpu_time_fuzz_kseg0_uncached
    emu.unit.cpu_time_fuzz_warm_up emu.unit.cpu_time_fuzz_mapped_warm_up
    emu.unit.cpu_time_fuzz_reference emu.unit.cpu_time_fuzz_block_jit
    emu.unit.cpu_time_fuzz_block_jit_high emu.unit.cpu_time_fuzz_block_jit_low
    emu.unit.cpu_time_fuzz_block_jit_threaded emu.unit.cpu_time_fuzz_mapped
    PROPERTIES TIMEOUT ${CPU_FUZZ_TIMEOUT} ENVIRONMENT "${CPU_TEST_ENV}")

  # The switch itself: its settings, Count under the model on both engines,
  # and the PRCT savestate chunk (docs/SAVESTATE_FORMAT.md).
  add_executable(emu_unit_cpu_time_switch_test emu_unit_cpu_time_switch_test.c)
  target_link_libraries(emu_unit_cpu_time_switch_test PRIVATE emu_cpu_harness)
  add_test(NAME emu.unit.cpu_time_switch COMMAND emu_unit_cpu_time_switch_test)
  set_tests_properties(emu.unit.cpu_time_switch PROPERTIES TIMEOUT ${CPU_TEST_TIMEOUT}
    ENVIRONMENT "${CPU_TEST_ENV}")
endif()

# Class L's mask classifier (tools/masks), in the emu-required profile. It skips (77) where numpy or Pillow is not
# importable; the label optional-deps lets the emu-required gate name that skip instead of failing the run, and a
# landing that cites class L must show a run where it passed.
add_test(
  NAME tools.masks.lod_classify
  COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/masks/run_tests.py" test_lod_classify
)
set_tests_properties(tools.masks.lod_classify PROPERTIES SKIP_RETURN_CODE 77 LABELS optional-deps)
