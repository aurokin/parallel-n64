#!/usr/bin/env bash
# Build the agent-control RetroArch the adapters drive, for a Linux host without a display: Vulkan on the
# headless_vk context (RETROARCH_VIDEO_CONTEXT_DRIVER=headless_vk), no window system, no audio.
#
#   build_retroarch_headless_linux.sh OUT_DIR
#
# Needs a C++ compiler, zlib and the Vulkan loader with their headers (zlib1g-dev, libvulkan-dev).
# Writes OUT_DIR/retroarch and OUT_DIR/base.cfg (RETROARCH_BIN and RETROARCH_BASE_CONFIG). CI keeps OUT_DIR
# in a cache named after this file, so a new commit or option below builds it again.
set -euo pipefail

COMMIT=03cfeb092df24dcc0b476c3ce9d325052f3f5af6 # aurokin/RetroArch, branch agent-control
out="$(mkdir -p "${1:?output directory}" && cd "$1" && pwd)"
src="$(mktemp -d)"
trap 'rm -rf "$src"' EXIT

git -C "$src" init -q
git -C "$src" fetch -q --depth 1 https://github.com/aurokin/RetroArch.git "$COMMIT"
git -C "$src" checkout -q FETCH_HEAD
cd "$src"
./configure --enable-vulkan --disable-vulkan_display --enable-zlib --disable-x11 --disable-wayland --disable-opengl --disable-egl \
  --disable-kms --disable-sdl --disable-sdl2 --disable-ffmpeg --disable-qt --disable-discord --disable-cheevos \
  --disable-alsa --disable-pulse --disable-jack --disable-oss --disable-udev --disable-freetype --disable-ssl
make -j"$(nproc)"
strip -o "$out/retroarch" retroarch
cat > "$out/base.cfg" <<'C'
audio_enable = "false"
audio_driver = "null"
video_vsync = "false"
C
"$out/retroarch" --features | grep -i vulkan
