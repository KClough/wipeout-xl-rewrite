# RG DS Plus build

An OpenGL ES 3 build for the Anbernic RG DS Plus (RK3568, Mali-G52 under Panfrost) running BananaOS, as a Ports
entry. Source only: bring your own disc. `./rgds/build.sh` builds `rgds/out/wipeoutxl` in an arm64 Docker container
(static SDL3 with KMSDRM, GLES and ALSA).

## Install

Copy `rgds/out/wipeoutxl`, `Wipeout XL.sh` and `Wipeout XL 60fps.sh` to `/data/roms/ports/` (the binary into a
`wipeoutxl/` folder next to the launchers) and put the disc's cue/bin or CHD in `wipeoutxl/disc/`.

- **Wipeout XL:** 2x resolution at the console's 30 frames a second.
- **Wipeout XL 60fps:** 1x resolution with in-between pictures at 60 a second.

Both use two screens: the race on top, the race HUD (position, lap, times, weapon, music) on the bottom, where
PREV/NEXT can be tapped to change the music. Alerts, the pause menu and results stay on top. An empty file named
`single-screen` in `wipeoutxl/` puts everything back on the top screen. Select+Start held quits.

## What changed for this device

- **Speed:** Panfrost copied a whole texture whenever one the GPU was still reading was updated (32 MB for each new
  decoded texture page, the whole VRAM texture each frame). Uploads now wait for the GPU first, VRAM uploads wait
  until a draw samples the changed area, and the decoded page cache is off in the launcher
  (`WIPEOUT_DECODED_CACHE=0`). Primitive and ordering-table buffers are found by address instead of hashed (as in the
  3DS build).
- **Two screens:** SDL keeps one window on the top panel; the bottom panel is driven directly through SDL's DRM
  device (dumb buffers imported into EGL, flipped on the bottom CRTC). The HUD is drawn in one pass per game frame
  and scaled onto the bottom panel; at 60 pictures a second it is refreshed every other frame
  (`WIPEOUT_BOTTOM_EVERY`) so the GPU keeps up. Touch is read from evdev.
- **Music:** RANDOM starts on a different track each launch.

Measured in unattended autopilot races: 30 frames a second steady at 2x, a median of 59 pictures a second at 1x/60.
