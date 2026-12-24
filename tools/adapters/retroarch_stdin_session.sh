#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage:
  tools/adapters/retroarch_stdin_session.sh [options] --command CMD [--command CMD ...]

Required:
  --bundle-dir PATH     Output bundle directory
  --rom PATH            Content path
  --core PATH           Core path

Options:
  --mode off|on         Scenario mode label (default: off)
  --retroarch-bin PATH  RetroArch executable path
  --base-config PATH    Base RetroArch config path
  --startup-wait SEC    Seconds to wait before sending commands (default: 8)
  --core-options-template PATH
                        Copy PATH as the session core options file instead of
                        generating the parallel-n64 defaults
  --extra-append-config PATH
                        Snapshot PATH and load it after the generated appendconfig
                        (later files override earlier files)
  --command CMD         Command to send over stdin interface (repeatable)
                        Local pseudo-commands:
                        WAIT <seconds>
                        WAIT_COMMAND_READY <timeout_seconds>
                        WAIT_STATUS <state> <timeout_seconds>
                        WAIT_STATUS_FRAME <state> <min_frame> <timeout_seconds>
                        WAIT_LOG <timeout_seconds> <literal pattern>
                        WAIT_NEW_CAPTURE <timeout_seconds>
                        WAIT_CORE_MEMORY_HEX <address> <number_of_bytes> <expected_hex> <timeout_seconds>
                        SNAPSHOT_CORE_MEMORY <label> <address> <number_of_bytes>
                        SNAPSHOT_CORE_POINTER_MEMORY <label> <pointer_address> <number_of_bytes>
  --print-runtime-lock  Print the host runtime lock path and exit
  -h, --help            Show this help
EOF
}

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "$SCRIPT_DIR/../.." && pwd)"
# One RetroArch per host: both adapters and the benchmark hold this lock. The
# path is fixed and host-wide, never under TMPDIR, so a caller with a private
# TMPDIR still contends for the same lock. PARALLEL_N64_RUNTIME_LOCK is for
# tests only; keep the basename so the interactive `doctor` finds holders.
LOCK_FILE="${PARALLEL_N64_RUNTIME_LOCK:-/tmp/parallel-n64-retroarch-runtime.lock}"
LOCK_FD=""

acquire_runtime_lock() {
  exec {LOCK_FD}> "$LOCK_FILE"
  if ! flock -n "$LOCK_FD"; then
    echo "Another tracked RetroArch runtime scenario is already holding the launch lock." >&2
    exit 1
  fi
}

fail_if_retroarch_running() {
  local matches
  matches="$(running_retroarch_processes || true)"
  if [[ -n "$matches" ]]; then
    echo "Another RetroArch process is already running. Stop it before starting a tracked runtime scenario." >&2
    printf '%s\n' "$matches" >&2
    exit 1
  fi
}

running_retroarch_processes() {
  ps -axo pid=,stat=,comm=,command= | awk '
    $2 !~ /^Z/ && $3 ~ /(^|\/)(RetroArch|retroarch)$/ { print }
  '
}

is_darwin() {
  [[ "$(uname -s)" == "Darwin" ]]
}

default_retroarch_bin() {
  if is_darwin; then
    local mvk141_bin="${RETROARCH_MVK141_BIN:-$REPO_ROOT/artifacts/external/RetroArch-MVK141.app/Contents/MacOS/RetroArch}"
    if [[ -x "$mvk141_bin" ]]; then
      echo "$mvk141_bin"
      return
    fi
    if [[ -x "/Applications/RetroArch.app/Contents/MacOS/RetroArch" ]]; then
      echo "/Applications/RetroArch.app/Contents/MacOS/RetroArch"
      return
    fi
  fi
  command -v retroarch || true
}

prefer_macos_hires_retroarch_bin() {
  local mode="${1:-off}"
  local retroarch_bin="${2:-}"
  local explicit="${3:-0}"
  if ! is_darwin || [[ "$mode" != "on" || "$explicit" == "1" ]]; then
    echo "$retroarch_bin"
    return
  fi

  local mvk141_bin="${RETROARCH_MVK141_BIN:-$REPO_ROOT/artifacts/external/RetroArch-MVK141.app/Contents/MacOS/RetroArch}"
  if [[ -x "$mvk141_bin" ]]; then
    echo "$mvk141_bin"
    return
  fi
  echo "$retroarch_bin"
}

default_base_config() {
  # Deterministic runs require a caller-selected config, not a desktop config.
  printf '%s\n' "${RETROARCH_BASE_CONFIG:-}"
}

apply_macos_runtime_defaults() {
  if ! is_darwin; then
    return
  fi

  local mode="${1:-off}"
  if [[ "$mode" != "on" ]]; then
    export PARALLEL_RDP_DISABLE_HIRES_SHADER="${PARALLEL_RDP_DISABLE_HIRES_SHADER:-1}"
  fi
}

# Sessions load hi-res replacements synchronously unless the caller chose a
# policy: the core's own default is async (ADR-0029), and a capture must not
# depend on how fast its loader's worker ran.
apply_hires_load_default() {
  export PARALLEL_RDP_HIRES_LOAD="${PARALLEL_RDP_HIRES_LOAD:-sync}"
}

BUNDLE_DIR=""
ROM_PATH=""
CORE_PATH=""
MODE="off"
DEFAULT_RETROARCH_BIN="$(default_retroarch_bin)"
DEFAULT_BASE_CONFIG="$(default_base_config)"
RETROARCH_BIN="${RETROARCH_BIN:-$DEFAULT_RETROARCH_BIN}"
BASE_CONFIG="${BASE_CONFIG:-$DEFAULT_BASE_CONFIG}"
RETROARCH_BIN_EXPLICIT=0
STARTUP_WAIT="${STARTUP_WAIT:-8}"
EXIT_WAIT="${EXIT_WAIT:-10}"
STEP_FRAME_ACK_TIMEOUT_SECONDS="${STEP_FRAME_ACK_TIMEOUT_SECONDS:-30}"
PENDING_CAPTURE_BASELINE=""
CORE_OPTIONS_TEMPLATE=""
EXTRA_APPEND_CONFIG=""
declare -a COMMANDS=()

while (($#)); do
  case "$1" in
    --bundle-dir)
      shift
      BUNDLE_DIR="${1:-}"
      ;;
    --rom)
      shift
      ROM_PATH="${1:-}"
      ;;
    --core)
      shift
      CORE_PATH="${1:-}"
      ;;
    --mode)
      shift
      MODE="${1:-}"
      ;;
    --retroarch-bin)
      shift
      RETROARCH_BIN="${1:-}"
      RETROARCH_BIN_EXPLICIT=1
      ;;
    --base-config)
      shift
      BASE_CONFIG="${1:-}"
      ;;
    --startup-wait)
      shift
      STARTUP_WAIT="${1:-}"
      ;;
    --core-options-template)
      shift
      CORE_OPTIONS_TEMPLATE="${1:-}"
      ;;
    --extra-append-config)
      shift
      EXTRA_APPEND_CONFIG="${1:-}"
      ;;
    --command)
      shift
      COMMANDS+=("${1:-}")
      ;;
    --print-runtime-lock)
      printf '%s\n' "$LOCK_FILE"
      exit 0
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
  shift
done

if [[ -z "$BUNDLE_DIR" || -z "$ROM_PATH" || -z "$CORE_PATH" ]]; then
  echo "--bundle-dir, --rom, and --core are required." >&2
  exit 2
fi

# RetroArch splits its one appendconfig argument on pipes; reject paths
# that would silently turn a single config into multiple inputs.
if [[ "$BUNDLE_DIR" == *'|'* || "$EXTRA_APPEND_CONFIG" == *'|'* ]]; then
  echo "Bundle and extra append config paths must not contain '|'." >&2
  exit 2
fi
if ! command -v rg >/dev/null; then
  echo "ripgrep (rg) is needed to read the frontend's replies." >&2
  exit 1
fi

RETROARCH_BIN="$(prefer_macos_hires_retroarch_bin "$MODE" "$RETROARCH_BIN" "$RETROARCH_BIN_EXPLICIT")"

if [[ ! -x "$RETROARCH_BIN" ]]; then
  echo "RetroArch binary not executable: $RETROARCH_BIN" >&2
  exit 1
fi

if [[ ! -f "$BASE_CONFIG" ]]; then
  echo "RetroArch base config not found: $BASE_CONFIG" >&2
  exit 1
fi

if [[ ! -f "$ROM_PATH" ]]; then
  echo "ROM not found: $ROM_PATH" >&2
  exit 1
fi

if [[ ! -f "$CORE_PATH" ]]; then
  echo "Core not found: $CORE_PATH" >&2
  exit 1
fi

if [[ -n "$CORE_OPTIONS_TEMPLATE" && ! -f "$CORE_OPTIONS_TEMPLATE" ]]; then
  echo "Core options template not found: $CORE_OPTIONS_TEMPLATE" >&2
  exit 1
fi

if [[ -n "$EXTRA_APPEND_CONFIG" && ! -f "$EXTRA_APPEND_CONFIG" ]]; then
  echo "Extra append config not found: $EXTRA_APPEND_CONFIG" >&2
  exit 1
fi

apply_macos_runtime_defaults "$MODE"
apply_hires_load_default

# Core options from the caller's override variables, in the order the
# runners' option profiles render them (tools/regression/option_profiles.json).
# The scale and hi-res replacement are always written: what ships picks the
# scale by device and loads installed packs, and a session must run the same
# on every host. Any other unset variable leaves the core's shipped default.
write_override_options() {
  local file="$1" hires="$2" pair key value
  local -a pairs=(
    "parallel-n64-cpucore=${PARALLEL_N64_CPUCORE_OVERRIDE:-}"
    "parallel-n64-parallel-rdp-upscaling=${PARALLEL_RDP_UPSCALING_OVERRIDE:-1x}"
    "parallel-n64-parallel-rdp-hirestex=$hires"
    "parallel-n64-parallel-rdp-hirestex-filter=${PARALLEL_RDP_HIRES_FILTER_OVERRIDE:-}"
    "parallel-n64-parallel-rdp-native-tex-rect=${PARALLEL_RDP_NATIVE_TEXRECT_OVERRIDE:-}"
    "parallel-n64-rspplugin=${PARALLEL_N64_RSPPLUGIN_OVERRIDE:-}"
    # Texture dump (ADR-0038): unset leaves the core default, off.
    "parallel-n64-parallel-rdp-hirestex-dump=${PARALLEL_RDP_HIRES_DUMP_OVERRIDE:-}"
    # Accurate timing (ADR-0026 amendment): unset leaves the core default, off.
    "parallel-n64-accurate-timing=${PARALLEL_N64_ACCURATE_TIMING_OVERRIDE:-}"
  )
  : > "$file"
  for pair in "${pairs[@]}"; do
    key="${pair%%=*}"
    value="${pair#*=}"
    if [[ -n "$value" ]]; then
      printf '%s = "%s"\n' "$key" "$value" >> "$file"
    fi
  done
}

sha256_file() {
  local path="$1"
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$path" | awk '{print $1}'
  else
    shasum -a 256 "$path" | awk '{print $1}'
  fi
}

sha256_stream() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum | awk '{print $1}'
  else
    shasum -a 256 | awk '{print $1}'
  fi
}

ROM_SHA256="$(sha256_file "$ROM_PATH")"
CORE_SHA256="$(sha256_file "$CORE_PATH")"
HIRES_CACHE_PATH="${PARALLEL_RDP_HIRES_CACHE_PATH:-}"
HIRES_CACHE_SHA256="${PARALLEL_RDP_HIRES_CACHE_SHA256:-}"
if [[ -n "$HIRES_CACHE_PATH" && -f "$HIRES_CACHE_PATH" ]]; then
  if [[ -z "$HIRES_CACHE_SHA256" ]]; then
    HIRES_CACHE_SHA256="$(sha256_file "$HIRES_CACHE_PATH")"
  fi
fi
COMMAND_SIGNATURE="$(printf '%s\n' "${COMMANDS[@]}" | sha256_stream)"

acquire_runtime_lock
fail_if_retroarch_running

mkdir -p \
  "$BUNDLE_DIR"/captures \
  "$BUNDLE_DIR"/logs \
  "$BUNDLE_DIR"/playlists/builtin \
  "$BUNDLE_DIR"/playlists/logs \
  "$BUNDLE_DIR"/records \
  "$BUNDLE_DIR"/records_config \
  "$BUNDLE_DIR"/traces \
  "$BUNDLE_DIR"/states \
  "$BUNDLE_DIR"/savefiles \
  "$BUNDLE_DIR"/system

APPEND_CONFIG="$BUNDLE_DIR/retroarch.append.cfg"
CORE_OPTIONS_FILE="$BUNDLE_DIR/core-options.opt"
FIFO_PATH="$BUNDLE_DIR/retroarch.stdin"
COMMAND_LOG="$BUNDLE_DIR/logs/retroarch.commands.log"
EXPECTED_COMMAND_LOG="$BUNDLE_DIR/retroarch.expected.commands.log"
PLANNED_COMMAND_LOG="$BUNDLE_DIR/retroarch.planned.commands.log"
ATTEMPTED_COMMAND_LOG="$BUNDLE_DIR/retroarch.attempted.commands.log"
EXECUTED_COMMAND_LOG="$BUNDLE_DIR/retroarch.executed.commands.log"
COMMAND_PROOF_LOG="$BUNDLE_DIR/retroarch.command-proofs.log"
SESSION_ENV="$BUNDLE_DIR/retroarch.session.env"
RA_LOG="$BUNDLE_DIR/logs/retroarch.log"
printf '%s\n' "${COMMANDS[@]}" > "$EXPECTED_COMMAND_LOG"
VIDEO_FULLSCREEN_DEFAULT="true"
VIDEO_WINDOWED_FULLSCREEN_DEFAULT="true"
VIDEO_WINDOW_SIZE_CONFIG_DEFAULT="false"
if is_darwin; then
  VIDEO_FULLSCREEN_DEFAULT="false"
  VIDEO_WINDOWED_FULLSCREEN_DEFAULT="false"
  VIDEO_WINDOW_SIZE_CONFIG_DEFAULT="true"
fi
VIDEO_DRIVER_VALUE="${RETROARCH_VIDEO_DRIVER_OVERRIDE:-vulkan}"
VIDEO_FULLSCREEN_VALUE="${RETROARCH_VIDEO_FULLSCREEN_OVERRIDE:-$VIDEO_FULLSCREEN_DEFAULT}"
VIDEO_WINDOWED_FULLSCREEN_VALUE="${RETROARCH_VIDEO_WINDOWED_FULLSCREEN_OVERRIDE:-$VIDEO_WINDOWED_FULLSCREEN_DEFAULT}"
VIDEO_WINDOW_SIZE_CONFIG_VALUE="${RETROARCH_VIDEO_WINDOW_SIZE_CONFIG_OVERRIDE:-$VIDEO_WINDOW_SIZE_CONFIG_DEFAULT}"
VIDEO_WINDOW_WIDTH_VALUE="${RETROARCH_VIDEO_WINDOW_WIDTH_OVERRIDE:-1920}"
VIDEO_WINDOW_HEIGHT_VALUE="${RETROARCH_VIDEO_WINDOW_HEIGHT_OVERRIDE:-1080}"

HIRES_VALUE="disabled"
if [[ "$MODE" == "on" ]]; then
  HIRES_VALUE="enabled"
fi

cat > "$APPEND_CONFIG" <<EOF
core_options_path = "$CORE_OPTIONS_FILE"
global_core_options = "true"
game_specific_options = "false"
config_save_on_exit = "true"
stdin_cmd_enable = "true"
network_cmd_enable = "false"
confirm_quit = "false"
pause_nonactive = "false"
state_slot = "0"
savestate_directory = "$BUNDLE_DIR/states"
savefile_directory = "$BUNDLE_DIR/savefiles"
screenshot_directory = "$BUNDLE_DIR/captures"
playlist_directory = "$BUNDLE_DIR/playlists"
content_favorites_path = "$BUNDLE_DIR/playlists/builtin/content_favorites.lpl"
content_history_path = "$BUNDLE_DIR/playlists/builtin/content_history.lpl"
content_image_history_path = "$BUNDLE_DIR/playlists/builtin/content_image_history.lpl"
content_music_history_path = "$BUNDLE_DIR/playlists/builtin/content_music_history.lpl"
content_video_history_path = "$BUNDLE_DIR/playlists/builtin/content_video_history.lpl"
runtime_log_directory = "$BUNDLE_DIR/playlists/logs"
system_directory = "$BUNDLE_DIR/system"
log_dir = "$BUNDLE_DIR/logs"
recording_config_directory = "$BUNDLE_DIR/records_config"
recording_output_directory = "$BUNDLE_DIR/records"
savestate_thumbnail_enable = "false"
menu_enable_widgets = "false"
notification_show_save_state = "false"
notification_show_screenshot = "false"
notification_show_screenshot_flash = "0"
video_driver = "$VIDEO_DRIVER_VALUE"
EOF

# Headless hosts (no display connector on the GPU) opt in via env. The null
# input drivers ride the same condition: with the env unset the append config
# stays byte-identical to the display-host baseline (APPEND_CONFIG_SHA256).
if [[ -n "${RETROARCH_VIDEO_CONTEXT_DRIVER:-}" ]]; then
  if [[ ! "$RETROARCH_VIDEO_CONTEXT_DRIVER" =~ ^[a-z0-9_]+$ ]]; then
    echo "Invalid RETROARCH_VIDEO_CONTEXT_DRIVER (want ^[a-z0-9_]+$): $RETROARCH_VIDEO_CONTEXT_DRIVER" >&2
    exit 1
  fi
  cat >> "$APPEND_CONFIG" <<EOF
video_context_driver = "$RETROARCH_VIDEO_CONTEXT_DRIVER"
input_driver = "null"
input_joypad_driver = "null"
EOF
fi

cat >> "$APPEND_CONFIG" <<EOF
video_fullscreen = "$VIDEO_FULLSCREEN_VALUE"
video_windowed_fullscreen = "$VIDEO_WINDOWED_FULLSCREEN_VALUE"
video_fullscreen_x = "0"
video_fullscreen_y = "0"
EOF

if [[ "$VIDEO_WINDOW_SIZE_CONFIG_VALUE" == "true" ]]; then
  cat >> "$APPEND_CONFIG" <<EOF
aspect_ratio_index = "22"
video_aspect_ratio_auto = "false"
video_force_aspect = "true"
custom_viewport_width = "1440"
custom_viewport_height = "1080"
custom_viewport_x = "240"
custom_viewport_y = "0"
video_window_custom_size_enable = "true"
video_windowed_position_width = "$VIDEO_WINDOW_WIDTH_VALUE"
video_windowed_position_height = "$VIDEO_WINDOW_HEIGHT_VALUE"
video_window_auto_width_max = "$VIDEO_WINDOW_WIDTH_VALUE"
video_window_auto_height_max = "$VIDEO_WINDOW_HEIGHT_VALUE"
EOF
fi

# Separate files are required: RetroArch keeps the first duplicate key
# within one file, while later append files override earlier files.
APPEND_CONFIG_ARGUMENT="$APPEND_CONFIG"
EXTRA_APPEND_CONFIG_SNAPSHOT="" EXTRA_APPEND_CONFIG_SHA256=""
if [[ -n "$EXTRA_APPEND_CONFIG" ]]; then
  EXTRA_APPEND_CONFIG_SNAPSHOT="$BUNDLE_DIR/retroarch.extra.append.cfg"
  cp "$EXTRA_APPEND_CONFIG" "$EXTRA_APPEND_CONFIG_SNAPSHOT"
  EXTRA_APPEND_CONFIG_SHA256="$(sha256_file "$EXTRA_APPEND_CONFIG_SNAPSHOT")"
  APPEND_CONFIG_ARGUMENT+="|$EXTRA_APPEND_CONFIG_SNAPSHOT"
fi

if [[ -n "$CORE_OPTIONS_TEMPLATE" ]]; then
  cp "$CORE_OPTIONS_TEMPLATE" "$CORE_OPTIONS_FILE"
else
  write_override_options "$CORE_OPTIONS_FILE" "$HIRES_VALUE"
fi
# RetroArch writes its effective settings back into this per-bundle copy of
# the base config on a clean exit (config_save_on_exit above); the shared base
# config is never written.
EFFECTIVE_CONFIG="$BUNDLE_DIR/retroarch.effective.cfg"
cp "$BASE_CONFIG" "$EFFECTIVE_CONFIG"

BASE_CONFIG_SHA256="$(sha256_file "$BASE_CONFIG")"
APPEND_CONFIG_SHA256="$(sha256_file "$APPEND_CONFIG")"
# RetroArch round-trips the core options file on exit (rewrites it with the
# full option set), so keep an immutable launch-time snapshot for provenance.
CORE_OPTIONS_LAUNCH_FILE="$BUNDLE_DIR/core-options.launch.opt"
cp "$CORE_OPTIONS_FILE" "$CORE_OPTIONS_LAUNCH_FILE"
CORE_OPTIONS_FILE_SHA256="$(sha256_file "$CORE_OPTIONS_LAUNCH_FILE")"

rm -f "$FIFO_PATH"
mkfifo "$FIFO_PATH"
exec 3<> "$FIFO_PATH"
RA_PID=""

cleanup() {
  local status=$?
  # An error after launch must not release the runtime lock while our child
  # still occupies the display. Only terminate the child we have not reaped.
  if [[ -n "${RA_PID:-}" ]]; then
    if kill -0 "$RA_PID" 2>/dev/null; then
      echo "[adapter] Cleanup after adapter exit: stopping owned RetroArch pid $RA_PID." >&2
      kill -TERM "$RA_PID" 2>/dev/null || true
      for _ in {1..20}; do
        kill -0 "$RA_PID" 2>/dev/null || break
        sleep 0.1
      done
      kill -KILL "$RA_PID" 2>/dev/null || true
    fi
    wait "$RA_PID" 2>/dev/null || true
    if (( status != 0 )); then
      update_bundle_runtime runtime_failed false || true
    fi
  fi
  exec 3>&- || true
  rm -f "$FIFO_PATH"
  return "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

update_bundle_runtime() {
  [[ -f "$BUNDLE_DIR/bundle.json" ]] || return 0
  python3 - "$BUNDLE_DIR/bundle.json" "$1" "${2:-}" <<'PY'
import json
from pathlib import Path
import sys

path = Path(sys.argv[1])
bundle = json.loads(path.read_text())
status = bundle['status']
status['scenario_state'] = sys.argv[2]
if sys.argv[3]:
    status['runtime_executed'] = sys.argv[3] == 'true'
path.write_text(json.dumps(bundle, indent=2) + '\n')
PY
}

log_size_bytes() {
  if [[ -f "$RA_LOG" ]]; then
    wc -c < "$RA_LOG"
  else
    echo 0
  fi
}

capture_file_count() {
  find "$BUNDLE_DIR/captures" -maxdepth 1 -type f | wc -l | tr -d ' '
}

timeout_ceiling_seconds() {
  awk -v timeout="$1" 'BEGIN {
    if (timeout == int(timeout)) {
      printf "%d\n", timeout
    } else {
      printf "%d\n", int(timeout) + 1
    }
  }'
}

wait_for_log_pattern_after() {
  local start_bytes="$1"
  local pattern="$2"
  local timeout_seconds="$3"
  local deadline
  deadline=$(( $(date +%s) + $(timeout_ceiling_seconds "$timeout_seconds") ))

  while (( $(date +%s) < deadline )); do
    # rg -q exits at the first match; through a pipe under pipefail, a tail
    # with more than a pipe buffer still to write dies of SIGPIPE and turns
    # the match into a miss, so feed rg from a process substitution.
    if [[ -f "$RA_LOG" ]] && rg -F -q -- "$pattern" < <(tail -c +"$((start_bytes + 1))" "$RA_LOG" 2>/dev/null); then
      return 0
    fi
    sleep 0.2
  done

  return 1
}

get_last_status_line_after() {
  local start_bytes="$1"
  if [[ ! -f "$RA_LOG" ]]; then
    return 1
  fi

  tail -c +"$((start_bytes + 1))" "$RA_LOG" 2>/dev/null | rg -o "GET_STATUS [^\r\n]*" | tail -n1
}

get_last_core_memory_line_after() {
  local start_bytes="$1"
  if [[ ! -f "$RA_LOG" ]]; then
    return 1
  fi

  tail -c +"$((start_bytes + 1))" "$RA_LOG" 2>/dev/null | rg -o "READ_CORE_MEMORY [^\r\n]*" | tail -n1
}

parse_core_memory_payload_to_bytes() {
  local core_memory_line="$1"
  local payload
  payload="$(printf '%s\n' "$core_memory_line" | cut -d' ' -f3-)"
  printf '%s\n' "$payload"
}

decode_u32le_from_hex_words() {
  local payload="$1"
  python3 - "$payload" <<'PY'
import sys

words = sys.argv[1].split()
if len(words) < 4:
    raise SystemExit(1)
data = bytes(int(word, 16) for word in words[:4])
print(f"0x{int.from_bytes(data, 'little'):08x}")
PY
}

send_retroarch_command() {
  local cmd="$1"
  echo "[adapter] command: $cmd"
  printf '%s\n' "$cmd" >&3
}

handle_wait_status() {
  local expected_state="$1"
  local timeout_seconds="$2"
  local expected_state_upper="${expected_state^^}"
  local deadline
  deadline=$(( $(date +%s) + $(timeout_ceiling_seconds "$timeout_seconds") ))

  while (( $(date +%s) < deadline )); do
    local start_bytes
    start_bytes="$(log_size_bytes)"
    send_retroarch_command "GET_STATUS"
    if wait_for_log_pattern_after "$start_bytes" "GET_STATUS $expected_state_upper" 2; then
      return 0
    fi
    sleep 0.2
  done

  return 1
}

handle_wait_command_ready() {
  local timeout_seconds="$1"
  local deadline
  deadline=$(( $(date +%s) + $(timeout_ceiling_seconds "$timeout_seconds") ))

  while (( $(date +%s) < deadline )); do
    local start_bytes
    start_bytes="$(log_size_bytes)"
    send_retroarch_command "PING"
    if wait_for_log_pattern_after "$start_bytes" "PING OK" 2; then
      return 0
    fi
    sleep 0.2
  done

  return 1
}

handle_wait_status_frame() {
  local expected_state="$1"
  local min_frame="$2"
  local timeout_seconds="$3"
  local expected_state_upper="${expected_state^^}"
  local deadline
  deadline=$(( $(date +%s) + $(timeout_ceiling_seconds "$timeout_seconds") ))

  while (( $(date +%s) < deadline )); do
    local start_bytes
    local status_line
    start_bytes="$(log_size_bytes)"
    send_retroarch_command "GET_STATUS"
    if wait_for_log_pattern_after "$start_bytes" "GET_STATUS " 2; then
      status_line="$(get_last_status_line_after "$start_bytes" || true)"
      if [[ "$status_line" =~ ^GET_STATUS[[:space:]]+([^[:space:]]+).*,frame=([0-9]+)$ ]]; then
        local state="${BASH_REMATCH[1]}"
        local frame="${BASH_REMATCH[2]}"
        if [[ "${state^^}" == "$expected_state_upper" ]] && (( frame >= min_frame )); then
          return 0
        fi
      fi
    fi
    sleep 0.2
  done

  return 1
}

handle_wait_new_capture() {
  local timeout_seconds="$1"
  local initial_count
  local deadline
  if [[ -n "$PENDING_CAPTURE_BASELINE" ]]; then
    initial_count="$PENDING_CAPTURE_BASELINE"
  else
    initial_count="$(capture_file_count)"
  fi
  deadline=$(( $(date +%s) + $(timeout_ceiling_seconds "$timeout_seconds") ))

  while (( $(date +%s) < deadline )); do
    local current_count
    current_count="$(capture_file_count)"
    if (( current_count > initial_count )); then
      PENDING_CAPTURE_BASELINE=""
      warn_if_black_capture
      return 0
    fi
    sleep 0.2
  done

  PENDING_CAPTURE_BASELINE=""
  return 1
}

# Uniformly-black captures are almost always tooling faults (screenshot
# before the first presented frame after a paused state load, or
# GPU-backbuffer screenshots with presentation suspended), but a black
# scene is legitimate during fades — warn and record, never fail.
warn_if_black_capture() {
  local newest rc=0
  newest="$(ls -t "$BUNDLE_DIR/captures"/*.png 2>/dev/null | head -n1)"
  [[ -n "$newest" ]] || return 0
  # The screenshot task writes asynchronously; give the file a moment to
  # finish before decoding it.
  local last_size=-1 size waited=0
  while (( waited < 50 )); do
    size="$(wc -c < "$newest" | tr -d ' ')"
    if (( size > 0 && size == last_size )); then
      break
    fi
    last_size="$size"
    sleep 0.2
    waited=$(( waited + 1 ))
  done
  python3 "$SCRIPT_DIR/png_uniform_black.py" "$newest" 2>/dev/null || rc=$?
  if (( rc == 0 )); then
    echo "[adapter] warning: capture is uniformly black: $newest" >&2
    printf '%s black capture: %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$newest" \
      >> "$BUNDLE_DIR/logs/capture.warnings.log"
  fi
}

normalize_hex_string() {
  printf '%s' "$1" | tr -d '[:space:]' | tr '[:upper:]' '[:lower:]'
}

handle_wait_core_memory_hex() {
  local address="$1"
  local nbytes="$2"
  local expected_hex="$3"
  local timeout_seconds="$4"
  local normalized_expected
  local deadline

  normalized_expected="$(normalize_hex_string "$expected_hex")"
  if [[ ${#normalized_expected} -ne $(( nbytes * 2 )) ]]; then
    echo "[adapter] WAIT_CORE_MEMORY_HEX expected ${nbytes} bytes but got ${#normalized_expected} hex chars." >&2
    return 1
  fi

  deadline=$(( $(date +%s) + $(timeout_ceiling_seconds "$timeout_seconds") ))
  while (( $(date +%s) < deadline )); do
    local start_bytes
    local core_memory_line
    local normalized_actual
    start_bytes="$(log_size_bytes)"
    send_retroarch_command "READ_CORE_MEMORY $address $nbytes"
    if wait_for_log_pattern_after "$start_bytes" "READ_CORE_MEMORY " 2; then
      core_memory_line="$(get_last_core_memory_line_after "$start_bytes" || true)"
      if [[ -n "$core_memory_line" ]]; then
        normalized_actual="$(normalize_hex_string "$(printf '%s\n' "$core_memory_line" | cut -d' ' -f3-)")"
        if [[ "$normalized_actual" == "$normalized_expected" ]]; then
          return 0
        fi
      fi
    fi
    sleep 0.2
  done

  return 1
}

update_bundle_runtime runtime_attempted

"$RETROARCH_BIN" \
  --verbose \
  --config "$EFFECTIVE_CONFIG" \
  --appendconfig "$APPEND_CONFIG_ARGUMENT" \
  -L "$CORE_PATH" \
  "$ROM_PATH" \
  <"$FIFO_PATH" >"$RA_LOG" 2>&1 &
RA_PID=$!

cat > "$SESSION_ENV" <<EOF
RETROARCH_PID=$RA_PID
RETROARCH_BIN=$RETROARCH_BIN
BASE_CONFIG=$BASE_CONFIG
EFFECTIVE_CONFIG=$EFFECTIVE_CONFIG
APPEND_CONFIG=$APPEND_CONFIG
APPEND_CONFIG_ARGUMENT=$APPEND_CONFIG_ARGUMENT
EXTRA_APPEND_CONFIG_SNAPSHOT=$EXTRA_APPEND_CONFIG_SNAPSHOT
EXTRA_APPEND_CONFIG_SHA256=$EXTRA_APPEND_CONFIG_SHA256
CORE_OPTIONS_FILE=$CORE_OPTIONS_FILE
CORE_OPTIONS_LAUNCH_FILE=$CORE_OPTIONS_LAUNCH_FILE
BASE_CONFIG_SHA256=$BASE_CONFIG_SHA256
APPEND_CONFIG_SHA256=$APPEND_CONFIG_SHA256
CORE_OPTIONS_FILE_SHA256=$CORE_OPTIONS_FILE_SHA256
VIDEO_CONTEXT_DRIVER=${RETROARCH_VIDEO_CONTEXT_DRIVER:-}
STDIN_FIFO=$FIFO_PATH
ROM_PATH=$ROM_PATH
CORE_PATH=$CORE_PATH
ROM_SHA256=$ROM_SHA256
CORE_SHA256=$CORE_SHA256
HIRES_CACHE_PATH=$HIRES_CACHE_PATH
HIRES_CACHE_SHA256=$HIRES_CACHE_SHA256
MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS=${MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS:-}
PARALLEL_RDP_DISABLE_HIRES_SHADER=${PARALLEL_RDP_DISABLE_HIRES_SHADER:-}
PARALLEL_RDP_HIRES_LOAD=$PARALLEL_RDP_HIRES_LOAD
COMMAND_SIGNATURE=$COMMAND_SIGNATURE
MODE=$MODE
STARTUP_WAIT=$STARTUP_WAIT
CORE_OPTIONS_TEMPLATE=$CORE_OPTIONS_TEMPLATE
EXTRA_APPEND_CONFIG=$EXTRA_APPEND_CONFIG
EOF

echo "[adapter] retroarch pid: $RA_PID"
echo "[adapter] log: $RA_LOG"
echo "[adapter] appendconfig: $APPEND_CONFIG"
echo "[adapter] core options: $CORE_OPTIONS_FILE"
echo "[adapter] hi-res load policy: $PARALLEL_RDP_HIRES_LOAD"
echo "[adapter] startup wait: ${STARTUP_WAIT}s"
sleep "$STARTUP_WAIT"

: > "$COMMAND_LOG"
: > "$PLANNED_COMMAND_LOG"
: > "$ATTEMPTED_COMMAND_LOG"
: > "$EXECUTED_COMMAND_LOG"
: > "$COMMAND_PROOF_LOG"
record_attempted_command() {
  local cmd="$1"
  printf '%s\n' "$cmd" >> "$COMMAND_LOG"
  printf '%s\n' "$cmd" >> "$ATTEMPTED_COMMAND_LOG"
}
record_verified_command() {
  local cmd="$1"
  local proof="${2:-ack}"
  printf '%s\n' "$cmd" >> "$EXECUTED_COMMAND_LOG"
  printf '%s\tproof=%s\n' "$cmd" "$proof" >> "$COMMAND_PROOF_LOG"
}

pending_step_frame_command=""
pending_screenshot_command=""
pending_quit_command=""

for cmd in "${COMMANDS[@]}"; do
  printf '%s\n' "$cmd" >> "$PLANNED_COMMAND_LOG"
  if [[ -n "$pending_step_frame_command" ]]; then
    if [[ ! "$cmd" =~ ^WAIT_STATUS_FRAME[[:space:]] ]]; then
      echo "[adapter] STEP_FRAME must be followed by WAIT_STATUS_FRAME proof before: $cmd" >&2
      exit 1
    fi
  fi
  if [[ -n "$pending_screenshot_command" ]]; then
    if [[ ! "$cmd" =~ ^WAIT_NEW_CAPTURE[[:space:]] ]]; then
      echo "[adapter] SCREENSHOT must be followed by WAIT_NEW_CAPTURE proof before: $cmd" >&2
      exit 1
    fi
  fi
  record_attempted_command "$cmd"
  if [[ "$cmd" =~ ^WAIT[[:space:]]+(.+)$ ]]; then
    wait_seconds="${BASH_REMATCH[1]}"
    echo "[adapter] wait: ${wait_seconds}s"
    sleep "$wait_seconds"
    record_verified_command "$cmd" "sleep-elapsed"
    continue
  fi

  if [[ "$cmd" =~ ^WAIT_COMMAND_READY[[:space:]]+([0-9]+([.][0-9]+)?)$ ]]; then
    timeout_seconds="${BASH_REMATCH[1]}"
    echo "[adapter] wait command-ready (${timeout_seconds}s)"
    if ! handle_wait_command_ready "$timeout_seconds"; then
      echo "[adapter] WAIT_COMMAND_READY failed." >&2
      exit 1
    fi
    record_verified_command "$cmd" "ping-ack"
    continue
  fi

  if [[ "$cmd" =~ ^WAIT_STATUS[[:space:]]+([^[:space:]]+)[[:space:]]+([0-9]+([.][0-9]+)?)$ ]]; then
    expected_state="${BASH_REMATCH[1]}"
    timeout_seconds="${BASH_REMATCH[2]}"
    echo "[adapter] wait status: $expected_state (${timeout_seconds}s)"
    if ! handle_wait_status "$expected_state" "$timeout_seconds"; then
      echo "[adapter] WAIT_STATUS failed: $expected_state" >&2
      exit 1
    fi
    record_verified_command "$cmd" "status-ack"
    continue
  fi

  if [[ "$cmd" =~ ^WAIT_STATUS_FRAME[[:space:]]+([^[:space:]]+)[[:space:]]+([0-9]+)[[:space:]]+([0-9]+([.][0-9]+)?)$ ]]; then
    expected_state="${BASH_REMATCH[1]}"
    min_frame="${BASH_REMATCH[2]}"
    timeout_seconds="${BASH_REMATCH[3]}"
    echo "[adapter] wait status/frame: $expected_state frame>=$min_frame (${timeout_seconds}s)"
    if ! handle_wait_status_frame "$expected_state" "$min_frame" "$timeout_seconds"; then
      echo "[adapter] WAIT_STATUS_FRAME failed: $expected_state frame>=$min_frame" >&2
      exit 1
    fi
    if [[ -n "$pending_step_frame_command" ]]; then
      record_verified_command "$pending_step_frame_command" "wait-status-frame"
      pending_step_frame_command=""
    fi
    record_verified_command "$cmd" "status-frame"
    continue
  fi

  if [[ "$cmd" =~ ^WAIT_LOG[[:space:]]+([0-9]+([.][0-9]+)?)[[:space:]]+(.+)$ ]]; then
    timeout_seconds="${BASH_REMATCH[1]}"
    pattern="${BASH_REMATCH[3]}"
    start_bytes="$(log_size_bytes)"
    echo "[adapter] wait log: ${pattern} (${timeout_seconds}s)"
    if ! wait_for_log_pattern_after "$start_bytes" "$pattern" "$timeout_seconds"; then
      echo "[adapter] WAIT_LOG failed: $pattern" >&2
      exit 1
    fi
    record_verified_command "$cmd" "log-pattern"
    continue
  fi

  if [[ "$cmd" =~ ^WAIT_NEW_CAPTURE[[:space:]]+([0-9]+([.][0-9]+)?)$ ]]; then
    timeout_seconds="${BASH_REMATCH[1]}"
    echo "[adapter] wait new capture (${timeout_seconds}s)"
    if ! handle_wait_new_capture "$timeout_seconds"; then
      echo "[adapter] WAIT_NEW_CAPTURE failed." >&2
      exit 1
    fi
    if [[ -n "$pending_screenshot_command" ]]; then
      record_verified_command "$pending_screenshot_command" "wait-new-capture"
      pending_screenshot_command=""
    fi
    record_verified_command "$cmd" "capture-created"
    continue
  fi

  if [[ "$cmd" =~ ^WAIT_CORE_MEMORY_HEX[[:space:]]+([^[:space:]]+)[[:space:]]+([0-9]+)[[:space:]]+([0-9A-Fa-f]+)[[:space:]]+([0-9]+([.][0-9]+)?)$ ]]; then
    address="${BASH_REMATCH[1]}"
    nbytes="${BASH_REMATCH[2]}"
    expected_hex="${BASH_REMATCH[3]}"
    timeout_seconds="${BASH_REMATCH[4]}"
    echo "[adapter] wait core memory: addr=$address bytes=$nbytes expected=$expected_hex (${timeout_seconds}s)"
    if ! handle_wait_core_memory_hex "$address" "$nbytes" "$expected_hex" "$timeout_seconds"; then
      echo "[adapter] WAIT_CORE_MEMORY_HEX failed: addr=$address bytes=$nbytes expected=$expected_hex" >&2
      exit 1
    fi
    record_verified_command "$cmd" "core-memory-match"
    continue
  fi

  if [[ "$cmd" =~ ^SNAPSHOT_CORE_MEMORY[[:space:]]+([A-Za-z0-9._-]+)[[:space:]]+([^[:space:]]+)[[:space:]]+([0-9]+)$ ]]; then
    label="${BASH_REMATCH[1]}"
    address="${BASH_REMATCH[2]}"
    nbytes="${BASH_REMATCH[3]}"
    trace_path="$BUNDLE_DIR/traces/${label}.core-memory.txt"
    start_bytes="$(log_size_bytes)"
    echo "[adapter] snapshot core memory: $label addr=$address bytes=$nbytes"
    send_retroarch_command "READ_CORE_MEMORY $address $nbytes"
    if ! wait_for_log_pattern_after "$start_bytes" "READ_CORE_MEMORY " 5; then
      echo "[adapter] SNAPSHOT_CORE_MEMORY acknowledgement missing." >&2
      exit 1
    fi
    core_memory_line="$(get_last_core_memory_line_after "$start_bytes" || true)"
    if [[ -z "$core_memory_line" ]]; then
      echo "[adapter] SNAPSHOT_CORE_MEMORY log line missing." >&2
      exit 1
    fi
    printf '%s\n' "$core_memory_line" > "$trace_path"
    record_verified_command "$cmd" "read-core-memory"
    continue
  fi

  if [[ "$cmd" =~ ^SNAPSHOT_CORE_POINTER_MEMORY[[:space:]]+([A-Za-z0-9._-]+)[[:space:]]+([^[:space:]]+)[[:space:]]+([0-9]+)$ ]]; then
    label="${BASH_REMATCH[1]}"
    pointer_address="${BASH_REMATCH[2]}"
    nbytes="${BASH_REMATCH[3]}"
    trace_path="$BUNDLE_DIR/traces/${label}.core-memory.txt"

    start_bytes="$(log_size_bytes)"
    echo "[adapter] snapshot core pointer memory: $label ptr_addr=$pointer_address bytes=$nbytes"
    send_retroarch_command "READ_CORE_MEMORY $pointer_address 4"
    if ! wait_for_log_pattern_after "$start_bytes" "READ_CORE_MEMORY " 5; then
      echo "[adapter] SNAPSHOT_CORE_POINTER_MEMORY pointer acknowledgement missing." >&2
      exit 1
    fi
    pointer_line="$(get_last_core_memory_line_after "$start_bytes" || true)"
    if [[ -z "$pointer_line" ]]; then
      echo "[adapter] SNAPSHOT_CORE_POINTER_MEMORY pointer log line missing." >&2
      exit 1
    fi
    resolved_address="$(decode_u32le_from_hex_words "$(parse_core_memory_payload_to_bytes "$pointer_line")" || true)"
    if [[ -z "$resolved_address" || "$resolved_address" == "0x00000000" ]]; then
      echo "[adapter] SNAPSHOT_CORE_POINTER_MEMORY resolved null/invalid pointer from $pointer_address." >&2
      exit 1
    fi

    start_bytes="$(log_size_bytes)"
    send_retroarch_command "READ_CORE_MEMORY $resolved_address $nbytes"
    if ! wait_for_log_pattern_after "$start_bytes" "READ_CORE_MEMORY " 5; then
      echo "[adapter] SNAPSHOT_CORE_POINTER_MEMORY dereference acknowledgement missing." >&2
      exit 1
    fi
    core_memory_line="$(get_last_core_memory_line_after "$start_bytes" || true)"
    if [[ -z "$core_memory_line" ]]; then
      echo "[adapter] SNAPSHOT_CORE_POINTER_MEMORY dereference log line missing." >&2
      exit 1
    fi
    printf '%s\n' "$core_memory_line" > "$trace_path"
    record_verified_command "$cmd" "read-core-pointer-memory"
    continue
  fi

  start_bytes="$(log_size_bytes)"
  if [[ "$cmd" == "SCREENSHOT" ]]; then
    PENDING_CAPTURE_BASELINE="$(capture_file_count)"
  fi
  send_retroarch_command "$cmd"

  case "$cmd" in
    GET_STATUS)
      if ! wait_for_log_pattern_after "$start_bytes" "GET_STATUS " 5; then
        echo "[adapter] GET_STATUS acknowledgement missing." >&2
        exit 1
      fi
      ;;
    PING)
      if ! wait_for_log_pattern_after "$start_bytes" "PING OK" 5; then
        echo "[adapter] PING acknowledgement missing." >&2
        exit 1
      fi
      ;;
    SET_PAUSE*)
      if ! wait_for_log_pattern_after "$start_bytes" "SET_PAUSE " 5; then
        echo "[adapter] SET_PAUSE acknowledgement missing." >&2
        exit 1
      fi
      ;;
    STEP_FRAME*)
      if ! wait_for_log_pattern_after "$start_bytes" "STEP_FRAME " "$STEP_FRAME_ACK_TIMEOUT_SECONDS"; then
        echo "[adapter] STEP_FRAME acknowledgement missing; continuing for WAIT_STATUS_FRAME verification." >&2
      fi
      pending_step_frame_command="$cmd"
      ;;
    SET_INPUT_PORT*)
      if ! wait_for_log_pattern_after "$start_bytes" "SET_INPUT_PORT " 5; then
        echo "[adapter] SET_INPUT_PORT acknowledgement missing." >&2
        exit 1
      fi
      ;;
    CLEAR_INPUT_PORT*)
      if ! wait_for_log_pattern_after "$start_bytes" "CLEAR_INPUT_PORT " 5; then
        echo "[adapter] CLEAR_INPUT_PORT acknowledgement missing." >&2
        exit 1
      fi
      ;;
    GET_INPUT_PORT*)
      if ! wait_for_log_pattern_after "$start_bytes" "GET_INPUT_PORT " 5; then
        echo "[adapter] GET_INPUT_PORT acknowledgement missing." >&2
        exit 1
      fi
      ;;
    SAVE_STATE)
      if ! wait_for_log_pattern_after "$start_bytes" "[State] Saving state" 15; then
        echo "[adapter] SAVE_STATE acknowledgement missing." >&2
        exit 1
      fi
      ;;
    WAIT_SAVE_STATE)
      if ! wait_for_log_pattern_after "$start_bytes" "WAIT_SAVE_STATE DONE" 30; then
        echo "[adapter] WAIT_SAVE_STATE acknowledgement missing." >&2
        exit 1
      fi
      ;;
    WAIT_LOAD_STATE)
      if ! wait_for_log_pattern_after "$start_bytes" "WAIT_LOAD_STATE DONE" 30; then
        echo "[adapter] WAIT_LOAD_STATE acknowledgement missing." >&2
        exit 1
      fi
      ;;
    LOAD_STATE_SLOT*|LOAD_STATE_SLOT_PAUSED*)
      if ! wait_for_log_pattern_after "$start_bytes" "[State] Loading state" 15; then
        echo "[adapter] LOAD_STATE_SLOT acknowledgement missing." >&2
        exit 1
      fi
      ;;
    SCREENSHOT|QUIT)
      if [[ "$cmd" == "SCREENSHOT" ]]; then
        pending_screenshot_command="$cmd"
      else
        pending_quit_command="$cmd"
      fi
      ;;
    *)
      echo "[adapter] Unsupported or unacknowledged command class: $cmd" >&2
      exit 1
      ;;
  esac
  if [[ "$cmd" != "SCREENSHOT" && "$cmd" != "QUIT" && ! "$cmd" == STEP_FRAME* ]]; then
    record_verified_command "$cmd" "ack"
  fi
done

if [[ -n "$pending_step_frame_command" ]]; then
  echo "[adapter] STEP_FRAME acknowledgement remained unverified at end of command stream." >&2
  exit 1
fi
if [[ -n "$pending_screenshot_command" ]]; then
  echo "[adapter] SCREENSHOT remained unverified at end of command stream." >&2
  exit 1
fi

exec 3>&-

forced_termination=0
for _ in $(seq 1 "$EXIT_WAIT"); do
  if ! kill -0 "$RA_PID" 2>/dev/null; then
    break
  fi
  sleep 1
done

if kill -0 "$RA_PID" 2>/dev/null; then
  forced_termination=1
  echo "[adapter] RetroArch did not exit after QUIT; sending SIGTERM."
  kill "$RA_PID" 2>/dev/null || true
  sleep 2
  # A wedged frontend may never act on TERM; without KILL the wait below
  # would block forever while the child keeps the display. KILL on an
  # already-exited (unreaped) child is a no-op.
  kill -KILL "$RA_PID" 2>/dev/null || true
fi

exit_status=0
if wait "$RA_PID"; then
  exit_status=0
else
  exit_status=$?
fi
RA_PID=""

cat > "$BUNDLE_DIR/retroarch.run.env" <<EOF
RUNTIME_EXECUTED=0
RETROARCH_EXIT_STATUS=$exit_status
FORCED_TERMINATION=$forced_termination
EOF

if (( forced_termination == 0 && exit_status == 0 )); then
  if [[ -n "$pending_quit_command" ]]; then
    record_verified_command "$pending_quit_command" "clean-process-exit"
  fi
  update_bundle_runtime runtime_completed true
  cat > "$BUNDLE_DIR/retroarch.run.env" <<EOF
RUNTIME_EXECUTED=1
RETROARCH_EXIT_STATUS=$exit_status
FORCED_TERMINATION=$forced_termination
EOF
else
  update_bundle_runtime runtime_failed false
fi

if (( forced_termination != 0 )); then
  exit 1
fi
exit "$exit_status"
