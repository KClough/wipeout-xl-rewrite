#!/bin/sh
# WipEout XL at 60 pictures a second (in-between pictures) and 1x scale: the main entry with two settings
# overridden for this run only (put back afterwards, in case the game saved its settings meanwhile)
INI=/data/roms/ports/wipeoutxl/data/Psygnosis/WipeoutXL/wipeoutxl.ini
rate=$(sed -n 's/^frame_rate = //p' "$INI"); scale=$(sed -n 's/^render_scale = //p' "$INI")
export WIPEOUT_FRAME_RATE=vsync WIPEOUT_RENDER_SCALE=1
sh "/data/roms/ports/Wipeout XL.sh"
s=$?
[ -n "$rate" ] && sed -i "s/^frame_rate = .*/frame_rate = $rate/; s/^render_scale = .*/render_scale = $scale/" "$INI"
exit $s
