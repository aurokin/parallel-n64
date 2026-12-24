#!/usr/bin/env bash
# The CPU engine tests as Android programs: compiled by the NDK and linked with
# Android's C library into static executables, which run on Linux with the same
# processor. A build and its run may be on two machines, with the repository at
# the same path on both.
#
#   ANDROID_NDK_ROOT=... tools/release/android_cpu_tests.sh build arm64-v8a
#   tools/release/android_cpu_tests.sh run arm64-v8a
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.."

mode="${1:?build or run}"
abi="${2:?arm64-v8a or x86_64}"
dir="build/android-$abi"
tests='^emu\.unit\.(cpu_|bjit)'
# Not programs for the target: checks of the source tree and of recorded files.
leave_out='^emu\.unit\.cpu_(timing_analysis|core_default_contract)'

case "$mode" in
  build)
    # Android's C library on arm64 refuses to start a static program whose
    # thread-local segment is aligned to less than 64 bytes. One variable with
    # that alignment, linked into every program, aligns the segment.
    mkdir -p "$dir"
    echo '__attribute__((used, retain, aligned(64))) __thread char tls_alignment[64];' > "$dir/tls_alignment.c"
    "$(echo "${ANDROID_NDK_ROOT:?}"/toolchains/llvm/prebuilt/*/bin/clang)" \
      --target="${abi/arm64-v8a/aarch64}-linux-android24" -fno-emulated-tls \
      -c "$dir/tls_alignment.c" -o "$dir/tls_alignment.o"
    cmake -S . -B "$dir" \
      -DCMAKE_TOOLCHAIN_FILE="${ANDROID_NDK_ROOT:?}/build/cmake/android.toolchain.cmake" \
      -DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-24 -DANDROID_STL=c++_static \
      -DCMAKE_EXE_LINKER_FLAGS="-static $PWD/$dir/tls_alignment.o"
    # ctest cannot build what it selects: the programs named by the chosen tests.
    mapfile -t targets < <(python3 - "$dir" "$tests" "$leave_out" <<'PY'
import pathlib, re, sys

build, tests, leave_out = pathlib.Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3]
found = set()
for listing in build.rglob("CTestTestfile.cmake"):
    for line in listing.read_text().splitlines():
        name = re.match(r'add_test\((?:\[=*\[|"?)([\w.]+)', line)
        if name and re.search(tests, name[1]) and not re.search(leave_out, name[1]):
            found.update(re.findall(re.escape(str(build)) + r"/(?:[\w-]+/)*(emu_\w+)(?=[\s\"\])])", line))
if not found:
    sys.exit("no CPU tests found")
print("\n".join(sorted(found)))
PY
    )
    [ "${#targets[@]}" -gt 0 ]
    cmake --build "$dir" -j"$(nproc)" --target "${targets[@]}"
    ;;
  run)
    ctest --test-dir "$dir" --output-on-failure --no-tests=error -j"$(nproc)" -R "$tests" -E "$leave_out"
    ;;
  *)
    echo "unknown mode: $mode" >&2
    exit 2
    ;;
esac
