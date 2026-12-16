#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
JOBS="${JOBS:-$(nproc)}"
BUILD_TYPE="${BUILD_TYPE:-release}"
HAVE_PARALLEL="${HAVE_PARALLEL:-1}"
HAVE_PARALLEL_RSP="${HAVE_PARALLEL_RSP:-auto}"
AUTO_CLEAN="${RUN_BUILD_AUTO_CLEAN:-1}"
STATE_DIR="$SCRIPT_DIR/.build"
STATE_FILE="$STATE_DIR/run-build.last-fingerprint"
DO_CLEAN=0
declare -a passthrough_args=()

usage() {
  cat <<'EOF'
Usage:
  run-build.sh [options] [-- MAKE_ARGS...]

Options:
  --clean                 Run `make clean` before building
  --jobs N                Parallel jobs (default: nproc)
  --debug                 Build with DEBUG=1
  --release               Build with DEBUG=0 (default)
  --parallel-rsp          Build paraLLEl-RSP in beside CXD4 (HAVE_PARALLEL_RSP=1)
  --no-parallel-rsp       Build CXD4 only (HAVE_PARALLEL_RSP=0)
  -h, --help              Show this help

Notes:
  - Defaults match a plain `make` and the runtime test profile:
    HAVE_PARALLEL=1, HAVE_PARALLEL_RSP=auto (both RSPs on x86-64 Linux, where
    the RSP option's "auto" then selects paraLLEl-RSP; CXD4 only elsewhere).
    Vulkan paraLLEl-RDP is required.
  - Automatically runs `make clean` when effective build flags change.
    Set `RUN_BUILD_AUTO_CLEAN=0` to disable this behavior.
  - Additional make args can be passed after `--`.
EOF
}

compute_build_fingerprint() {
  {
    printf 'HAVE_PARALLEL=%s\n' "$HAVE_PARALLEL"
    printf 'HAVE_PARALLEL_RSP=%s\n' "$HAVE_PARALLEL_RSP"
    printf 'DEBUG=%s\n' "$MAKE_DEBUG"
    for arg in "${passthrough_args[@]}"; do
      printf 'ARG=%s\n' "$arg"
    done
  } | sha256sum | awk '{ print $1 }'
}

while (($#)); do
  case "$1" in
    --clean)
      DO_CLEAN=1
      ;;
    --jobs)
      shift
      JOBS="${1:-}"
      if [[ -z "$JOBS" ]]; then
        echo "--jobs requires a value." >&2
        exit 2
      fi
      ;;
    --debug)
      BUILD_TYPE="debug"
      ;;
    --release)
      BUILD_TYPE="release"
      ;;
    --no-parallel-rsp)
      HAVE_PARALLEL_RSP=0
      ;;
    --parallel-rsp)
      HAVE_PARALLEL_RSP=1
      ;;
    --)
      shift
      passthrough_args+=("$@")
      break
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      passthrough_args+=("$1")
      ;;
  esac
  shift
done

MAKE_DEBUG=0
if [[ "$BUILD_TYPE" == "debug" ]]; then
  MAKE_DEBUG=1
fi

BUILD_FINGERPRINT="$(compute_build_fingerprint)"

cd "$SCRIPT_DIR"

if (( DO_CLEAN )); then
  echo "[build] clean"
  make clean
fi

mkdir -p "$STATE_DIR"
LAST_FINGERPRINT=""
if [[ -f "$STATE_FILE" ]]; then
  LAST_FINGERPRINT="$(<"$STATE_FILE")"
fi

if [[ "$AUTO_CLEAN" != "0" && "$LAST_FINGERPRINT" != "$BUILD_FINGERPRINT" && "$DO_CLEAN" -eq 0 ]]; then
  echo "[build] auto-clean: build flags changed"
  make clean
fi

echo "[build] make -j$JOBS HAVE_PARALLEL=$HAVE_PARALLEL HAVE_PARALLEL_RSP=$HAVE_PARALLEL_RSP DEBUG=$MAKE_DEBUG"
make -j"$JOBS" \
  HAVE_PARALLEL="$HAVE_PARALLEL" \
  HAVE_PARALLEL_RSP="$HAVE_PARALLEL_RSP" \
  DEBUG="$MAKE_DEBUG" \
  "${passthrough_args[@]}"

printf '%s\n' "$BUILD_FINGERPRINT" > "$STATE_FILE"

# The library make wrote: TARGET= when the caller passes one (relative to the
# checkout, as make reads it), else the Makefile's name (HAVE_VULKAN_DEBUG=1
# builds paralleish_debug).
# Labelling a fixed path instead reported whatever library an earlier build
# had left in the checkout.
target_name=paralleish
if [[ "${HAVE_VULKAN_DEBUG:-}" == "1" ]]; then
  target_name=paralleish_debug
fi
output=""
for arg in "${passthrough_args[@]}"; do
  if [[ "$arg" == HAVE_VULKAN_DEBUG=1 ]]; then
    target_name=paralleish_debug
  elif [[ "$arg" == TARGET=* ]]; then
    output="${arg#TARGET=}"
    [[ "$output" == /* ]] || output="$SCRIPT_DIR/$output"
  fi
done
output="${output:-$SCRIPT_DIR/${target_name}_libretro.so}"

if [[ ! -f "$output" ]]; then
  rsps="unknown, no library there"
elif grep -qa parallelRSPDoRspCycles "$output"; then
  rsps="paraLLEl-RSP (auto) and CXD4"
else
  rsps="CXD4 only"
fi
echo "[build] output: $output (RSP: $rsps)"
