#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-$SCRIPT_DIR/build/ctest}"
PARALLEL_JOBS="${PARALLEL_JOBS:-$(nproc)}"

clean_build=0
list_only=0
selected_profile="all"
build_dir_overridden=0
enable_tsan=0
enable_runtime_conformance=0
has_regex_override=0
run_heavy=0
no_skips=0
declare -a ctest_args
ctest_args=(--output-on-failure)

usage() {
  cat <<'EOF'
Usage:
  run-tests.sh [options] [-- CTEST_ARGS...]

Options:
  --clean               Remove build dir before configuring (and force a full
                        libretro core rebuild for the runtime profile)
  --list                List tests without running them
  --build-dir PATH      Override build dir (default: ./build/ctest)
  --profile NAME        Test profile: all|emu-required|emu-harness|emu-conformance|emu-runtime-conformance|emu-conformance-roms|emu-tsan|emu-heavy
  -R REGEX              Pass test regex to ctest
  --no-skips            Fail when a test that was selected skips itself, for
                        example without a Vulkan driver (CI sets this)
  -h, --help            Show this help

The runtime profiles (emu-runtime-conformance, emu-conformance-roms) rebuild
./paralleish_libretro.so with the Makefile's defaults: both RSPs on x86-64
Linux, so the conformance ROMs run every engine with CXD4 and paraLLEl-RSP.
HAVE_PARALLEL_RSP=0 in the environment builds and tests CXD4 only.

The heavy tier is the tests labelled "heavy": they need more memory than the
4 GB the default suite runs under (an 8x renderer on lavapipe). Every profile
but emu-heavy leaves them out and prints each one it left out on a
"[tests] heavy-skipped=N:" line, so a skip never reads as a pass. emu-heavy
runs the heavy tier alone, under its own job's memory cap.

Examples:
  ./run-tests.sh
  ./run-tests.sh --profile emu-required
  ./run-tests.sh --profile emu-runtime-conformance
  ./run-tests.sh --profile emu-conformance-roms
  ./run-tests.sh --profile emu-tsan
  ./run-tests.sh --profile emu-heavy
  ./run-tests.sh --list
  ./run-tests.sh -R emu.unit.rdp_command_ingest
  ./run-tests.sh -- --repeat until-fail:10
EOF
}

tsan_preflight() {
  local tmpdir probe_src probe_bin build_log run_log compiler
  compiler="${CXX:-c++}"
  tmpdir="$(mktemp -d)"
  probe_src="$tmpdir/tsan_preflight.cpp"
  probe_bin="$tmpdir/tsan_preflight"
  build_log="$tmpdir/build.log"
  run_log="$tmpdir/run.log"

  cat > "$probe_src" <<'EOF'
#include <atomic>
#include <thread>

int main()
{
  std::atomic<int> value{0};
  std::thread worker([&]() { value.store(1, std::memory_order_relaxed); });
  worker.join();
  return value.load(std::memory_order_relaxed) == 1 ? 0 : 1;
}
EOF

  if ! "$compiler" -fsanitize=thread -fno-omit-frame-pointer "$probe_src" -o "$probe_bin" >"$build_log" 2>&1; then
    echo "[tests] tsan preflight compile failed with $compiler:" >&2
    sed -n '1,5p' "$build_log" >&2
    rm -rf "$tmpdir"
    return 1
  fi

  if ! "$probe_bin" >"$run_log" 2>&1; then
    echo "[tests] tsan preflight runtime check failed:" >&2
    sed -n '1,5p' "$run_log" >&2
    rm -rf "$tmpdir"
    return 1
  fi

  rm -rf "$tmpdir"
  return 0
}

# Refuse to run tests whose executable cannot do real work. A 0-byte file runs
# as an empty shell script and exits 0, so a truncated build (as a host crash
# leaves one) would otherwise pass. Executables built in the build dir must be
# ELF; the script a python3, bash or sh test runs must not be empty.
check_test_files() {
  python3 - "$BUILD_DIR" "${ctest_args[@]}" <<'EOF'
import json, os, shutil, subprocess, sys, tempfile

build_dir, ctest_args = sys.argv[1], sys.argv[2:]
with tempfile.TemporaryDirectory() as scratch:
    # The listing writes a JUnit file too when the caller asked for one; keep
    # the caller's file for the real run (the last --output-junit wins).
    listing = subprocess.run(["ctest", "--test-dir", build_dir, "--show-only=json-v1", *ctest_args,
                              "--output-junit", os.path.join(scratch, "listing.xml")],
                             check=True, stdout=subprocess.PIPE, text=True).stdout
build_prefix = os.path.realpath(build_dir) + os.sep
problems = []
for test in json.loads(listing).get("tests", []):
    command = test.get("command") or []
    if not command:
        continue
    executable = shutil.which(command[0]) or command[0]
    files = [(executable, os.path.realpath(executable).startswith(build_prefix))]
    if os.path.basename(command[0]) in ("python3", "bash", "sh") and len(command) > 1:
        files.append((command[1], False))
    for path, must_be_elf in files:
        try:
            with open(path, "rb") as handle:
                magic = handle.read(4)
        except OSError as error:
            problems.append(f"{test['name']}: {path}: {error.strerror}")
            continue
        if not magic:
            problems.append(f"{test['name']}: {path} is empty")
        elif must_be_elf and magic != b"\x7fELF":
            problems.append(f"{test['name']}: {path} is not an ELF executable")
for problem in problems:
    print(f"[tests] refusing to run {problem}", file=sys.stderr)
sys.exit(1 if problems else 0)
EOF
}

# The heavy-tier tests the profile's selection would have run, one name per
# line. selection_args is the selection before the heavy tier was left out.
heavy_skipped() {
  python3 - "$BUILD_DIR" "$HEAVY_LABEL" "${selection_args[@]}" <<'EOF'
import json, os, subprocess, sys, tempfile

build_dir, label, selection = sys.argv[1], sys.argv[2], sys.argv[3:]
with tempfile.TemporaryDirectory() as scratch:
    # As in check_test_files: keep a caller's --output-junit for the real run.
    listing = subprocess.run(["ctest", "--test-dir", build_dir, "--show-only=json-v1", *selection, "-L", label,
                              "--output-junit", os.path.join(scratch, "listing.xml")],
                             check=True, stdout=subprocess.PIPE, text=True).stdout
for test in json.loads(listing).get("tests", []):
    print(test["name"])
EOF
}

# One line naming every heavy-tier test this run leaves out; gates parse it.
report_heavy_skipped() {
  (( run_heavy )) && return 0
  local names
  names="$(heavy_skipped)"
  if [[ -z "$names" ]]; then
    echo "[tests] heavy-skipped=0:"
  else
    echo "[tests] heavy-skipped=$(wc -l <<<"$names"):" $names
    echo "[tests] the heavy tier is not run here: run it with --profile emu-heavy under its own memory cap"
  fi
}

while (($#)); do
  case "$1" in
    --clean)
      clean_build=1
      ;;
    --list)
      list_only=1
      ;;
    --build-dir)
      shift
      BUILD_DIR="${1:-}"
      if [[ -z "$BUILD_DIR" ]]; then
        echo "--build-dir requires a path." >&2
        exit 2
      fi
      build_dir_overridden=1
      ;;
    --no-skips)
      no_skips=1
      ;;
    --profile)
      shift
      selected_profile="${1:-}"
      if [[ -z "$selected_profile" ]]; then
        echo "--profile requires a value." >&2
        exit 2
      fi
      ;;
    -R)
      shift
      if [[ -z "${1:-}" ]]; then
        echo "-R requires a regex value." >&2
        exit 2
      fi
      has_regex_override=1
      ctest_args+=(-R "$1")
      ;;
    --)
      shift
      ctest_args+=("$@")
      break
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      ctest_args+=("$1")
      ;;
  esac
  shift
done

if (( has_regex_override )) && [[ "$selected_profile" != "all" ]]; then
  echo "--profile cannot be combined with -R." >&2
  exit 2
fi

case "$selected_profile" in
  all)
    ;;
  emu-harness)
    ctest_args+=(-R "^emu\\.support\\.(interactive_load|interactive_lifecycle|adapter_config)_contract$")
    ;;
  emu-required)
    ctest_args+=(-E "^emu\\.support\\.(interactive_load|interactive_lifecycle|adapter_config)_contract$")
    # tools.masks.*: the mask classifiers, labelled optional-deps (they skip without numpy or Pillow).
    ctest_args+=(-R "^(emu\\.(unit\\.|support\\.)|tools\\.masks\\.)")
    ;;
  emu-conformance)
    ctest_args+=(-R "^emu\\.conformance\\.")
    ;;
  emu-runtime-conformance)
    enable_runtime_conformance=1
    ctest_args+=(-R "^emu\\.conformance\\.(runtime_smoke_lavapipe)$")
    ;;
  emu-conformance-roms)
    enable_runtime_conformance=1
    ctest_args+=(-R "^emu\\.conformance\\.test_roms_")
    ;;
  emu-tsan)
    enable_tsan=1
    ctest_args+=(-R "^emu\\.unit\\.(command_ring_policy|command_queue|worker_thread)$")
    ;;
  emu-heavy)
    run_heavy=1
    ;;
  *)
    echo "Unknown --profile value: $selected_profile" >&2
    exit 2
    ;;
esac

# The heavy tier: emu-heavy selects it alone, every other selection leaves it
# out. ctest takes -L/-LE as a regex, hence the anchors.
HEAVY_LABEL='^heavy$'
declare -a selection_args
selection_args=("${ctest_args[@]}")
if (( run_heavy )); then
  ctest_args+=(-L "$HEAVY_LABEL")
else
  ctest_args+=(-LE "$HEAVY_LABEL")
fi

if (( enable_tsan )) && (( !build_dir_overridden )); then
  BUILD_DIR="$SCRIPT_DIR/build/ctest-tsan"
fi

declare -a cmake_args
cmake_args=()
if (( enable_tsan )); then
  cmake_args+=(
    "-DCMAKE_BUILD_TYPE=RelWithDebInfo"
    "-DCMAKE_C_FLAGS=-fsanitize=thread -fno-omit-frame-pointer"
    "-DCMAKE_CXX_FLAGS=-fsanitize=thread -fno-omit-frame-pointer"
    "-DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread"
    "-DCMAKE_SHARED_LINKER_FLAGS=-fsanitize=thread"
  )
fi

if (( enable_tsan )) && [[ "${EMU_TSAN_FORCE:-0}" != "1" ]]; then
  if ! tsan_preflight; then
    echo "[tests] emu-tsan skipped: ThreadSanitizer is unavailable in this environment." >&2
    echo "[tests] set EMU_TSAN_FORCE=1 to force execution anyway." >&2
    exit 77
  fi
fi

if (( enable_runtime_conformance )); then
  export EMU_ENABLE_RUNTIME_CONFORMANCE=1
fi

if (( clean_build )) && [[ -d "$BUILD_DIR" ]]; then
  rm -rf "$BUILD_DIR"
fi

declare -a build_args
build_args=(--parallel "$PARALLEL_JOBS")
if (( enable_tsan )); then
  build_args+=(--target emu_unit_command_ring_policy_test emu_unit_command_queue_test emu_unit_worker_thread_test)
fi

echo "[tests] profile: $selected_profile"
echo "[tests] configure: $BUILD_DIR"
cmake -S "$SCRIPT_DIR" -B "$BUILD_DIR" "${cmake_args[@]}"

echo "[tests] build: $BUILD_DIR"
cmake --build "$BUILD_DIR" "${build_args[@]}"

if (( enable_runtime_conformance )); then
  declare -a core_make_args
  core_make_args=(-j"$PARALLEL_JOBS")
  if (( clean_build )); then
    core_make_args+=(-B)
  fi
  # HAVE_PARALLEL_RSP comes from the environment, else the Makefile's "auto".
  echo "[tests] build runtime libretro core: $SCRIPT_DIR/paralleish_libretro.so (HAVE_PARALLEL_RSP=${HAVE_PARALLEL_RSP:-auto})"
  make -C "$SCRIPT_DIR" "${core_make_args[@]}" HAVE_PARALLEL=1 HAVE_PARALLEL_RSP="${HAVE_PARALLEL_RSP:-auto}" paralleish_libretro.so
fi

if (( list_only )); then
  report_heavy_skipped
  echo "[tests] list"
  ctest --test-dir "$BUILD_DIR" -N "${ctest_args[@]}"
else
  echo "[tests] check test files"
  if ! check_test_files; then
    echo "[tests] refused: rebuild from clean (--clean), or restore a truncated source." >&2
    exit 1
  fi
  report_heavy_skipped
  echo "[tests] run"
  # A selection that matches no test fails instead of passing vacuously.
  ctest_rc=0
  ctest_log="$(mktemp)"
  trap 'rm -f "$ctest_log"' EXIT
  ctest --test-dir "$BUILD_DIR" --no-tests=error "${ctest_args[@]}" | tee "$ctest_log" || ctest_rc=$?
  # Again under ctest's summary, where a reader looks for what did not pass.
  report_heavy_skipped
  # ctest counts a skipped test as passed.
  if (( no_skips )) && grep -E '^ *[0-9]+/[0-9]+ Test +#[0-9]+: .*\*\*\*(Skipped|Not Run)' "$ctest_log" >&2; then
    echo "[tests] failed: the tests above were skipped, and --no-skips allows none." >&2
    (( ctest_rc )) || ctest_rc=1
  fi
  exit "$ctest_rc"
fi
