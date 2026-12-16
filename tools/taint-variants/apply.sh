#!/usr/bin/env bash
# Turns a clean checkout into a taint variant (ADR-0037 section 2). A variant is a diagnostic build that writes
# provenance masks. It never ships, never serves a reference capture and is never a landing candidate.
#
#   apply.sh VARIANT            apply VARIANT.patch to the working tree and index, then regenerate the shader bank
#   apply.sh --commit VARIANT   the same, then commit the result (on a branch that never lands)
#   apply.sh --check VARIANT    only check that VARIANT.patch applies to this tree; change nothing
#
# A patch, not a build option: the shipping build never reads this directory, so its sources and shader bank are the
# same whether or not the variant's sources are in the tree. --check is a test: it fails when the tree has moved and
# the patch needs refreshing. It exits 77 (skipped) where git is missing and in the variant's own tree.
#
# The bank is regenerated with tools/regen-parallel-rdp-shaders.sh --force. That needs the pinned shader toolchain:
# SLANGMOSH and GRANITE_DEFAULT_ASSET_DIRECTORY, see tools/parallel-rdp-toolchain-patches/README.md. Another
# toolchain emits a different bank, and the variant then is not the one the masks were validated with.
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd -- "$SCRIPT_DIR/../.." && pwd)"
BANK=mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/shaders/slangmosh.hpp

usage() {
  sed -n '2,8p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
  echo "Variants: $(cd "$SCRIPT_DIR" && ls -- *.patch 2>/dev/null | sed 's/\.patch$//' | tr '\n' ' ')"
}

mode=apply
case "${1:-}" in
  --check) mode=check; shift ;;
  --commit) mode=commit; shift ;;
  -h|--help) usage; exit 0 ;;
esac
if (($# != 1)); then
  usage >&2
  exit 2
fi
variant=$1
patch="$SCRIPT_DIR/$variant.patch"
if [[ ! -f "$patch" ]]; then
  echo "apply.sh: no variant '$variant' ($patch missing)" >&2
  exit 2
fi

if [[ $mode == check ]]; then
  command -v git > /dev/null 2>&1 || { echo "apply.sh: git not found: skipped"; exit 77; }
  # Against the working tree, outside any repository too. In the variant's own tree there is nothing to check.
  if (cd "$REPO_DIR" && git apply --reverse --check -- "$patch") > /dev/null 2>&1; then
    echo "apply.sh: this tree already is the $variant variant: skipped"
    exit 77
  fi
  if ! (cd "$REPO_DIR" && git apply --check -- "$patch"); then
    echo "apply.sh: $variant.patch no longer applies to this tree; refresh it from the variant branch" >&2
    exit 1
  fi
  echo "apply.sh: $variant.patch applies"
  exit 0
fi

cd "$REPO_DIR"
git rev-parse --is-inside-work-tree > /dev/null 2>&1 || { echo "apply.sh: $REPO_DIR is not a git checkout" >&2; exit 1; }
if [[ -n "$(git status --porcelain)" ]]; then
  echo "apply.sh: the checkout has local changes; start from a clean commit" >&2
  exit 1
fi
base=$(git rev-parse HEAD)
git apply --index -- "$patch"
tools/regen-parallel-rdp-shaders.sh --force
git add -- "$BANK"
echo "apply.sh: $variant variant applied on $base; shader bank regenerated"

if [[ $mode == commit ]]; then
  git commit -q -m "diag: $variant taint variant from tools/taint-variants (never lands)" \
    -m "Applied tools/taint-variants/$variant.patch on $base and regenerated the shader bank."
  echo "apply.sh: committed $(git rev-parse HEAD)"
fi
