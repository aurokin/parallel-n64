#!/usr/bin/env bash
# Build the release core of one platform in this checkout, with the options a release ships.
# The release workflow and CI both call it, so what CI builds is what a release contains.
set -euo pipefail

cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.."
jobs="${JOBS:-$(nproc)}"

case "${1:-}" in
  linux-x86_64|linux-aarch64)
    want="${1#linux-}"
    [[ "$(uname -m)" == "$want" ]] || { echo "build.sh: $1 needs an $want host" >&2; exit 2; }
    make -j"$jobs"
    ;;
  windows-x86_64)
    # The posix-threads flavour: the core uses std::thread and std::mutex.
    make -j"$jobs" platform=win64 ARCH=x86_64 \
      CC=x86_64-w64-mingw32-gcc-posix CXX=x86_64-w64-mingw32-g++-posix
    ;;
  *)
    echo "usage: build.sh linux-x86_64|linux-aarch64|windows-x86_64" >&2
    exit 2
    ;;
esac
