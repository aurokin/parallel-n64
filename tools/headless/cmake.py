import sys
p=sys.argv[1]; s=open(p).read(); m='  # Cartridge ROM reads in a partly filled last 64 KiB region.\n'; assert s.count(m)==1
s=s.replace(m,'''  add_executable(emu_run_game emu_run_game.cpp emu_run_game_rdp.cpp "${CMAKE_SOURCE_DIR}/mupen64plus-rsp-cxd4/rsp.c" ${parallel_rsp_sources})
  target_include_directories(emu_run_game PRIVATE "${parallel_rsp_dir}" "${parallel_rsp_dir}/arch/simd/rsp")
  target_compile_definitions(emu_run_game PRIVATE CPU_HARNESS_PARALLEL_RSP ARCH_MIN_SSE2)
  target_compile_options(emu_run_game PRIVATE -fpermissive)
  target_link_libraries(emu_run_game PRIVATE emu_cpu_harness)

'''+m); open(p,'w').write(s)
