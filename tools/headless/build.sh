#!/usr/bin/env bash
# Diagnostic: builds the headless runner on three commits.
set -euo pipefail; H=$PWD/tools/headless; mkdir -p dist
one() {
  git worktree add -q --detach /tmp/$1 $2; T=/tmp/$1/tests/emulator_behavior; cp $H/*.cpp $T/
  grep -q cpu_time_resolve /tmp/$1/mupen64plus-core/src/main/device_time.h || sed -i 's/^#if __has_include("ri.rdram_bus.h")/#if 0/' $T/emu_run_game.cpp
  sed -i 's/^#define STUB(name) int/#define STUB(name) __attribute__((weak)) int/' $T/support/cpu_harness.c; grep -q '^#define STUB(name) __attribute__' $T/support/cpu_harness.c
  python3 $H/cmake.py $T/CMakeLists.txt; cd /tmp/$1; cmake -S . -B b -DCMAKE_BUILD_TYPE=RelWithDebInfo > cfg.log 2>&1 || { tail -20 cfg.log; exit 1; }
  cmake --build b --target emu_run_game -j2; cp b/tests/emulator_behavior/emu_run_game $H/run-$1; }
p=(); (one base bb3a802d23c36478694f3124286b537c19810ea3) & p+=($!); (one frz 83de04e52e80902c9aa69d04f45771d45dafa2f4) & p+=($!);  for x in "${p[@]}"; do wait $x; done
cd $H; python3 -m zipfile -c ../../dist/runners.zip run-base run-frz
