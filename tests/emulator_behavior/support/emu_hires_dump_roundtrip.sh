#!/usr/bin/env bash
# Dump, edit, convert, reload (ADR-0038). $1 is emu_unit_hires_dump_lavapipe_test.
# The renderer dumps a texture on lavapipe; this script checks the PNG holds the
# native texels, paints its blue channel as an author would, converts the dump
# directory with tools/hts2phrb.py and checks the package keys it as the dump
# was named; the test binary then loads that package and must draw the edit.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
BIN="$1"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/emu-hires-dump-roundtrip-XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

set +e
"$BIN" dump "$TMP_DIR/system" | tee "$TMP_DIR/dump.log"
status=${PIPESTATUS[0]}
set -e
[ "$status" -eq 77 ] && exit 77
[ "$status" -eq 0 ] || exit "$status"

DUMPED="$(sed -n 's/^DUMPED //p' "$TMP_DIR/dump.log")"
[ -f "$DUMPED" ] || { echo "FAIL: no dumped file reported" >&2; exit 1; }
DUMP_DIR="$(dirname "$DUMPED")"

python3 - "$DUMPED" <<'PY'
import sys
from PIL import Image

path = sys.argv[1]
with Image.open(path) as image:
    if image.format != "PNG" or image.mode != "RGBA" or image.size != (32, 32):
        raise SystemExit(f"FAIL: unexpected dump image {image.format} {image.mode} {image.size}")
    pixels = image.load()
    expand5 = lambda c: (c << 3) | (c >> 2)
    for t in range(32):
        for s in range(32):
            if pixels[s, t] != (expand5(s), expand5(t), expand5(16), 255):
                raise SystemExit(f"FAIL: dumped texel ({s}, {t}) is {pixels[s, t]}")
    edited = image.copy()
edited_pixels = edited.load()
for t in range(32):
    for s in range(32):
        r, g, _, a = edited_pixels[s, t]
        edited_pixels[s, t] = (r, g, 0x42, a)
edited.save(path)
print("dumped PNG holds the native texels; blue painted to 0x42")
PY

python3 "$ROOT_DIR/tools/hts2phrb.py" --cache "$DUMP_DIR" --output-dir "$TMP_DIR/out" \
  --stdout-format json --loose-png-workers 1 > "$TMP_DIR/hts2phrb.json"

python3 - "$ROOT_DIR" "$TMP_DIR/out/package.phrb" "$(basename "$DUMPED")" <<'PY'
import json
import subprocess
import sys
from pathlib import Path

root, package, name = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
inspected = json.loads(subprocess.run(
    [sys.executable, str(root / "tools/hires_pack_inspect_binary_package.py"), "--package", package],
    capture_output=True, text=True, check=True).stdout)
candidates = [c for record in inspected["records"] for c in record["asset_candidates"]]
# DUMPTEST#<TEXCRC>#<fmt>#<siz>_all.png
_, crc, fmt, siz = name[:-len("_all.png")].split("#")
expected = (f"{int(crc, 16):016x}", int(fmt, 16) | (int(siz, 16) << 8))
found = [(c["legacy_checksum64"], c["legacy_formatsize"]) for c in candidates]
if found != [expected]:
    raise SystemExit(f"FAIL: package keys {found}, expected [{expected}] from {name}")
print(f"converted package keys the dump as named: {expected}")
PY

"$BIN" load "$TMP_DIR/out/package.phrb" "$TMP_DIR/second-dump"
if [ -e "$TMP_DIR/second-dump" ]; then
  echo "FAIL: dumping with the pack attached created files" >&2
  exit 1
fi
echo "emu_hires_dump_roundtrip: PASS"
