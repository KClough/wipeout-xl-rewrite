#!/bin/sh
# Cross-builds WipeoutXL for the Anbernic RG DS Plus (aarch64, BananaOS, GLES 3, KMSDRM) in an arm64 container.
# Output: rgds/out/wipeoutxl, and in rgds/out/ports/ everything that goes in roms/ports/ on the card
set -e
cd "$(dirname "$0")/.."
docker build --platform linux/arm64 -t wipeoutxl-rgds rgds/docker
mkdir -p rgds/out
docker run --rm --platform linux/arm64 -v "$PWD:/src" wipeoutxl-rgds sh -c '
  set -e
  cmake -S /src -B /src/build/rgds -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DWIPEOUT_GLES=ON -DWIPEOUT_BUILD_SDL=ON -DWIPEOUT_BUILD_LIBARCHIVE=ON -DWIPEOUT_FAST_JPEG=OFF \
    -DSDL_X11=OFF -DSDL_WAYLAND=OFF -DSDL_OPENGL=OFF -DSDL_VULKAN=OFF -DSDL_PIPEWIRE=OFF -DSDL_PULSEAUDIO=OFF \
    -DSDL_JACK=OFF -DSDL_SNDIO=OFF -DSDL_KMSDRM=ON -DSDL_OPENGLES=ON -DSDL_ALSA=ON -DSDL_UNIX_CONSOLE_BUILD=ON \
    -DCMAKE_C_FLAGS="-mcpu=cortex-a55" -DCMAKE_CXX_FLAGS="-mcpu=cortex-a55"
  ninja -C /src/build/rgds wipeoutxl
  cp /src/build/rgds/wipeoutxl /src/rgds/out/
'
mkdir -p rgds/out/ports/wipeoutxl/disc
cp "rgds/Wipeout XL.sh" "rgds/Wipeout XL 60fps.sh" rgds/out/ports/
cp rgds/out/wipeoutxl rgds/gamecontrollerdb.txt rgds/out/ports/wipeoutxl/
echo "rgds/out/ports/ is ready; your disc image goes in rgds/out/ports/wipeoutxl/disc/"
