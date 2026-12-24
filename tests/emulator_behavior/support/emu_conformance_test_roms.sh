#!/usr/bin/env bash
# Run one public conformance-ROM suite (tools/conformance/test_roms.json) on
# every selected condition (CPU engine x RSP) and fail on any failure the
# manifest or the sub-test expectations do not list, or on a stale one, or on
# any result of the block JIT that differs from the pure interpreter's
# (tools/conformance/engine_parity.py) without an explanation.
#
# Usage: emu_conformance_test_roms.sh <suite>
#
# Inputs (environment):
#   EMU_ENABLE_RUNTIME_CONFORMANCE=1   opt in (otherwise skip)
#   EMU_CONFORMANCE_ROMS               staged ROMs (default assets/conformance-roms;
#                                      stage with tools/conformance/fetch_test_roms.py)
#   EMU_CONFORMANCE_CORE               core (default ./paralleish_libretro.so)
#   EMU_CONFORMANCE_CPUCORES           engines (default: the three of an x86-64 build, named; krom_rdp: cached_interpreter)
#   EMU_CONFORMANCE_RSPS               RSPs (default: every RSP the core contains:
#                                      cxd4 and parallel in a default x86-64 Linux
#                                      build, cxd4 in a HAVE_PARALLEL_RSP=0 build)
#   EMU_CONFORMANCE_PART               I/N: only every N-th ROM, from the I-th (default all)
#   EMU_CONFORMANCE_GATING_ONLY=1      leave out the ROMs whose failure is only reported
#   EMU_CONFORMANCE_RUNTIME_CLASS      runtime class label (default local-1x)
#   EMU_CONFORMANCE_OPTION_PROFILE     option profile (default shipped: every option at the
#                                      core's default, so 1x; engine and RSP are added)
#   EMU_CONFORMANCE_OUT                output root (default artifacts/conformance-roms)
#   RETROARCH_BIN, RETROARCH_BASE_CONFIG, RETROARCH_EXTRA_APPEND_CONFIG (optional)
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "$SCRIPT_DIR/../../.." && pwd)"
SUITE="${1:?usage: $0 <suite>}"

if [[ "${EMU_ENABLE_RUNTIME_CONFORMANCE:-0}" != "1" ]]; then
  echo "SKIP: set EMU_ENABLE_RUNTIME_CONFORMANCE=1 to run the $SUITE conformance ROMs."
  exit 77
fi

ROMS="${EMU_CONFORMANCE_ROMS:-$REPO_ROOT/assets/conformance-roms}"
CORE_PATH="${EMU_CONFORMANCE_CORE:-$REPO_ROOT/paralleish_libretro.so}"
# Every engine is named: a run never follows the core's default engine.
CPUCORES="${EMU_CONFORMANCE_CPUCORES:-cached_interpreter pure_interpreter block_jit}"
RSPS="${EMU_CONFORMANCE_RSPS:-}"
# krom_rdp checks RDP output, which neither the CPU engine nor the RSP changes,
# so one condition is enough: the one its gating baseline was recorded on.
if [[ "$SUITE" == krom_rdp ]]; then
  CPUCORES="${EMU_CONFORMANCE_CPUCORES:-cached_interpreter}"
  if [[ -z "$RSPS" ]] && grep -qa parallelRSPDoRspCycles "$CORE_PATH" 2>/dev/null; then
    RSPS="parallel"
  fi
fi
RUNTIME_CLASS="${EMU_CONFORMANCE_RUNTIME_CLASS:-local-1x}"
OPTION_PROFILE="${EMU_CONFORMANCE_OPTION_PROFILE:-shipped}"
OUT_ROOT="${EMU_CONFORMANCE_OUT:-$REPO_ROOT/artifacts/conformance-roms}"
RETROARCH_BIN="${RETROARCH_BIN:-$(command -v retroarch || true)}"
RETROARCH_BASE_CONFIG="${RETROARCH_BASE_CONFIG:-}"

# A wholly unstaged suite is an opt-out and skips; once anything is staged,
# missing runtime inputs are failures.
if [[ -z "$(find "$ROMS/$SUITE" -type f -print -quit 2>/dev/null)" ]]; then
  echo "SKIP: no $SUITE ROMs staged under $ROMS/$SUITE (stage with tools/conformance/fetch_test_roms.py)."
  exit 77
fi
if [[ ! -f "$CORE_PATH" ]]; then
  echo "FAIL: libretro core not found at $CORE_PATH (build it or set EMU_CONFORMANCE_CORE)." >&2
  exit 1
fi
if [[ ! -x "$RETROARCH_BIN" ]]; then
  echo "FAIL: RetroArch binary not found (set RETROARCH_BIN)." >&2
  exit 1
fi
if [[ ! -f "$RETROARCH_BASE_CONFIG" ]]; then
  echo "FAIL: RetroArch base config not found at '$RETROARCH_BASE_CONFIG' (set RETROARCH_BASE_CONFIG)." >&2
  exit 1
fi

if [[ -z "$RSPS" ]]; then
  # The runner refuses an RSP the core lacks; by default run the ones it has
  # (paraLLEl-RSP's entry points exist only in builds that include it: the
  # default on x86-64 Linux, absent with HAVE_PARALLEL_RSP=0).
  RSPS="cxd4"
  if grep -qa parallelRSPDoRspCycles "$CORE_PATH"; then
    RSPS="cxd4 parallel"
  else
    echo "NOTE: $CORE_PATH is a CXD4-only build (HAVE_PARALLEL_RSP=0, or a platform built without paraLLEl-RSP); running the cxd4 conditions only."
  fi
fi

extra=(--part "${EMU_CONFORMANCE_PART:-1/1}")
if [[ "${EMU_CONFORMANCE_GATING_ONLY:-0}" == 1 ]]; then
  extra+=(--gating-only)
fi
if [[ -n "${RETROARCH_EXTRA_APPEND_CONFIG:-}" ]]; then
  extra+=(--extra-append-config "$RETROARCH_EXTRA_APPEND_CONFIG")
fi

out="$OUT_ROOT/$SUITE-$(date -u +%Y%m%dT%H%M%SZ)"
ran=0
failed=0
stale=0
for cpucore in $CPUCORES; do
  for rsp in $RSPS; do
    set +e
    python3 "$REPO_ROOT/tools/conformance/run_test_roms.py" \
      --roms "$ROMS" --select "suite=$SUITE" --cpucore "$cpucore" --rsp "$rsp" \
      --core "$CORE_PATH" --retroarch-bin "$RETROARCH_BIN" --base-config "$RETROARCH_BASE_CONFIG" \
      "${extra[@]}" --runtime-class "$RUNTIME_CLASS" --option-profile "$OPTION_PROFILE" \
      --out "$out/$rsp/$cpucore"
    status=$?
    set -e
    case "$status" in
      0) ran=1 ;;
      77)
        echo "SKIP: no $SUITE ROM is staged under $ROMS (see tools/conformance/README.md)."
        exit 77
        ;;
      1) ran=1; failed=1 ;;
      4) ran=1; stale=1 ;;
      *) echo "FAIL: conformance runner exited with status $status." >&2; exit 1 ;;
    esac
  done
done

# The block JIT must match the pure interpreter wherever both ran.
parity=0
if ((ran)) && [[ " $CPUCORES " == *" pure_interpreter "* && " $CPUCORES " == *" block_jit "* ]]; then
  set +e
  python3 "$REPO_ROOT/tools/conformance/engine_parity.py" check "$out"/*/*/results.jsonl
  status=$?
  set -e
  case "$status" in
    0) ;;
    1) parity=1 ;;
    *) echo "FAIL: engine parity check exited with status $status." >&2; exit 1 ;;
  esac
fi

if ((parity)); then
  echo "FAIL: $SUITE: the block JIT differs from the pure interpreter without an explanation" \
    "(tools/conformance/engine_parity.json); reports under $out." >&2
fi
if ((failed)); then
  echo "FAIL: $SUITE conformance ROMs have unlisted failures; reports under $out." >&2
  exit 1
fi
if ((parity)); then
  exit 1
fi
if ((stale)); then
  echo "FAIL (stale): $SUITE has listed failures that now pass or changed; update the manifest or" \
    "tools/conformance/expectations (see tools/conformance/README.md). Reports under $out." >&2
  exit 1
fi
((ran)) && echo "emu_conformance_test_roms: PASS ($SUITE; reports under $out)"
