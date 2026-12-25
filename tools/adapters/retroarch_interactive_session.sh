#!/usr/bin/env bash
# Interactive agent-play RetroArch session.
#
# The batch adapter (retroarch_stdin_session.sh) runs a fixed command list and
# tears down. This adapter keeps one session alive so an agent can look at a
# capture, decide the next input, and send it - the play loop the project
# needs to reach mid-game scenes.
#
# No-daemon hardening:
#   - the session holds the same runtime flock as the batch adapter, so the
#     one-emulator-at-a-time rule still holds across both adapters
#   - RetroArch runs under `timeout`, so a forgotten session kills itself
#     after --ttl-seconds (default 3600): TERM at the TTL, then KILL
#     RETROARCH_TTL_KILL_AFTER_SECONDS (default 10) later if it is wedged; a
#     grace watchdog sends QUIT shortly before the TTL so core end-of-run
#     summaries flush, and records the reason in logs/session.end-reason;
#     its pid is in session.watchdog.pid (absent when it is not started)
#   - the chain starts in its own setsid session whose leader pid (== PGID)
#     is recorded in session.pid. `timeout --foreground` keeps itself and
#     RetroArch in that group (plain `timeout` would move them into a group
#     of their own), so `stop` QUITs politely, then TERM/KILLs the one group
#     and nothing survives; `doctor --reap` signals each process's own group
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="${PN64_ROOT:-$(cd -- "$SCRIPT_DIR/../.." && pwd)}"
# The batch adapter's runtime lock: a fixed host-wide path, never under
# TMPDIR. PARALLEL_N64_RUNTIME_LOCK is for tests only; keep the basename so
# `doctor` (session_chain_pids) still finds the flock leader.
LOCK_FILE="${PARALLEL_N64_RUNTIME_LOCK:-/tmp/parallel-n64-retroarch-runtime.lock}"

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

usage() {
  cat <<'EOF'
Usage:
  retroarch_interactive_session.sh check-frontend --retroarch-bin PATH
  retroarch_interactive_session.sh start --bundle-dir D --rom R --core C [options]
  retroarch_interactive_session.sh send --bundle-dir D --command "CMD" [--ack-timeout SEC]
  retroarch_interactive_session.sh input --bundle-dir D --mask HEX [--port N] [--hold-seconds SEC | --frames N] [--analog "lx ly rx ry"]
  retroarch_interactive_session.sh screenshot --bundle-dir D [--timeout-seconds SEC]   (default 60)
  retroarch_interactive_session.sh status --bundle-dir D
  retroarch_interactive_session.sh record-start --bundle-dir D [--path FILE]
  retroarch_interactive_session.sh replay-start --bundle-dir D --path FILE
  retroarch_interactive_session.sh record-stop --bundle-dir D   (stops recording OR playback)
  retroarch_interactive_session.sh save-slot --bundle-dir D --slot N   (N in 1..9)
  retroarch_interactive_session.sh load-slot --bundle-dir D --slot N [--paused]
  retroarch_interactive_session.sh stop --bundle-dir D
  retroarch_interactive_session.sh doctor [--reap]   (find/kill leftover sessions; run BEFORE start)
  retroarch_interactive_session.sh runtime-lock      (print the host runtime lock path)

start options:
  --mode off|on                 Hi-res mode label for generated core options (default: off)
  --core-options-template PATH  Use PATH as core options (runners render it from an option
                                profile); without it only the *_OVERRIDE variables and
                                --mode on are written, so every other option ships as is
  --extra-append-config PATH    Config loaded after generated settings (snapshot copied)
  --state-source DIR            Copy DIR's contents into the bundle states dir
  --savefile-source PATH        Copy a .srm file or savefile directory into the bundle savefiles dir
  --ttl-seconds SEC             Hard session lifetime; timeout kills RetroArch (default: 3600)
  --start-paused                Start paused before the first core frame (agent frame 0);
                                step with input --frames / STEP_FRAME from a power-on start

Replay notes: record-start anchors a BSV2 replay at the CURRENT core
state (a full checkpoint is embedded before any frame token), so starting
while paused at a known frame gives an exactly-anchored TAS segment.
Agent inputs (input --frames / SET_INPUT_PORT) ARE captured.
replay-start restores the replay's anchor state and resets the frame
counter to 0; recorded inputs then drive the core (agent input overrides
are ignored until playback ends). record-stop stops either direction and
reports "STOP_REPLAY OK <frames>". Both record-start and replay-start
require at least one core frame since power-on (step 1 frame after a
--start-paused boot first): the core's savestate machinery initializes
lazily and anchor serialize/deserialize at true frame 0 is rejected.
Replays default to BUNDLE/replays/.
  --retroarch-bin PATH          RetroArch executable
  --base-config PATH            Base RetroArch config

RetroPad mask bits for input: B=0x1 Y=0x2 SELECT=0x4 START=0x8 UP=0x10
DOWN=0x20 LEFT=0x40 RIGHT=0x80 A=0x100 X=0x200 L=0x400 R=0x800
Z/L2=0x1000 R2=0x2000 L3=0x4000 R3=0x8000

Agent-play note: the game runs in REAL TIME while you think. For
deterministic play, keep the session paused and use `input --frames N`
(TAS-style: input held for exactly N stepped frames, session stays
paused). Pause with `send --command "SET_PAUSE ON"`; the command accepts
ON, OFF, or TOGGLE. `--hold-seconds` is wall-clock and only suited to
menus and title screens. Input, memory reads, screenshots, state
saves/loads and further steps are refused while a STEP_FRAME is still
running (for example after an interrupted step wait); wait for status to
report PAUSED at the target, or SET_PAUSE ON to abandon the step.

Capture note: after LOAD_STATE_SLOT_PAUSED, step at least one frame
before `screenshot` — the loaded frame has not been presented yet and
the capture comes back black. The adapter decodes each capture and
warns (without failing) when it is uniformly black.
EOF
}

sha256_file() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  else
    shasum -a 256 "$1" | awk '{print $1}'
  fi
}

log_size_bytes() {
  if [[ -f "$RA_LOG" ]]; then
    wc -c < "$RA_LOG"
  else
    echo 0
  fi
}

file_size_bytes() {
  local path="$1"
  if command -v stat >/dev/null 2>&1 && stat -c %s "$path" >/dev/null 2>&1; then
    stat -c %s "$path"
  elif command -v gstat >/dev/null 2>&1; then
    gstat -c %s "$path"
  else
    python3 - "$path" <<'PY'
import os
import sys
try:
    print(os.path.getsize(sys.argv[1]))
except OSError:
    print(0)
PY
  fi
}

newest_capture_path() {
  local captures_dir="$1"
  python3 - "$captures_dir" <<'PY'
import sys
from pathlib import Path

captures_dir = Path(sys.argv[1])
files = [p for p in captures_dir.iterdir() if p.is_file()]
if not files:
    raise SystemExit(1)
print(max(files, key=lambda p: (p.stat().st_mtime_ns, p.name)))
PY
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

start_session_leader() {
  local pid_file="$1" lock_file="$2" ttl_seconds="$3" retroarch_bin="$4"
  local base_config="$5" append_config="$6" core_path="$7" rom_path="$8"
  local fifo_path="$9" ra_log="${10}" start_paused="${11:-0}"
  local kill_after="${12}"

  # --foreground keeps `timeout` from calling setpgid(): without it, timeout
  # and RetroArch leave the leader's group and survive `stop`'s group kill.
  # In this mode the TTL signal goes to RetroArch itself, and --kill-after
  # follows up with KILL when a wedged frontend does not act on TERM.
  if command -v setsid >/dev/null 2>&1; then
    setsid bash -c '
      echo "$$" > "$1"
      EXTRA=()
      [ "${11}" = "1" ] && EXTRA+=(--start-paused)
      exec flock -n "$2" timeout --foreground --kill-after="${12}" --signal=TERM "$3" "$4" \
        --verbose --config "$5" --appendconfig "$6" "${EXTRA[@]}" -L "$7" "$8" \
        0<> "$9" >> "${10}" 2>&1
    ' _ "$pid_file" "$lock_file" "$ttl_seconds" "$retroarch_bin" \
        "$base_config" "$append_config" "$core_path" "$rom_path" \
        "$fifo_path" "$ra_log" "$start_paused" "$kill_after" &
  else
    python3 - "$pid_file" "$lock_file" "$ttl_seconds" "$retroarch_bin" \
        "$base_config" "$append_config" "$core_path" "$rom_path" \
        "$fifo_path" "$ra_log" "$start_paused" "$kill_after" <<'PY' &
import os
import sys
from pathlib import Path

(
    pid_file,
    lock_file,
    ttl_seconds,
    retroarch_bin,
    base_config,
    append_config,
    core_path,
    rom_path,
    fifo_path,
    ra_log,
    start_paused,
    kill_after,
) = sys.argv[1:]

os.setsid()
Path(pid_file).write_text(f"{os.getpid()}\n")

fifo_fd = os.open(fifo_path, os.O_RDWR)
log_fd = os.open(ra_log, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o666)
os.dup2(fifo_fd, 0)
os.dup2(log_fd, 1)
os.dup2(log_fd, 2)
for fd in (fifo_fd, log_fd):
    if fd > 2:
        os.close(fd)

argv = [
    "flock",
    "-n",
    lock_file,
    "timeout",
    "--foreground",
    f"--kill-after={kill_after}",
    "--signal=TERM",
    ttl_seconds,
    retroarch_bin,
    "--verbose",
    "--config",
    base_config,
    "--appendconfig",
    append_config,
]
if start_paused == "1":
    argv.append("--start-paused")
argv += ["-L", core_path, rom_path]
os.execvp("flock", argv)
PY
  fi
}

# Interval of the log-acknowledgement and paused-frame waits. A driver that
# sends many commands per session (the regression runner's direct transport)
# shortens it. The waits only poll: the frontend receives the same inputs and
# steps, and status queries more often.
SESSION_POLL_SECONDS="${RETROARCH_SESSION_POLL_SECONDS:-0.2}"
if ! [[ "$SESSION_POLL_SECONDS" =~ ^(0\.[0-9]*[1-9][0-9]*|[1-9][0-9]*(\.[0-9]+)?)$ ]]; then
  echo "RETROARCH_SESSION_POLL_SECONDS must be a positive number of seconds: $SESSION_POLL_SECONDS" >&2
  exit 2
fi

# Whether the log holds a literal pattern past start_bytes. rg -q exits at the
# first match; fed through a pipe under pipefail, the tail still writing
# behind it (more than a pipe buffer of later output, e.g. a chatty core)
# dies of SIGPIPE and turns the match into a miss, so tail feeds rg through a
# process substitution, whose status pipefail does not see.
log_after_contains() {
  local start_bytes="$1" pattern="$2"
  [[ -f "$RA_LOG" ]] && rg -F -q -- "$pattern" < <(tail -c +"$((start_bytes + 1))" "$RA_LOG" 2>/dev/null)
}

wait_for_log_pattern_after() {
  local start_bytes="$1" pattern="$2" timeout_seconds="$3" failure_pattern="${4:-}"
  local deadline=$(( $(date +%s) + timeout_seconds ))
  while (( $(date +%s) < deadline )); do
    if [[ -n "$failure_pattern" ]] && log_after_contains "$start_bytes" "$failure_pattern"; then
      return 2
    fi
    if log_after_contains "$start_bytes" "$pattern"; then
      return 0
    fi
    sleep "$SESSION_POLL_SECONDS"
  done
  return 1
}

send_fifo() {
  # A group probe can still see an unreaped zombie after the frontend exits,
  # or the frontend can die just after the probe. Bound both FIFO open (no
  # reader) and write (a wedged reader with a full pipe), before any ack wait.
  if ! timeout 5 bash -c 'printf "%s\n" "$1" > "$2"' _ "$1" "$FIFO_PATH"; then
    echo "Session is not running or not accepting commands: FIFO write failed or timed out after 5s ($FIFO_PATH)." >&2
    return 1
  fi
  printf '%s\n' "$1" >> "$BUNDLE_DIR/logs/interactive.commands.log"
}

session_paths() {
  FIFO_PATH="$BUNDLE_DIR/retroarch.stdin"
  RA_LOG="$BUNDLE_DIR/logs/retroarch.log"
  SESSION_ENV="$BUNDLE_DIR/retroarch.session.env"
  PID_FILE="$BUNDLE_DIR/session.pid"
  SLOT_FILE="$BUNDLE_DIR/session.state-slot"
  STEP_TARGET_FILE="$BUNDLE_DIR/session.step-target"
  WATCHDOG_PID_FILE="$BUNDLE_DIR/session.watchdog.pid"
  END_REASON_FILE="$BUNDLE_DIR/logs/session.end-reason"
}

record_end_reason() {
  printf '%s %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$1" >> "$END_REASON_FILE"
}

# Evidence-contract hardening: a TTL kill used to be a silent hard stop
# that lost the core's end-of-run summaries. This watchdog (outside the
# session's setsid chain, so it never counts as a live session process)
# asks RetroArch to QUIT shortly before the hard `timeout` kill
# and records the reason, turning the TTL into an explicit, reported
# fallback. If the QUIT doesn't land, `timeout` still sends TERM at the TTL
# and KILL after its --kill-after delay; the whole chain shares the
# recorded process group, so the watchdog's group probe sees RetroArch too.
# Its pid goes to BUNDLE/session.watchdog.pid: the explicit marker by which a
# caller that reaps the bundle's processes after stop (run_scenarios) knows
# it, whatever adapter or wrapper started the session. No file, no watchdog.
start_ttl_grace_watchdog() {
  local pgid="$1" launch_epoch="$2" ttl_seconds="$3"
  local grace="${RETROARCH_TTL_GRACE_SECONDS:-30}"
  (( ttl_seconds <= 2 * grace )) && grace=$(( ttl_seconds / 3 ))
  (( grace < 3 )) && return 0
  local fire_at=$(( launch_epoch + ttl_seconds - grace ))
  (
    while (( $(date +%s) < fire_at )); do
      sleep 5
      kill -0 -- "-$pgid" 2>/dev/null || exit 0
    done
    kill -0 -- "-$pgid" 2>/dev/null || exit 0
    record_end_reason "ttl-grace-quit: sent QUIT ${grace}s before the hard TTL kill (ttl=${ttl_seconds}s)"
    if [[ -p "$FIFO_PATH" ]]; then
      timeout 10 bash -c 'printf "QUIT\n" > "$1"' _ "$FIFO_PATH" 2>/dev/null || true
      printf 'QUIT\n' >> "$BUNDLE_DIR/logs/interactive.commands.log"
    fi
  ) </dev/null >/dev/null 2>&1 &
  printf '%s\n' "$!" > "$WATCHDOG_PID_FILE"
  disown 2>/dev/null || true
}

require_live_session() {
  session_paths
  if [[ ! -f "$PID_FILE" ]]; then
    echo "No session.pid in $BUNDLE_DIR - is the session started?" >&2
    exit 1
  fi
  PGID="$(cat "$PID_FILE")"
  if ! kill -0 -- "-$PGID" 2>/dev/null; then
    echo "Session process group $PGID is not running (TTL expired or stopped)." >&2
    exit 1
  fi
  if [[ ! -p "$FIFO_PATH" ]]; then
    echo "Session FIFO missing: $FIFO_PATH" >&2
    exit 1
  fi
}

ack_for_command() {
  # Map a verb to its log ack pattern; empty means fire-and-forget.
  case "$1" in
    PING*) echo "PING OK" ;;
    GET_STATUS*) echo "GET_STATUS " ;;
    SET_PAUSE*) echo "SET_PAUSE " ;;
    STEP_FRAME*) echo "STEP_FRAME " ;;
    SET_INPUT_PORT*) echo "SET_INPUT_PORT " ;;
    CLEAR_INPUT_PORT*) echo "CLEAR_INPUT_PORT " ;;
    GET_INPUT_PORT*) echo "GET_INPUT_PORT " ;;
    READ_CORE_MEMORY*) echo "READ_CORE_MEMORY " ;;
    LOAD_STATE_SLOT*) echo "[State] Loading state" ;;
    WAIT_SAVE_STATE*) echo "WAIT_SAVE_STATE DONE" ;;
    WAIT_LOAD_STATE*) echo "WAIT_LOAD_STATE DONE" ;;
    SAVE_STATE*) echo "[State] Saving state" ;;
    SAVE_FILES*) echo "[SRAM] Saved successfully to" ;;
    *) echo "" ;;
  esac
}

# An invalid --command prints the compiled command table before any network
# send or content initialization. Do not probe by sending a real load/barrier.
check_frontend_load_barrier() {
  python3 - "$1" <<'PYTHON'
import os
import re
import subprocess
import sys

binary = sys.argv[1]
status = "missing"
if binary and os.path.isfile(binary) and os.access(binary, os.X_OK):
    try:
        result = subprocess.run(
            [binary, "--verbose", "--command", "__N64_ADAPTER_LIST_COMMANDS__"],
            capture_output=True, text=True, timeout=5, check=False,
        )
        lines = (result.stdout + result.stderr).splitlines()
        # Require the actual NetCMD table, not incidental mentions in errors.
        table = []
        in_table = False
        for line in lines:
            match = re.fullmatch(r"(?:\[ERROR\]\s+)?\[NetCMD\]\s+(.+?)\s*", line)
            if not match:
                continue
            entry = match.group(1)
            if entry == "Valid commands:":
                in_table = True
            elif in_table:
                table.append(entry)
        required = {
            "LOAD_STATE_SLOT <slot number>",
            "LOAD_STATE_SLOT_PAUSED <slot number>",
            "WAIT_LOAD_STATE No argument",
        }
        if result.returncode == 1:
            status = "ready" if required.issubset(table) else "unsupported"
        else:
            status = "probe-error"
    except subprocess.TimeoutExpired:
        status = "timeout"
    except (OSError, UnicodeError):
        status = "probe-error"
print(f"FRONTEND_LOAD_BARRIER={status}")
if status != "ready":
    print("Frontend load barrier unavailable; use a build advertising LOAD_STATE_SLOT, "
          "LOAD_STATE_SLOT_PAUSED, and WAIT_LOAD_STATE.", file=sys.stderr)
    sys.exit(1)
PYTHON
}

cmd_check_frontend() {
  local binary=""
  while (($#)); do
    case "$1" in
      --retroarch-bin) shift; binary="${1:-}" ;;
      *) echo "Unknown check-frontend option." >&2; return 2 ;;
    esac
    shift
  done
  check_frontend_load_barrier "$binary"
}

cmd_start() {
  local DEFAULT_RETROARCH_BIN DEFAULT_BASE_CONFIG
  DEFAULT_RETROARCH_BIN="$(default_retroarch_bin)"
  DEFAULT_BASE_CONFIG="$(default_base_config)"

  local MODE="off" RETROARCH_BIN="${RETROARCH_BIN:-$DEFAULT_RETROARCH_BIN}"
  local BASE_CONFIG="${BASE_CONFIG:-$DEFAULT_BASE_CONFIG}"
  local ROM_PATH="" CORE_PATH="" CORE_OPTIONS_TEMPLATE="" EXTRA_APPEND_CONFIG=""
  local STATE_SOURCE="" SAVEFILE_SOURCE="" TTL_SECONDS=3600 RETROARCH_BIN_EXPLICIT=0
  local START_PAUSED=0

  while (($#)); do
    case "$1" in
      --bundle-dir) shift; BUNDLE_DIR="${1:-}" ;;
      --rom) shift; ROM_PATH="${1:-}" ;;
      --core) shift; CORE_PATH="${1:-}" ;;
      --mode) shift; MODE="${1:-}" ;;
      --core-options-template) shift; CORE_OPTIONS_TEMPLATE="${1:-}" ;;
      --extra-append-config) shift; EXTRA_APPEND_CONFIG="${1:-}" ;;
      --state-source) shift; STATE_SOURCE="${1:-}" ;;
      --savefile-source) shift; SAVEFILE_SOURCE="${1:-}" ;;
      --ttl-seconds) shift; TTL_SECONDS="${1:-}" ;;
      --start-paused) START_PAUSED=1 ;;
      --retroarch-bin) shift; RETROARCH_BIN="${1:-}"; RETROARCH_BIN_EXPLICIT=1 ;;
      --base-config) shift; BASE_CONFIG="${1:-}" ;;
      *) echo "Unknown start option: $1" >&2; exit 2 ;;
    esac
    shift
  done

  if [[ -z "${BUNDLE_DIR:-}" || -z "$ROM_PATH" || -z "$CORE_PATH" ]]; then
    echo "start requires --bundle-dir, --rom, and --core." >&2
    exit 2
  fi
  local TTL_KILL_AFTER="${RETROARCH_TTL_KILL_AFTER_SECONDS:-10}"
  if [[ ! "$TTL_KILL_AFTER" =~ ^[1-9][0-9]*$ ]]; then
    echo "RETROARCH_TTL_KILL_AFTER_SECONDS must be a whole number of seconds >= 1." >&2
    exit 2
  fi
  # RetroArch splits its one appendconfig argument on pipes; reject paths
  # that would silently turn a single config into multiple inputs.
  if [[ "$BUNDLE_DIR" == *'|'* || "$EXTRA_APPEND_CONFIG" == *'|'* ]]; then
    echo "Bundle and extra append config paths must not contain '|'." >&2
    exit 2
  fi
  # Without it no reply is ever found, and the start ends as a PING timeout.
  if ! command -v rg >/dev/null; then
    echo "ripgrep (rg) is needed to read the frontend's replies." >&2
    exit 1
  fi

  RETROARCH_BIN="$(prefer_macos_hires_retroarch_bin "$MODE" "$RETROARCH_BIN" "$RETROARCH_BIN_EXPLICIT")"
  if is_darwin; then
    # On macOS the RetroArch app delegate is instantiated from the bundle's
    # MainMenu nib. A bare binary (or a wrapper .app without Resources) parks
    # in NSApplicationMain forever: no delegate, no frontend init, no log
    # output — the session start then dies as an opaque 120s PING timeout
    # (forensics 2026-07-03). Require a complete bundle and fail fast.
    local BIN_BUNDLE="${RETROARCH_BIN%/Contents/MacOS/*}"
    if [[ "$BIN_BUNDLE" == "$RETROARCH_BIN" ]] \
       || ! compgen -G "$BIN_BUNDLE/Contents/Resources/*.lproj/MainMenu*.nib" >/dev/null; then
      echo "RETROARCH_BIN on macOS must be the executable inside a complete RetroArch .app bundle (needs Contents/Resources/<lang>.lproj/MainMenu*.nib); got: $RETROARCH_BIN" >&2
      exit 2
    fi
  fi
  for f in "$ROM_PATH" "$CORE_PATH" "$BASE_CONFIG"; do
    if [[ ! -f "$f" ]]; then
      echo "Not found: $f" >&2
      exit 1
    fi
  done
  if [[ -n "$CORE_OPTIONS_TEMPLATE" && ! -f "$CORE_OPTIONS_TEMPLATE" ]]; then
    echo "Core options template not found: $CORE_OPTIONS_TEMPLATE" >&2
    exit 1
  fi
  if [[ -n "$EXTRA_APPEND_CONFIG" && ! -f "$EXTRA_APPEND_CONFIG" ]]; then
    echo "Extra append config not found: $EXTRA_APPEND_CONFIG" >&2
    exit 1
  fi
  check_frontend_load_barrier "$RETROARCH_BIN" >/dev/null
  apply_macos_runtime_defaults "$MODE"
  apply_hires_load_default

  # Same singleton rule as the batch adapter.
  local matches
  matches="$(running_retroarch_processes || true)"
  if [[ -n "$matches" ]]; then
    echo "Another RetroArch process is already running:" >&2
    printf '%s\n' "$matches" >&2
    exit 1
  fi

  session_paths
  mkdir -p \
    "$BUNDLE_DIR"/captures \
    "$BUNDLE_DIR"/logs \
    "$BUNDLE_DIR"/playlists/builtin \
    "$BUNDLE_DIR"/playlists/logs \
    "$BUNDLE_DIR"/records \
    "$BUNDLE_DIR"/records_config \
    "$BUNDLE_DIR"/states \
    "$BUNDLE_DIR"/savefiles \
    "$BUNDLE_DIR"/system

  if [[ -n "$STATE_SOURCE" ]]; then
    if [[ ! -d "$STATE_SOURCE" ]]; then
      echo "State source not found: $STATE_SOURCE" >&2
      exit 1
    fi
    if [[ "$(basename "$STATE_SOURCE")" == "ParaLLEish" ]] &&
        find "$STATE_SOURCE" -maxdepth 1 -type f -name '*.state*' -print -quit | rg -q .; then
      mkdir -p "$BUNDLE_DIR/states/$(basename "$STATE_SOURCE")"
      cp -r "$STATE_SOURCE"/. "$BUNDLE_DIR/states/$(basename "$STATE_SOURCE")/"
    else
      cp -r "$STATE_SOURCE"/. "$BUNDLE_DIR/states/"
    fi
  fi
  if [[ -n "$SAVEFILE_SOURCE" ]]; then
    python3 - "$SAVEFILE_SOURCE" "$BUNDLE_DIR/savefiles" "$ROM_PATH" <<'PY'
from pathlib import Path
import sys

source, destination, rom = map(Path, sys.argv[1:])

def copy_bytes(source, target):
    # Retained inputs may be 0444; create fresh, normally writable files,
    # including when restarting a bundle with an old read-only staged copy.
    data = source.read_bytes()
    target.parent.mkdir(parents=True, exist_ok=True)
    target.unlink(missing_ok=True)
    target.write_bytes(data)

if source.is_file():
    copy_bytes(source, destination / "ParaLLEish" / f"{rom.stem}.srm")
elif source.is_dir():
    if source.name == "ParaLLEish" and any(source.glob("*.srm")):
        destination /= source.name
    for path in source.rglob("*"):
        target = destination / path.relative_to(source)
        if path.is_dir():
            target.mkdir(parents=True, exist_ok=True)
        elif path.is_file():
            copy_bytes(path, target)
else:
    raise SystemExit(f"Savefile source not found: {source}")
PY
  fi

  local APPEND_CONFIG="$BUNDLE_DIR/retroarch.append.cfg"
  local CORE_OPTIONS_FILE="$BUNDLE_DIR/core-options.opt"
  local VIDEO_FULLSCREEN_DEFAULT="true"
  local VIDEO_WINDOWED_FULLSCREEN_DEFAULT="true"
  local VIDEO_WINDOW_SIZE_CONFIG_DEFAULT="false"
  if is_darwin; then
    VIDEO_FULLSCREEN_DEFAULT="false"
    VIDEO_WINDOWED_FULLSCREEN_DEFAULT="false"
    VIDEO_WINDOW_SIZE_CONFIG_DEFAULT="true"
  fi
  local VIDEO_DRIVER_VALUE="${RETROARCH_VIDEO_DRIVER_OVERRIDE:-vulkan}"
  local VIDEO_FULLSCREEN_VALUE="${RETROARCH_VIDEO_FULLSCREEN_OVERRIDE:-$VIDEO_FULLSCREEN_DEFAULT}"
  local VIDEO_WINDOWED_FULLSCREEN_VALUE="${RETROARCH_VIDEO_WINDOWED_FULLSCREEN_OVERRIDE:-$VIDEO_WINDOWED_FULLSCREEN_DEFAULT}"
  local VIDEO_WINDOW_SIZE_CONFIG_VALUE="${RETROARCH_VIDEO_WINDOW_SIZE_CONFIG_OVERRIDE:-$VIDEO_WINDOW_SIZE_CONFIG_DEFAULT}"
  local VIDEO_WINDOW_WIDTH_VALUE="${RETROARCH_VIDEO_WINDOW_WIDTH_OVERRIDE:-1920}"
  local VIDEO_WINDOW_HEIGHT_VALUE="${RETROARCH_VIDEO_WINDOW_HEIGHT_OVERRIDE:-1080}"

  # Mirrors the batch adapter's tracked-session profile (see its README notes).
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
autosave_interval = "0"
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
  # input drivers ride the same condition: with the env unset the append
  # config stays byte-identical to the display-host baseline
  # (APPEND_CONFIG_SHA256). Mirrors retroarch_stdin_session.sh.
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
  local APPEND_CONFIG_ARGUMENT="$APPEND_CONFIG"
  local EXTRA_APPEND_CONFIG_SNAPSHOT="" EXTRA_APPEND_CONFIG_SHA256=""
  if [[ -n "$EXTRA_APPEND_CONFIG" ]]; then
    EXTRA_APPEND_CONFIG_SNAPSHOT="$BUNDLE_DIR/retroarch.extra.append.cfg"
    cp "$EXTRA_APPEND_CONFIG" "$EXTRA_APPEND_CONFIG_SNAPSHOT"
    EXTRA_APPEND_CONFIG_SHA256="$(sha256_file "$EXTRA_APPEND_CONFIG_SNAPSHOT")"
    APPEND_CONFIG_ARGUMENT+="|$EXTRA_APPEND_CONFIG_SNAPSHOT"
  fi

  if [[ -n "$CORE_OPTIONS_TEMPLATE" ]]; then
    cp "$CORE_OPTIONS_TEMPLATE" "$CORE_OPTIONS_FILE"
  else
    local HIRES_VALUE="disabled"
    [[ "$MODE" == "on" ]] && HIRES_VALUE="enabled"
    write_override_options "$CORE_OPTIONS_FILE" "$HIRES_VALUE"
  fi
  # RetroArch writes its effective settings back into this per-bundle copy of
  # the base config on a clean exit (config_save_on_exit above); the shared
  # base config is never written.
  local EFFECTIVE_CONFIG="$BUNDLE_DIR/retroarch.effective.cfg"
  cp "$BASE_CONFIG" "$EFFECTIVE_CONFIG"
  local CORE_OPTIONS_LAUNCH_FILE="$BUNDLE_DIR/core-options.launch.opt"
  cp "$CORE_OPTIONS_FILE" "$CORE_OPTIONS_LAUNCH_FILE"
  local BASE_CONFIG_SHA256 APPEND_CONFIG_SHA256 CORE_OPTIONS_FILE_SHA256
  local HIRES_CACHE_PATH HIRES_CACHE_SHA256
  BASE_CONFIG_SHA256="$(sha256_file "$BASE_CONFIG")"
  APPEND_CONFIG_SHA256="$(sha256_file "$APPEND_CONFIG")"
  CORE_OPTIONS_FILE_SHA256="$(sha256_file "$CORE_OPTIONS_LAUNCH_FILE")"
  HIRES_CACHE_PATH="${PARALLEL_RDP_HIRES_CACHE_PATH:-}"
  HIRES_CACHE_SHA256="${PARALLEL_RDP_HIRES_CACHE_SHA256:-}"
  local HIRES_PACK_LOOKUP=""
  if [[ "$MODE" == "on" ]]; then
    HIRES_PACK_LOOKUP="override"
    if [[ -z "$HIRES_CACHE_PATH" ]]; then
      # The shipped lookup: a pack the caller staged where the core searches.
      # -quit: a pack can be a folder of many thousand pictures.
      if [[ -z "$(find -L "$BUNDLE_DIR/system/parallel-n64/hires" -type f \( -iname '*.phrb' -o -iname '*.hts' \
                  -o -iname '*.htc' -o -iname '*.png' -o -iname '*.bmp' -o -iname '*.jpg' -o -iname '*.jpeg' \
                  -o -iname '*.dds' \) -print -quit 2>/dev/null)" ]]; then
        echo "--mode on requires PARALLEL_RDP_HIRES_CACHE_PATH to point at a pack," \
             "or a pack staged under the bundle's system/parallel-n64/hires." >&2
        exit 2
      fi
      HIRES_PACK_LOOKUP="system-directory"
    elif [[ ! -e "$HIRES_CACHE_PATH" ]]; then
      echo "PARALLEL_RDP_HIRES_CACHE_PATH does not exist: $HIRES_CACHE_PATH" >&2
      exit 2
    fi
  fi
  if [[ -n "$HIRES_CACHE_PATH" && -f "$HIRES_CACHE_PATH" && -z "$HIRES_CACHE_SHA256" ]]; then
    HIRES_CACHE_SHA256="$(sha256_file "$HIRES_CACHE_PATH")"
  fi

  rm -f "$FIFO_PATH" "$PID_FILE" "$STEP_TARGET_FILE" "$WATCHDOG_PID_FILE"
  mkfifo "$FIFO_PATH"
  echo 0 > "$SLOT_FILE"

  # Session leader writes its own pid (== PGID of the whole chain), holds the
  # runtime lock for the session lifetime, and dies on its own after TTL.
  local LAUNCH_EPOCH
  LAUNCH_EPOCH="$(date +%s)"
  start_session_leader "$PID_FILE" "$LOCK_FILE" "$TTL_SECONDS" "$RETROARCH_BIN" \
      "$EFFECTIVE_CONFIG" "$APPEND_CONFIG_ARGUMENT" "$CORE_PATH" "$ROM_PATH" \
      "$FIFO_PATH" "$RA_LOG" "$START_PAUSED" "$TTL_KILL_AFTER"

  local deadline=$(( $(date +%s) + 10 ))
  while [[ ! -s "$PID_FILE" ]] && (( $(date +%s) < deadline )); do
    sleep 0.1
  done
  if [[ ! -s "$PID_FILE" ]]; then
    echo "Session leader did not start." >&2
    exit 1
  fi
  local PGID
  PGID="$(cat "$PID_FILE")"

  cat > "$SESSION_ENV" <<EOF
SESSION_KIND=interactive
SESSION_PGID=$PGID
RETROARCH_BIN=$RETROARCH_BIN
BASE_CONFIG=$BASE_CONFIG
EFFECTIVE_CONFIG=$EFFECTIVE_CONFIG
APPEND_CONFIG=$APPEND_CONFIG
APPEND_CONFIG_ARGUMENT=$APPEND_CONFIG_ARGUMENT
EXTRA_APPEND_CONFIG_SNAPSHOT=$EXTRA_APPEND_CONFIG_SNAPSHOT
EXTRA_APPEND_CONFIG_SHA256=$EXTRA_APPEND_CONFIG_SHA256
EXTRA_APPEND_CONFIG=$EXTRA_APPEND_CONFIG
CORE_OPTIONS_TEMPLATE=$CORE_OPTIONS_TEMPLATE
CORE_OPTIONS_FILE=$CORE_OPTIONS_FILE
CORE_OPTIONS_LAUNCH_FILE=$CORE_OPTIONS_LAUNCH_FILE
BASE_CONFIG_SHA256=$BASE_CONFIG_SHA256
APPEND_CONFIG_SHA256=$APPEND_CONFIG_SHA256
CORE_OPTIONS_FILE_SHA256=$CORE_OPTIONS_FILE_SHA256
VIDEO_CONTEXT_DRIVER=${RETROARCH_VIDEO_CONTEXT_DRIVER:-}
STDIN_FIFO=$FIFO_PATH
ROM_PATH=$ROM_PATH
CORE_PATH=$CORE_PATH
ROM_SHA256=$(sha256_file "$ROM_PATH")
CORE_SHA256=$(sha256_file "$CORE_PATH")
HIRES_CACHE_PATH=$HIRES_CACHE_PATH
HIRES_CACHE_SHA256=$HIRES_CACHE_SHA256
HIRES_PACK_LOOKUP=$HIRES_PACK_LOOKUP
SAVEFILE_SOURCE=$SAVEFILE_SOURCE
SAVEFILE_SOURCE_SHA256=$(if [[ -n "$SAVEFILE_SOURCE" && -f "$SAVEFILE_SOURCE" ]]; then sha256_file "$SAVEFILE_SOURCE"; fi)
MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS=${MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS:-}
PARALLEL_RDP_DISABLE_HIRES_SHADER=${PARALLEL_RDP_DISABLE_HIRES_SHADER:-}
PARALLEL_RDP_HIRES_LOAD=$PARALLEL_RDP_HIRES_LOAD
MODE=$MODE
TTL_SECONDS=$TTL_SECONDS
EOF

  # Session boundary marker for trace consumers (replay verification, the
  # recordings/stitching lane): the commands log accumulates across restarts
  # in the same bundle, and a restart resets per-process state (savestate
  # slot counter), so replaying a multi-session trace as one session forks.
  # Not sent to the FIFO — this is not a frontend command.
  printf 'SESSION_START pgid=%s\n' "$PGID" \
    >> "$BUNDLE_DIR/logs/interactive.commands.log"

  local start_bytes=0
  deadline=$(( $(date +%s) + 120 ))
  while (( $(date +%s) < deadline )); do
    if ! kill -0 -- "-$PGID" 2>/dev/null; then
      echo "Session died during startup; see $RA_LOG" >&2
      exit 1
    fi
    start_bytes="$(log_size_bytes)"
    send_fifo "PING"
    if wait_for_log_pattern_after "$start_bytes" "PING OK" 2; then
      start_ttl_grace_watchdog "$PGID" "$LAUNCH_EPOCH" "$TTL_SECONDS"
      echo "[interactive] session ready: pgid=$PGID bundle=$BUNDLE_DIR ttl=${TTL_SECONDS}s"
      exit 0
    fi
    sleep 0.5
  done
  echo "Session did not answer PING within 120s." >&2
  exit 1
}

cmd_send() {
  local COMMAND="" ACK_TIMEOUT=10
  while (($#)); do
    case "$1" in
      --bundle-dir) shift; BUNDLE_DIR="${1:-}" ;;
      --command) shift; COMMAND="${1:-}" ;;
      --ack-timeout) shift; ACK_TIMEOUT="${1:-}" ;;
      *) echo "Unknown send option: $1" >&2; exit 2 ;;
    esac
    shift
  done
  if [[ -z "${BUNDLE_DIR:-}" || -z "$COMMAND" ]]; then
    echo "send requires --bundle-dir and --command." >&2
    exit 2
  fi
  require_live_session

  local ack start_bytes
  ack="$(ack_for_command "$COMMAND")"
  # STEP_FRAME acks on ACCEPTANCE, not completion (agent-control patch 0001
  # writes the reply before the frames run). A raw send therefore returns
  # while the step burst is still draining — the PAUSED/PLAYING race that
  # queued a step backlog and cost a session restart in a recorded run. Block
  # until the session re-reports PAUSED at the target frame,
  # exactly like `input --frames` already does.
  local step_frames="" step_base=""
  if [[ "$COMMAND" =~ ^STEP_FRAME[[:space:]]+([0-9]+)[[:space:]]*$ ]]; then
    step_frames="${BASH_REMATCH[1]}"
  fi
  # Serialize the send+ack unit per bundle: the ack matcher takes the LAST
  # pattern match after start_bytes, so two concurrent same-verb sends (e.g.
  # a scorer polling READ_CORE_MEMORY while the agent probes RAM) can each
  # collect the other's reply.
  acquire_send_lock "$((ACK_TIMEOUT + 15))"
  case "$COMMAND" in
    STEP_FRAME*|SET_INPUT_PORT*|CLEAR_INPUT_PORT*|READ_CORE_MEMORY*|SCREENSHOT*|SAVE_STATE*|LOAD_STATE*)
      refuse_if_step_in_flight "${COMMAND%% *}" ;;
  esac
  if [[ -n "$step_frames" ]]; then
    if ! step_base="$(current_status_frame)"; then
      echo "Could not read the current frame before STEP_FRAME." >&2
      exit 1
    fi
    record_step_target "$(( step_base + step_frames ))"
  fi
  start_bytes="$(log_size_bytes)"
  send_fifo "$COMMAND"
  if [[ -n "$ack" ]]; then
    local failure_pattern=""
    [[ "$COMMAND" == SAVE_FILES* ]] && failure_pattern="[SRAM] Failed to save SRAM"
    if wait_for_log_pattern_after "$start_bytes" "$ack" "$ACK_TIMEOUT" "$failure_pattern"; then
      :
    else
      local wait_status=$?
      if (( wait_status == 2 )); then
        local savefile
        savefile="$(tail -c +"$((start_bytes + 1))" "$RA_LOG" \
          | sed -n 's/.*\[SRAM\] Saving RAM type #[0-9]* to "\(.*\)"\..*/\1/p' | tail -n1)"
        echo "SAVE_FILES failed to save SRAM: ${savefile:-$BUNDLE_DIR/savefiles} (see $RA_LOG)" >&2
        exit 1
      fi
      echo "No ack for: $COMMAND (expected log pattern: $ack)" >&2
      exit 1
    fi
    # Ack patterns are literal log text, including brackets such as [SRAM].
    local reply
    reply="$(tail -c +"$((start_bytes + 1))" "$RA_LOG" | rg -F -- "$ack" | tail -n1 || true)"
    if [[ -n "$reply" ]]; then
      printf '%s%s\n' "$ack" "${reply#*"$ack"}"
    fi
  fi
  if [[ -n "$step_frames" ]]; then
    # 60fps plus generous slack; scales with the request instead of flat 60s.
    if ! wait_for_paused_frame "$(( step_base + step_frames ))" \
         "$(( step_frames / 60 + 30 ))"; then
      echo "STEP_FRAME $step_frames did not complete (still draining, or the session is not paused)." >&2
      exit 1
    fi
    rm -f "$STEP_TARGET_FILE"
  fi
  if [[ "$COMMAND" =~ ^SET_PAUSE[[:space:]]+ON$ ]]; then
    local pf1 pf2
    if pf1="$(current_status_frame)"; then
      sleep 0.5
      if pf2="$(current_status_frame)" && (( pf2 > pf1 )); then
        echo "[interactive] WARNING: SET_PAUSE ON acked but frame= still advancing" \
             "($pf1 -> $pf2 in 0.5s). Real time is passing despite PAUSED —" \
             "either the core is not actually frozen or frame= is the video" \
             "counter (session started without --start-paused and no savestate" \
             "loaded yet). Do not trust PAUSED; use timed input holds." >&2
      fi
    fi
  fi
}

current_status_line() {
  local start_bytes
  start_bytes="$(log_size_bytes)"
  send_fifo "GET_STATUS"
  if ! wait_for_log_pattern_after "$start_bytes" "GET_STATUS " 5; then
    return 1
  fi
  tail -c +"$((start_bytes + 1))" "$RA_LOG" | rg -o "GET_STATUS [^\r\n]*" | tail -n1
}

current_status_frame() {
  local status_line
  status_line="$(current_status_line)" || return 1
  if [[ "$status_line" =~ frame=([0-9]+)$ ]]; then
    printf '%s\n' "${BASH_REMATCH[1]}"
    return 0
  fi
  return 1
}

# Recording contract: input, memory reads, captures, state saves/loads and
# further steps must not land while a STEP_FRAME is still running frames.
# Each step records its target frame in the bundle, so the rule also holds
# across adapter invocations, including after a step wait was interrupted or
# timed out. Callers hold the bundle send lock, which a stepping invocation
# keeps until its step completes, so a target seen here belongs to a waiter
# that is gone, and FIFO order answers this GET_STATUS after that STEP_FRAME.
# The step is in flight while the frontend reports PLAYING below the target;
# it is over once the frontend paused (at the target, or because the agent
# paused it explicitly) or reached the target.
refuse_if_step_in_flight() {
  local what="$1" target status_line frame=""
  [[ -f "$STEP_TARGET_FILE" ]] || return 0
  target="$(cat "$STEP_TARGET_FILE")"
  if ! status_line="$(current_status_line)"; then
    echo "Refusing $what: a STEP_FRAME toward frame $target may still be running and GET_STATUS did not answer." >&2
    exit 1
  fi
  [[ "$status_line" =~ ,frame=([0-9]+)$ ]] && frame="${BASH_REMATCH[1]}"
  local finished=0
  if [[ "$status_line" =~ ^GET_STATUS[[:space:]]+PAUSED ]]; then
    finished=1
  elif [[ -n "$frame" && "$target" =~ ^[0-9]+$ ]] && (( frame >= target )); then
    finished=1
  fi
  if (( finished )); then
    rm -f "$STEP_TARGET_FILE"
    return 0
  fi
  echo "Refusing $what: a STEP_FRAME is still in flight (frame=${frame:-unknown}, target=$target)." \
       "Wait until status reports PAUSED at the target, or pause with SET_PAUSE ON to abandon the step." >&2
  exit 1
}

# STEP_FRAME clears the frontend's pause flag and runs N frames before pausing
# again; a second STEP_FRAME overwrites the remaining count. Record the target
# before sending so concurrent and later invocations can see the step.
record_step_target() {
  printf '%s\n' "$1" > "$STEP_TARGET_FILE"
}

# Every bundle command that the recording contract orders against a step
# serializes through one lock; flock releases on process exit.
acquire_send_lock() {
  exec 9>"$BUNDLE_DIR/logs/send.lock"
  if ! flock -w "$1" 9; then
    echo "Timed out waiting for the bundle send lock." >&2
    exit 1
  fi
}

wait_for_paused_frame() {
  local min_frame="$1" timeout_seconds="$2"
  local deadline=$(( $(date +%s) + timeout_seconds ))
  while (( $(date +%s) < deadline )); do
    local start_bytes status_line
    start_bytes="$(log_size_bytes)"
    send_fifo "GET_STATUS"
    if wait_for_log_pattern_after "$start_bytes" "GET_STATUS " 2; then
      status_line="$(tail -c +"$((start_bytes + 1))" "$RA_LOG" | rg -o "GET_STATUS [^\r\n]*" | tail -n1)"
      if [[ "$status_line" =~ ^GET_STATUS[[:space:]]+PAUSED.*,frame=([0-9]+)$ ]] && (( BASH_REMATCH[1] >= min_frame )); then
        return 0
      fi
    fi
    sleep "$SESSION_POLL_SECONDS"
  done
  return 1
}

# A failed acknowledgement or frame wait can leave the frontend's persistent
# override held. Release it on every exit, including interruption, without
# waiting indefinitely on a dead session's FIFO.
release_input_on_exit() {
  if [[ -n "${INPUT_HOLD_PID:-}" ]]; then
    kill "$INPUT_HOLD_PID" 2>/dev/null || true
    wait "$INPUT_HOLD_PID" 2>/dev/null || true
    INPUT_HOLD_PID=""
  fi
  [[ "${INPUT_MAY_BE_HELD:-0}" == 1 ]] || return 0
  local start_bytes
  start_bytes="$(log_size_bytes)"
  if timeout 5 bash -c 'printf "CLEAR_INPUT_PORT %s\n" "$1" > "$2"' \
      _ "$INPUT_RELEASE_PORT" "$FIFO_PATH"; then
    printf 'CLEAR_INPUT_PORT %s\n' "$INPUT_RELEASE_PORT" >> "$BUNDLE_DIR/logs/interactive.commands.log"
    if ! wait_for_log_pattern_after "$start_bytes" "CLEAR_INPUT_PORT " 5; then
      echo "Input release after the failed hold was not acknowledged; session input is uncertain." >&2
    fi
  else
    echo "Could not release input after the failed hold; session input is uncertain." >&2
  fi
}

cmd_input() {
  local PORT=0 MASK="" HOLD_SECONDS="" FRAMES="" ANALOG=""
  while (($#)); do
    case "$1" in
      --bundle-dir) shift; BUNDLE_DIR="${1:-}" ;;
      --port) shift; PORT="${1:-}" ;;
      --mask) shift; MASK="${1:-}" ;;
      --hold-seconds) shift; HOLD_SECONDS="${1:-}" ;;
      --frames) shift; FRAMES="${1:-}" ;;
      --analog) shift; ANALOG="${1//,/ }" ;;
      *) echo "Unknown input option: $1" >&2; exit 2 ;;
    esac
    shift
  done
  if [[ -z "${BUNDLE_DIR:-}" ]]; then
    echo "input requires --bundle-dir." >&2
    exit 2
  fi
  if [[ -z "$MASK" ]]; then
    echo "input requires --mask (use --mask 0 for analog-only movement)." >&2
    exit 2
  fi
  if [[ -n "$HOLD_SECONDS" && -n "$FRAMES" ]]; then
    echo "input takes --hold-seconds or --frames, not both." >&2
    exit 2
  fi
  [[ -z "$HOLD_SECONDS" && -z "$FRAMES" ]] && HOLD_SECONDS=0.5
  require_live_session
  # One input (set, hold or step, release) is a single unit on the bundle.
  acquire_send_lock 25
  refuse_if_step_in_flight "input"

  INPUT_RELEASE_PORT="$PORT"
  INPUT_MAY_BE_HELD=1
  trap release_input_on_exit EXIT
  trap 'exit 130' INT
  trap 'exit 143' TERM

  local set_cmd="SET_INPUT_PORT $PORT $MASK"
  [[ -n "$ANALOG" ]] && set_cmd="$set_cmd $ANALOG"
  local start_bytes
  start_bytes="$(log_size_bytes)"
  send_fifo "$set_cmd"
  if ! wait_for_log_pattern_after "$start_bytes" "SET_INPUT_PORT " 5; then
    echo "SET_INPUT_PORT not acknowledged." >&2
    exit 1
  fi

  if [[ -n "$FRAMES" ]]; then
    # TAS-style: hold the input for exactly FRAMES stepped frames. The
    # session must be paused; STEP_FRAME leaves it paused again.
    local base_frame
    if ! base_frame="$(current_status_frame)"; then
      echo "Could not read current frame for --frames input." >&2
      exit 1
    fi
    record_step_target "$(( base_frame + FRAMES ))"
    send_fifo "STEP_FRAME $FRAMES"
    if ! wait_for_paused_frame "$(( base_frame + FRAMES ))" "$(( FRAMES / 60 + 30 ))"; then
      echo "STEP_FRAME $FRAMES did not complete (is the session paused?)." >&2
      exit 1
    fi
    rm -f "$STEP_TARGET_FILE"
  else
    # Bash defers signal traps during a foreground sleep. Waiting on our own
    # child makes interruption immediate and lets exit cleanup reap it.
    sleep "$HOLD_SECONDS" &
    INPUT_HOLD_PID=$!
    local hold_status=0
    wait "$INPUT_HOLD_PID" || hold_status=$?
    INPUT_HOLD_PID=""
    (( hold_status == 0 )) || return "$hold_status"
  fi

  start_bytes="$(log_size_bytes)"
  send_fifo "CLEAR_INPUT_PORT $PORT"
  if ! wait_for_log_pattern_after "$start_bytes" "CLEAR_INPUT_PORT " 5; then
    echo "CLEAR_INPUT_PORT not acknowledged." >&2
    exit 1
  fi
  INPUT_MAY_BE_HELD=0
  trap - EXIT INT TERM
  if [[ -n "$FRAMES" ]]; then
    echo "[interactive] held mask=$MASK on port $PORT for $FRAMES stepped frames"
  else
    echo "[interactive] held mask=$MASK on port $PORT for ${HOLD_SECONDS}s"
  fi
}

# The frontend names the capture file when SCREENSHOT arrives but fills it only
# after a single-threaded PNG encode (zlib level 9). A 4x frame took 4-14 s
# on the hosts measured and longer under CPU contention, so the default wait
# leaves room well beyond that.
#
# The name carries the wall-clock time to the second, so a second SCREENSHOT
# within the same second reuses the first one's name: the file is replaced
# and no new one appears. The direct transport steps between two checkpoints
# fast enough for that, so each capture records the second it completed in
# and the next one waits for a later second before it asks.
cmd_screenshot() {
  local timeout_seconds=60
  while (($#)); do
    case "$1" in
      --bundle-dir) shift; BUNDLE_DIR="${1:-}" ;;
      --timeout-seconds) shift; timeout_seconds="${1:-}" ;;
      *) echo "Unknown screenshot option: $1" >&2; exit 2 ;;
    esac
    shift
  done
  [[ -z "${BUNDLE_DIR:-}" ]] && { echo "screenshot requires --bundle-dir." >&2; exit 2; }
  if ! [[ "$timeout_seconds" =~ ^[0-9]+$ ]] || (( timeout_seconds < 1 )); then
    echo "--timeout-seconds must be a whole number of seconds >= 1." >&2
    exit 2
  fi
  require_live_session
  acquire_send_lock 25
  refuse_if_step_in_flight "SCREENSHOT"

  local last_second_file="$BUNDLE_DIR/session.screenshot-second" last_second=""
  [[ -f "$last_second_file" ]] && last_second="$(<"$last_second_file")"
  if [[ "$last_second" =~ ^[0-9]+$ ]]; then
    while (( $(date +%s) <= last_second )); do sleep 0.05; done
  fi

  local before
  before="$(find "$BUNDLE_DIR/captures" -maxdepth 1 -type f | wc -l)"
  send_fifo "SCREENSHOT"
  local deadline=$(( $(date +%s) + timeout_seconds ))
  local newest="" last_size=-1
  while (( $(date +%s) < deadline )); do
    local now
    now="$(find "$BUNDLE_DIR/captures" -maxdepth 1 -type f | wc -l)"
    if (( now > before )); then
      newest="$(newest_capture_path "$BUNDLE_DIR/captures")"
      # The screenshot task writes asynchronously: wait until the file is
      # non-empty and its size is stable across two polls.
      local size
      size="$(file_size_bytes "$newest")"
      if (( size > 0 && size == last_size )); then
        date +%s > "$last_second_file"
        warn_if_black_capture "$newest"
        printf '%s\n' "$newest"
        return 0
      fi
      last_size="$size"
    fi
    sleep 0.2
  done
  if [[ -n "$newest" ]]; then
    echo "Capture $newest was still being written after ${timeout_seconds}s ($(file_size_bytes "$newest") bytes)." >&2
  else
    echo "No capture file appeared within ${timeout_seconds}s." >&2
  fi
  exit 1
}

# Uniformly-black captures are almost always tooling faults, not scenes:
# a screenshot before the first presented frame after
# LOAD_STATE_SLOT_PAUSED, or GPU-backbuffer screenshots while
# presentation is suspended. Warn (a black scene is legitimate during
# fades, so this must not fail) and leave a record in the bundle.
warn_if_black_capture() {
  local capture="$1" rc=0
  python3 "$SCRIPT_DIR/png_uniform_black.py" "$capture" 2>/dev/null || rc=$?
  if (( rc == 0 )); then
    echo "[interactive] warning: capture is uniformly black: $capture" >&2
    echo "  (likely no frame presented yet — step >=1 frame after a paused state load," >&2
    echo "   or set video_gpu_screenshot=false if the display/presentation is suspended)" >&2
    printf '%s black capture: %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$capture" \
      >> "$BUNDLE_DIR/logs/capture.warnings.log"
  fi
}

cmd_status() {
  while (($#)); do
    case "$1" in
      --bundle-dir) shift; BUNDLE_DIR="${1:-}" ;;
      *) echo "Unknown status option: $1" >&2; exit 2 ;;
    esac
    shift
  done
  [[ -z "${BUNDLE_DIR:-}" ]] && { echo "status requires --bundle-dir." >&2; exit 2; }
  require_live_session

  local start_bytes
  start_bytes="$(log_size_bytes)"
  send_fifo "GET_STATUS"
  if ! wait_for_log_pattern_after "$start_bytes" "GET_STATUS " 5; then
    echo "GET_STATUS not acknowledged." >&2
    exit 1
  fi
  tail -c +"$((start_bytes + 1))" "$RA_LOG" | rg -o "GET_STATUS [^\r\n]*" | tail -n1
}

cmd_record_start() {
  local REPLAY_PATH=""
  while (($#)); do
    case "$1" in
      --bundle-dir) shift; BUNDLE_DIR="${1:-}" ;;
      --path) shift; REPLAY_PATH="${1:-}" ;;
      *) echo "Unknown record-start option: $1" >&2; exit 2 ;;
    esac
    shift
  done
  [[ -z "${BUNDLE_DIR:-}" ]] && { echo "record-start requires --bundle-dir." >&2; exit 2; }
  require_live_session
  if [[ -z "$REPLAY_PATH" ]]; then
    mkdir -p "$BUNDLE_DIR/replays"
    REPLAY_PATH="$BUNDLE_DIR/replays/segment-$(date +%Y%m%d-%H%M%S).replay"
  fi

  local start_bytes
  start_bytes="$(log_size_bytes)"
  send_fifo "RECORD_REPLAY_PATH $REPLAY_PATH"
  if ! wait_for_log_pattern_after "$start_bytes" "RECORD_REPLAY_PATH OK" 5; then
    echo "RECORD_REPLAY_PATH not acknowledged (already recording/playing back, or path rejected)." >&2
    exit 1
  fi
  echo "[interactive] recording replay to $REPLAY_PATH"
}

cmd_replay_start() {
  local REPLAY_PATH=""
  while (($#)); do
    case "$1" in
      --bundle-dir) shift; BUNDLE_DIR="${1:-}" ;;
      --path) shift; REPLAY_PATH="${1:-}" ;;
      *) echo "Unknown replay-start option: $1" >&2; exit 2 ;;
    esac
    shift
  done
  if [[ -z "${BUNDLE_DIR:-}" || -z "$REPLAY_PATH" ]]; then
    echo "replay-start requires --bundle-dir and --path." >&2
    exit 2
  fi
  if [[ ! -f "$REPLAY_PATH" ]]; then
    echo "replay-start: no such replay file: $REPLAY_PATH" >&2
    exit 2
  fi
  require_live_session

  local start_bytes
  start_bytes="$(log_size_bytes)"
  send_fifo "PLAY_REPLAY_PATH $REPLAY_PATH"
  if ! wait_for_log_pattern_after "$start_bytes" "PLAY_REPLAY_PATH OK" 10; then
    echo "PLAY_REPLAY_PATH not acknowledged (already recording/playing back, no core frame run yet, or anchor restore failed)." >&2
    exit 1
  fi
  echo "[interactive] playing replay from $REPLAY_PATH (anchor restored, frame counter reset)"
}

cmd_record_stop() {
  while (($#)); do
    case "$1" in
      --bundle-dir) shift; BUNDLE_DIR="${1:-}" ;;
      *) echo "Unknown record-stop option: $1" >&2; exit 2 ;;
    esac
    shift
  done
  [[ -z "${BUNDLE_DIR:-}" ]] && { echo "record-stop requires --bundle-dir." >&2; exit 2; }
  require_live_session

  local start_bytes
  start_bytes="$(log_size_bytes)"
  send_fifo "STOP_REPLAY"
  if ! wait_for_log_pattern_after "$start_bytes" "STOP_REPLAY " 5; then
    echo "STOP_REPLAY not acknowledged." >&2
    exit 1
  fi
  tail -c +"$((start_bytes + 1))" "$RA_LOG" | rg -o "STOP_REPLAY [^\r\n]*" | tail -n1
}

cmd_save_slot() {
  local SLOT=""
  while (($#)); do
    case "$1" in
      --bundle-dir) shift; BUNDLE_DIR="${1:-}" ;;
      --slot) shift; SLOT="${1:-}" ;;
      *) echo "Unknown save-slot option: $1" >&2; exit 2 ;;
    esac
    shift
  done
  if [[ -z "${BUNDLE_DIR:-}" || ! "$SLOT" =~ ^[1-9]$ ]]; then
    echo "save-slot requires --bundle-dir and --slot 1..9." >&2
    exit 2
  fi
  require_live_session
  acquire_send_lock 25
  refuse_if_step_in_flight "save-slot"

  # STATE_SLOT_PLUS/MINUS are silent keybind events and the frontend can drop
  # one (a regression run saw a save land a slot short). Track the slot
  # locally and verify each save against the .state<N> name in the log; when
  # a save lands in another slot, restore what it overwrote and retry from
  # the slot it reached.
  local states_dir="$BUNDLE_DIR/states" backup_dir="$BUNDLE_DIR/save-slot.backup"
  local attempt current delta verb i k lo hi start_bytes actual file rel
  for attempt in 1 2 3; do
    current="$(cat "$SLOT_FILE" 2>/dev/null || echo 0)"
    delta=$(( SLOT - current ))
    verb="STATE_SLOT_PLUS"
    (( delta < 0 )) && verb="STATE_SLOT_MINUS"
    # A lost slot command leaves the cursor between the tracked slot and the
    # target, so those slots are the ones a misdirected save can overwrite.
    if (( delta < 0 )); then lo=$(( SLOT + 1 )); hi=$current; else lo=$current; hi=$(( SLOT - 1 )); fi
    rm -rf "$backup_dir"
    mkdir -p "$backup_dir" "$states_dir"
    find "$states_dir" -type f -name '*.state*' > "$backup_dir/existing"
    for (( k = lo; k <= hi; k++ )); do
      while IFS= read -r -d '' file; do
        rel="${file#"$states_dir"/}"
        mkdir -p "$backup_dir/$(dirname "$rel")"
        cp -p "$file" "$backup_dir/$rel"
      done < <(find "$states_dir" -type f -name "$(slot_state_glob "$k")" -print0)
    done
    for (( i = 0; i < ${delta#-}; i++ )); do
      send_fifo "$verb"
      sleep "0.$(( attempt * 2 - 1 ))"
    done
    # The slot cursor has moved regardless of whether the save below succeeds;
    # recording it only on success left the tracker stale after a refused save
    # and desynced every later save-slot one slot high (IL-10).
    echo "$SLOT" > "$SLOT_FILE"

    start_bytes="$(log_size_bytes)"
    send_fifo "SAVE_STATE"
    if ! wait_for_log_pattern_after "$start_bytes" "[State] Saving state" 15; then
      echo "SAVE_STATE not acknowledged." >&2
      exit 1
    fi
    send_fifo "WAIT_SAVE_STATE"
    if ! wait_for_log_pattern_after "$start_bytes" "WAIT_SAVE_STATE DONE" 30; then
      echo "WAIT_SAVE_STATE not acknowledged." >&2
      exit 1
    fi
    if ! actual="$(tail -c +"$((start_bytes + 1))" "$RA_LOG" \
        | rg -o 'Saving state .*\.state([0-9]*)[".]' -r 'slot$1' | tail -n1 | rg 'slot')"; then
      echo "Save log names no state slot; check $RA_LOG." >&2
      exit 1
    fi
    actual="${actual#slot}"
    actual="${actual:-0}"
    if (( actual == SLOT )); then
      rm -rf "$backup_dir"
      echo "[interactive] saved checkpoint slot $SLOT"
      return 0
    fi
    while IFS= read -r -d '' file; do
      rel="${file#"$states_dir"/}"
      if [[ -f "$backup_dir/$rel" ]]; then
        cp -p "$backup_dir/$rel" "$file"
      elif rg -qxF -- "$file" "$backup_dir/existing"; then
        echo "Save landed in slot $actual instead of $SLOT and overwrote $file, which had no backup." >&2
        exit 1
      else
        rm -f "$file"
      fi
    done < <(find "$states_dir" -type f -name "$(slot_state_glob "$actual")" -print0)
    echo "$actual" > "$SLOT_FILE"
    echo "[interactive] save landed in slot $actual instead of $SLOT; restored it, retrying" >&2
  done
  rm -rf "$backup_dir"
  echo "Save landed in an unexpected slot after 3 attempts; check $RA_LOG." >&2
  exit 1
}

# RetroArch names slot 0 <content>.state and slot N <content>.state<N>.
slot_state_glob() {
  if (( $1 == 0 )); then echo '*.state'; else echo "*.state$1"; fi
}

cmd_load_slot() {
  local SLOT="" PAUSED=0
  while (($#)); do
    case "$1" in
      --bundle-dir) shift; BUNDLE_DIR="${1:-}" ;;
      --slot) shift; SLOT="${1:-}" ;;
      --paused) PAUSED=1 ;;
      *) echo "Unknown load-slot option: $1" >&2; exit 2 ;;
    esac
    shift
  done
  if [[ -z "${BUNDLE_DIR:-}" || ! "$SLOT" =~ ^[0-9]$ ]]; then
    echo "load-slot requires --bundle-dir and --slot 0..9." >&2
    exit 2
  fi
  require_live_session
  acquire_send_lock 25
  refuse_if_step_in_flight "load-slot"

  # Read the recorded path as data: paths containing spaces must not be sourced
  # as shell code. Refuse an unidentifiable/old session before changing its state.
  local binary=""
  if [[ -f "$SESSION_ENV" ]]; then
    binary="$(sed -n 's/^RETROARCH_BIN=//p' "$SESSION_ENV")"
  fi
  check_frontend_load_barrier "$binary" >/dev/null

  local verb="LOAD_STATE_SLOT"
  (( PAUSED )) && verb="LOAD_STATE_SLOT_PAUSED"
  local attempt start_bytes barrier_bytes load_log
  for attempt in 1 2; do
    start_bytes="$(log_size_bytes)"
    send_fifo "$verb $SLOT"
    if ! wait_for_log_pattern_after "$start_bytes" "$verb $SLOT" 15; then
      echo "$verb acknowledgement timed out; load outcome unknown, not retried." >&2
      return 1
    fi
    barrier_bytes="$(log_size_bytes)"
    send_fifo "WAIT_LOAD_STATE"
    if ! wait_for_log_pattern_after "$barrier_bytes" "WAIT_LOAD_STATE DONE" 15; then
      echo "WAIT_LOAD_STATE DONE timed out; load outcome unknown, not retried." >&2
      return 1
    fi
    # DONE means the task drained, not that deserialization succeeded. Inspect
    # only this attempt after the barrier; an old DONE/failure cannot satisfy it.
    # The frontend's log lines and its command replies reach the log through
    # different buffers, so the load's own record can land just after DONE:
    # give it a few seconds to appear before calling the load unrecorded.
    local record_deadline=$(( $(date +%s) + 3 ))
    while :; do
      load_log="$(tail -c +"$((start_bytes + 1))" "$RA_LOG")"
      [[ "$load_log" == *"[State] Loading state"* || "$load_log" == *"[State] Failed to load state"* ]] && break
      (( $(date +%s) < record_deadline )) || break
      sleep 0.1
    done
    # A record that came after DONE may still be growing: a refusal is its last line.
    if [[ "${load_log#*WAIT_LOAD_STATE DONE}" == *"[State] Loading state"* ]]; then
      sleep 0.3
      load_log="$(tail -c +"$((start_bytes + 1))" "$RA_LOG")"
    fi
    if [[ "$load_log" == *"[State] Failed to load state"* ]]; then
      # Other frontend tasks (for example screenshots) may still be busy.
      (( attempt == 1 )) && sleep 1
      continue
    fi
    if [[ "$load_log" != *"[State] Loading state"* ]]; then
      echo "$verb completed without a state-load record; refusing to report success." >&2
      return 1
    fi
    echo "[interactive] loaded slot $SLOT"
    return 0
  done
  echo "$verb failed to load state after retry." >&2
  return 1
}

cmd_stop() {
  while (($#)); do
    case "$1" in
      --bundle-dir) shift; BUNDLE_DIR="${1:-}" ;;
      *) echo "Unknown stop option: $1" >&2; exit 2 ;;
    esac
    shift
  done
  [[ -z "${BUNDLE_DIR:-}" ]] && { echo "stop requires --bundle-dir." >&2; exit 2; }
  session_paths
  if [[ ! -f "$PID_FILE" ]]; then
    echo "No session.pid; nothing to stop." >&2
    exit 0
  fi
  local PGID
  PGID="$(cat "$PID_FILE")"

  if kill -0 -- "-$PGID" 2>/dev/null && [[ -p "$FIFO_PATH" ]]; then
    record_end_reason "stop: agent-requested stop (QUIT)"
    send_fifo "QUIT" || true
  fi
  local deadline=$(( $(date +%s) + 10 ))
  while (( $(date +%s) < deadline )); do
    if ! kill -0 -- "-$PGID" 2>/dev/null; then
      rm -f "$FIFO_PATH"
      echo "[interactive] session exited cleanly."
      return 0
    fi
    sleep 0.5
  done
  echo "[interactive] QUIT timed out; killing process group $PGID."
  record_end_reason "stop: QUIT timed out; killed process group $PGID"
  # The chain shares the leader's group; the session-id sweep also covers a
  # session launched before `timeout --foreground`, whose frontend sits in a
  # separate group of the same session.
  kill -TERM -- "-$PGID" 2>/dev/null || true
  pkill -TERM -s "$PGID" 2>/dev/null || true
  sleep 2
  if kill -0 -- "-$PGID" 2>/dev/null; then
    kill -KILL -- "-$PGID" 2>/dev/null || true
  fi
  pkill -KILL -s "$PGID" 2>/dev/null || true
  rm -f "$FIFO_PATH"
  echo "[interactive] session terminated."
}

session_chain_pids() {
  # Every process in an adapter-launched session chain carries one of these
  # on its command line: the runtime lock path (the flock leader) or the
  # "-L <core>" argument (timeout + frontend). The TTL watchdog does NOT
  # match (it carries "--core", not "-L ") — it self-exits once its session
  # dies and must not be group-killed: it may share the caller's group.
  {
    pgrep -f 'flock .*parallel-n64-retroarch-runtime\.lock' || true
    pgrep -f -- '-L .*(paralleish|parallel_n64)_libretro' || true
  } | sort -un
}

cmd_doctor() {
  # Find and (optionally) reap leftover emulator session trees. Extra
  # RetroArch processes are a recurring failure mode (wedged sessions,
  # dead drivers, TTL not yet fired) that breaks the one-session-per-host
  # rule; run this BEFORE starting a session — during a live session it
  # will (correctly) report that session too. Unmanaged RetroArch
  # processes (e.g. the GUI app without our core) are reported, never
  # killed. Exit 0 = host clean (after reaping if requested), 1 = sessions
  # present (or reap incomplete).
  local reap=0
  while (($#)); do
    case "$1" in
      --reap) reap=1 ;;
      *) echo "Unknown doctor option: $1" >&2; exit 2 ;;
    esac
    shift
  done

  local own_pgid pid pgid
  own_pgid="$(ps -o pgid= -p $$ | tr -d ' ')"

  local found=0 pgids=""
  for pid in $(session_chain_pids); do
    pgid="$(ps -o pgid= -p "$pid" 2>/dev/null | tr -d ' ')"
    [[ -z "$pgid" || "$pgid" == "$own_pgid" ]] && continue
    found=1
    echo "SESSION pid=$pid pgid=$pgid cmd=$(ps -o args= -p "$pid" 2>/dev/null | cut -c1-160)"
    case " $pgids " in *" $pgid "*) ;; *) pgids="$pgids $pgid" ;; esac
  done

  local session_pids
  session_pids=" $(session_chain_pids | tr '\n' ' ') "
  for pid in $(pgrep -x RetroArch 2>/dev/null || true); do
    [[ "$session_pids" == *" $pid "* ]] && continue
    echo "UNMANAGED pid=$pid cmd=$(ps -o args= -p "$pid" 2>/dev/null | cut -c1-160)"
  done

  if (( ! found )); then
    echo "DOCTOR clean"
    return 0
  fi
  if (( ! reap )); then
    echo "DOCTOR sessions-found (use --reap to kill)"
    return 1
  fi
  for pgid in $pgids; do
    echo "REAP pgid=$pgid (TERM)"
    kill -TERM -- "-$pgid" 2>/dev/null || true
  done
  sleep 3
  for pgid in $pgids; do
    if kill -0 -- "-$pgid" 2>/dev/null; then
      echo "REAP pgid=$pgid (KILL)"
      kill -KILL -- "-$pgid" 2>/dev/null || true
    fi
  done
  sleep 1
  local remaining=0
  for pid in $(session_chain_pids); do
    pgid="$(ps -o pgid= -p "$pid" 2>/dev/null | tr -d ' ')"
    [[ -z "$pgid" || "$pgid" == "$own_pgid" ]] && continue
    remaining=1
    echo "REMAINS pid=$pid pgid=$pgid"
  done
  if (( remaining )); then
    echo "DOCTOR reap-incomplete"
    return 1
  fi
  echo "DOCTOR clean (reaped)"
  return 0
}

SUBCOMMAND="${1:-}"
shift || true
case "$SUBCOMMAND" in
  check-frontend) cmd_check_frontend "$@" ;;
  start) cmd_start "$@" ;;
  send) cmd_send "$@" ;;
  input) cmd_input "$@" ;;
  screenshot) cmd_screenshot "$@" ;;
  status) cmd_status "$@" ;;
  record-start) cmd_record_start "$@" ;;
  replay-start) cmd_replay_start "$@" ;;
  record-stop) cmd_record_stop "$@" ;;
  save-slot) cmd_save_slot "$@" ;;
  load-slot) cmd_load_slot "$@" ;;
  stop) cmd_stop "$@" ;;
  doctor) cmd_doctor "$@" ;;
  runtime-lock) printf '%s\n' "$LOCK_FILE" ;;
  -h|--help|"") usage; [[ "$SUBCOMMAND" == "" ]] && exit 2 || exit 0 ;;
  *) echo "Unknown subcommand: $SUBCOMMAND" >&2; usage >&2; exit 2 ;;
esac
