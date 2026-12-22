#!/bin/sh
# WipEout XL (wipeout-xl-rewrite, own GLES build) for BananaOS on the RG DS Plus
DIR="$(cd "$(dirname "$0")" && pwd)/wipeoutxl"
cd "$DIR" || exit 1
# the menu's launch sound may still hold the speaker (no dmix): wait up to 3 s for it
i=0
while [ $i -lt 30 ] && ls -l /proc/[0-9]*/fd 2>/dev/null | grep -q '/dev/snd/pcmC[0-9]D[0-9]p'; do
  sleep 0.1; i=$((i+1))
done
export HOME="$DIR" XDG_DATA_HOME="$DIR/data"
export SDL_VIDEO_DRIVER=kmsdrm SDL_AUDIO_DRIVER=alsa
# the page cache made the Mali driver copy a 32 MB texture per new page (perf, 2026-12-22)
export WIPEOUT_DECODED_CACHE=${WIPEOUT_DECODED_CACHE:-0}
export WIPEOUT_QUIT_COMBO=1 WIPEOUT_DISPLAY="${BANANA_TOP:-DSI-2}"
[ -f "$DIR/gamecontrollerdb.txt" ] && export SDL_GAMECONTROLLERCONFIG_FILE="$DIR/gamecontrollerdb.txt"
CUE=$(ls "$DIR"/disc/*.chd "$DIR"/disc/*.cue 2>/dev/null | head -1)
# two screens: the race HUD on the bottom one (tap it for the music), unless a file "single-screen" is in the folder
if [ ! -f "$DIR/single-screen" ]; then
  export WIPEOUT_BOTTOM_DISPLAY=${WIPEOUT_BOTTOM_DISPLAY:-DSI-1}
  echo 0 > /sys/class/backlight/backlight0/bl_power 2>/dev/null
fi
[ -f "$DIR/test.env" ] && . "$DIR/test.env"
exec ./${WIPEOUT_BIN:-wipeoutxl} --fullscreen --save-dir "$DIR/saves" --disc "$CUE" > "$DIR/log.txt" 2>&1
