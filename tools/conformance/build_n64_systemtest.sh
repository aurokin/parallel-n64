#!/usr/bin/env bash
# Build the pinned n64-systemtest ROM (thelemmy/nemu64-test) and stage it as
# <dest>/<suite>/<path> for run_test_roms.py. By default this is the base build,
# test_roms.json's systemtest.base; --variant selects other manifest entries,
# whose `build_features` replace the default feature set (for example the
# timing, cycle and cop0hazard test levels, which the base build leaves out).
#
# The upstream project publishes no release binaries, so the ROM is built from
# the pinned commit with the pinned toolchain. Source paths embedded in panic
# messages are remapped to fixed prefixes, which makes the output independent
# of the checkout, cargo home and toolchain locations; the result must match
# the sha256 recorded in test_roms.json.
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "$SCRIPT_DIR/../.." && pwd)"
MANIFEST="$SCRIPT_DIR/test_roms.json"
SOURCE_URL="https://github.com/thelemmy/nemu64-test.git"
COMMIT="9a8b9f7d94ee2f6f57d7feed70c98c22cdc30e6c"
TOOLCHAIN="nightly-2026-07-16"
NUST64_VERSION="0.4.1"

DEST="$REPO_ROOT/assets/conformance-roms"
WORK=""
INSTALL_TOOLCHAIN=0
VARIANTS=()

usage() {
  cat <<EOF
Usage: $(basename "$0") [--variant ID]... [--dest DIR] [--work DIR] [--install-toolchain]

  --variant ID          test_roms.json entry to build (default: systemtest.base);
                        repeat for several
  --dest DIR            staging directory (default: assets/conformance-roms)
  --work DIR            build directory to keep (default: a temporary directory, removed afterwards)
  --install-toolchain   install Rust $TOOLCHAIN (minimal profile + rust-src, about 700 MB)
                        and stable if missing
EOF
}

while (($#)); do
  case "$1" in
    --variant) VARIANTS+=("$2"); shift 2 ;;
    --dest) DEST="$2"; shift 2 ;;
    --work) WORK="$2"; shift 2 ;;
    --install-toolchain) INSTALL_TOOLCHAIN=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

for tool in git rustup cargo python3 sha256sum; do
  command -v "$tool" >/dev/null || { echo "build_n64_systemtest: $tool is required." >&2; exit 1; }
done

((${#VARIANTS[@]})) || VARIANTS=(systemtest.base)

# One line per variant: id, staged path relative to --dest, sha256, and the
# comma-separated cargo features ("-" for the crate's default features).
PLAN="$(python3 - "$MANIFEST" "${VARIANTS[@]}" <<'PY'
import json, sys
manifest = json.load(open(sys.argv[1]))
tests = {t["id"]: t for t in manifest["tests"]}
for variant in sys.argv[2:]:
    test = tests.get(variant)
    if test is None or manifest["suites"][test["suite"]]["fetch"].get("kind") != "build":
        sys.exit(f"build_n64_systemtest: {variant} is not a built systemtest entry in {sys.argv[1]}")
    print(variant, f"{test['suite']}/{test['path']}", test["sha256"], ",".join(test.get("build_features", [])) or "-")
PY
)"

# The ROM builds with the pinned nightly; nust64 (which bundles the IPL3) needs
# a stable toolchain, as in the upstream CI.
for toolchain in "$TOOLCHAIN" stable; do
  if ! rustup run "$toolchain" rustc --version >/dev/null 2>&1; then
    install=(rustup toolchain install "$toolchain" --profile minimal)
    [[ "$toolchain" == "$TOOLCHAIN" ]] && install+=(--component rust-src)
    if ((INSTALL_TOOLCHAIN)); then
      "${install[@]}"
    else
      echo "build_n64_systemtest: Rust $toolchain is not installed. Install it with" >&2
      echo "  ${install[*]}" >&2
      echo "or rerun with --install-toolchain." >&2
      exit 1
    fi
  fi
done

if [[ -z "$WORK" ]]; then
  WORK="$(mktemp -d)"
  trap 'rm -rf "$WORK"' EXIT
fi
mkdir -p "$WORK"
# The build below runs from inside the source tree; keep every derived path absolute.
WORK="$(cd -- "$WORK" && pwd)"

if [[ ! -x "$WORK/nust64/bin/nust64" ]]; then
  cargo +stable install nust64 --version "$NUST64_VERSION" --locked --root "$WORK/nust64"
fi

SOURCE="$WORK/nemu64-test"
if [[ ! -d "$SOURCE/.git" ]]; then
  git init -q "$SOURCE"
  git -C "$SOURCE" fetch -q --depth 1 "$SOURCE_URL" "$COMMIT"
fi
git -C "$SOURCE" checkout -q --detach "$COMMIT"

SYSROOT="$(rustup run "$TOOLCHAIN" rustc --print sysroot)"
CARGO_HOME_DIR="${CARGO_HOME:-$HOME/.cargo}"
ROM="$WORK/target/mips-nintendo64-none/release/n64-systemtest.z64"
status=0
while read -r variant staged expected features; do
  feature_args=()
  [[ "$features" == "-" ]] || feature_args=(--no-default-features --features "$features")
  rm -f "$ROM"
  (
    cd "$SOURCE"
    PATH="$WORK/nust64/bin:$PATH" \
    CARGO_TARGET_DIR="$WORK/target" \
    RUSTFLAGS="-Clinker-plugin-lto -D warnings --remap-path-prefix=$SYSROOT=/rust-sysroot --remap-path-prefix=$CARGO_HOME_DIR=/cargo-home --remap-path-prefix=$SOURCE=/nemu64-test" \
      cargo "+$TOOLCHAIN" run --release "${feature_args[@]}"
  )
  ACTUAL="$(sha256sum "$ROM" | cut -d' ' -f1)"
  if [[ "$ACTUAL" != "$expected" ]]; then
    echo "build_n64_systemtest: $variant built with sha256 $ACTUAL; the manifest pins $expected." >&2
    status=1
    continue
  fi
  mkdir -p "$(dirname "$DEST/$staged")"
  cp "$ROM" "$DEST/$staged"
  echo "build_n64_systemtest: staged $DEST/$staged ($ACTUAL)"
done <<< "$PLAN"
exit "$status"
