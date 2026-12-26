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
  # the messages the launcher shows (no disc, a start that failed): rgds/setup/say.c with the same SDL
  gcc -O2 -mcpu=cortex-a55 -I/src/build/rgds/_deps/sdl3-src/include -o /src/rgds/out/rgds-say /src/rgds/setup/say.c \
    /src/build/rgds/_deps/sdl3-build/libSDL3.a -lm -ldl -lpthread && strip /src/rgds/out/rgds-say
'
V=$(cat rgds/VERSION)
rm -rf rgds/out/ports
mkdir -p rgds/out/ports/wipeoutxl/disc
cp "rgds/Wipeout XL.sh" "rgds/Wipeout XL 60fps.sh" rgds/out/ports/
cp rgds/out/wipeoutxl rgds/out/rgds-say rgds/wipeoutxl/* rgds/out/ports/wipeoutxl/
echo "$V" > rgds/out/ports/wipeoutxl/VERSION
printf 'Put your WipEout XL / 2097 disc image here: a CHD, or the CUE and its BIN.\n' > "rgds/out/ports/wipeoutxl/disc/PUT YOUR DISC HERE.txt"
chmod 755 rgds/out/ports/*.sh rgds/out/ports/wipeoutxl/*.sh rgds/out/ports/wipeoutxl/wipeoutxl rgds/out/ports/wipeoutxl/rgds-say
# the release zip: unzipped at the top of the card by hand, or installed by the BananaOS Store (roms/ports/wipeoutxl)
mkdir -p rgds/out/stage/roms && rm -rf rgds/out/stage/roms/ports && cp -R rgds/out/ports rgds/out/stage/roms/
rm -f rgds/out/wipeoutxl-rgds-v$V.zip*
(cd rgds/out/stage && find . -name .DS_Store -delete && zip -q -X -r ../wipeoutxl-rgds-v$V.zip roms)
(cd rgds/out && shasum -a 256 wipeoutxl-rgds-v$V.zip > wipeoutxl-rgds-v$V.zip.sha256)
echo "rgds/out/ports/ is ready (your disc image goes in rgds/out/ports/wipeoutxl/disc/); rgds/out/wipeoutxl-rgds-v$V.zip"
