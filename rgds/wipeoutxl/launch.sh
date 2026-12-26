#!/bin/sh
# WipEout XL (wipeout-xl-rewrite, own GLES build) for BananaOS on the RG DS Plus. Plays from your own disc image in
# disc/; says so on the screen when there is none. RGDS_60FPS=1, or a file "60fps" in this folder: 60 pictures a
# second at 1x scale for this run (launch-60fps.sh), instead of the saved settings.
DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$DIR" || exit 1
SAY="$DIR/rgds-say"
export RGDS_SAY_PADS="$DIR/gamecontrollerdb.txt"
DISC=$(ls "$DIR"/disc/*.chd "$DIR"/disc/*.CHD "$DIR"/disc/*.cue "$DIR"/disc/*.CUE 2>/dev/null | head -n 1)
if [ -z "$DISC" ]; then
  "$SAY" --wait --yes "Back" --no "" "WipEout XL needs your disc" \
    "Put your WipEout XL / 2097 disc image (CHD, or CUE and BIN) in this folder on the SD card:" "" \
    "   roms/ports/wipeoutxl/disc/" "" "It has been tested with the US release. Then start the game again." 2>>"$DIR/log.txt"
  exit 0
fi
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
# 60 pictures a second at 1x: two settings overridden for this run only (put back afterwards, in case the game saved
# its settings meanwhile)
INI="$DIR/data/Psygnosis/WipeoutXL/wipeoutxl.ini"
if [ -n "$RGDS_60FPS" ] || [ -f "$DIR/60fps" ]; then
  rate=$(sed -n 's/^frame_rate = //p' "$INI" 2>/dev/null); scale=$(sed -n 's/^render_scale = //p' "$INI" 2>/dev/null)
  export WIPEOUT_FRAME_RATE=vsync WIPEOUT_RENDER_SCALE=1
fi
# two screens: the race HUD on the bottom one (tap it for the music), unless a file "single-screen" is in the folder
BL=/sys/class/backlight/backlight0/bl_power
if [ ! -f "$DIR/single-screen" ]; then
  export WIPEOUT_BOTTOM_DISPLAY=${WIPEOUT_BOTTOM_DISPLAY:-DSI-1}
  echo 0 > $BL 2>/dev/null
fi
[ -f "$DIR/test.env" ] && . "$DIR/test.env"
[ -f "$DIR/log.txt" ] && mv -f "$DIR/log.txt" "$DIR/log.old.txt"
T0=$(date +%s)
./${WIPEOUT_BIN:-wipeoutxl} --fullscreen --save-dir "$DIR/saves" --disc "$DISC" > "$DIR/log.txt" 2>&1
S=$?
[ -n "$rate" ] && sed -i "s/^frame_rate = .*/frame_rate = $rate/; s/^render_scale = .*/render_scale = $scale/" "$INI"
# it quit at once with an error: the disc, most likely; the log's end on the screen
if [ $S -ne 0 ] && [ $(( $(date +%s) - T0 )) -lt 15 ]; then
  "$SAY" --wait --yes "Back" --no "" "WipEout XL stopped" "It quit as it started. The end of its log:" "" \
    "$(tail -n 8 "$DIR/log.txt" | cut -c1-120)" "" "Is the disc in roms/ports/wipeoutxl/disc/ a whole WipEout XL / 2097 image?" 2>/dev/null
fi
exit 0
