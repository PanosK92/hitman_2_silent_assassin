#!/usr/bin/env bash
# Builds the static, patched SDL 3.4.18 of the Linux version into .local/SDL3-3.4.18-linux.
set -euo pipefail
source=$(cd "$(dirname "$0")/.." && pwd)
work="$source/.local/sdl-linux"
out="$source/.local/SDL3-3.4.18-linux"
rm -rf "$work"
mkdir -p "$work"
curl -fsSL -o "$work/sdl.zip" https://github.com/libsdl-org/SDL/archive/refs/tags/release-3.4.18.zip
python3 -m zipfile -e "$work/sdl.zip" "$work"
sdl="$work/SDL-release-3.4.18"
python3 "$source/tools/patch_sdl.py" "$sdl"
cmake -S "$sdl" -B "$work/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$out" \
    -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TESTS=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_VULKAN=ON -DSDL_HIDAPI_LIBUSB=OFF
cmake --build "$work/build" --parallel
cmake --install "$work/build"
cp "$sdl/LICENSE.txt" "$out/LICENSE.txt"
rm -rf "$work"
