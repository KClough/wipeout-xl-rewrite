# RG DS Plus build

<p>
  <img src="https://img.shields.io/badge/tested%20on-RG%20DS%20Plus%20only-ffce5f?labelColor=1f3b47" alt="Tested only on the Anbernic RG DS Plus">
  <a href="https://github.com/Bananalinux/BananaLinux"><img src="https://img.shields.io/badge/BananaOS-tested%20on%200.8-ffce5f?labelColor=1f3b47" alt="Tested on BananaOS 0.8"></a>
  <a href="https://github.com/KClough/wipeout-xl-rewrite/releases/tag/rgds-v0.2.0"><img src="https://img.shields.io/badge/download-rgds--v0.2.0-ffce5f?labelColor=1f3b47" alt="Download RG DS Plus v0.2.0"></a>
  <a href="https://github.com/KClough/wipeout-xl-rewrite/releases/tag/rgds-v0.2.0"><img src="https://img.shields.io/github/downloads/KClough/wipeout-xl-rewrite/rgds-v0.2.0/total?label=downloads&labelColor=1f3b47&color=ffce5f" alt="Downloads of the RG DS Plus release"></a>
  <img src="https://img.shields.io/badge/status-work%20in%20progress-ffce5f?labelColor=1f3b47" alt="Work in progress">
</p>

An OpenGL ES 3 build for the Anbernic RG DS Plus (RK3568, Mali-G52 under Panfrost) running BananaOS, as a Ports
entry. Bring your own disc. `./rgds/build.sh` builds `rgds/out/wipeoutxl` in an arm64 Docker container
(static SDL3 with KMSDRM, GLES and ALSA).

## What you need

- An RG DS Plus with BananaOS. Other systems and handhelds are untested.
- Your own disc image of WipEout XL, as CUE and BIN or CHD. It has been tested with the US version.
- Docker, only to build it yourself. It has only been built on a Mac.

## Download

Get `wipeoutxl-rgds-v0.2.0.zip` from the [RG DS Plus release](https://github.com/KClough/wipeout-xl-rewrite/releases/tag/rgds-v0.2.0) and unzip it into the top folder of the SD card that holds BananaOS (the one with the `roms` folder in it). Then put your disc image in `roms/ports/wipeoutxl/disc/`, and restart the handheld if the game is not in Ports. To build it yourself instead, see below.

## Build and install

```sh
git clone -b rgds https://github.com/KClough/wipeout-xl-rewrite.git
cd wipeout-xl-rewrite
rgds/build.sh
```

It writes `rgds/out/ports/` and the release zip. Copy what is in `rgds/out/ports/` to `roms/ports/` on the card: the
launcher `Wipeout XL.sh`, and the `wipeoutxl/` folder (`launch.sh` and the program). Your disc image goes in
`roms/ports/wipeoutxl/disc/`; without one the game says so on the screen. If the game is not in Ports, restart the
handheld. Settings are kept in `wipeoutxl/data/` and saves in `wipeoutxl/saves/`; keep them when updating.

OPTIONS in the game has a line FAVOR, changed with the select button and kept for the next start:

- **FAVOR RESOLUTION:** 2x resolution at the console's 30 frames a second. A new install starts with this.
- **FAVOR PERFORMANCE:** 1x resolution with in-between pictures at 60 a second.

Coming from a version with two entries, delete `Wipeout XL 60fps.sh` from `roms/ports/`.

The game uses two screens: the race on top, the race HUD (position, lap, times, weapon, music) on the bottom, where
PREV/NEXT can be tapped to change the music. Alerts, the pause menu and results stay on top. An empty file named
`single-screen` in `wipeoutxl/` puts everything back on the top screen. Select+Start held quits.

## What changed for this device

- **Speed:** Panfrost copied a whole texture whenever one the GPU was still reading was updated (32 MB for each new
  decoded texture page, the whole VRAM texture each frame). Uploads now wait for the GPU first, VRAM uploads wait
  until a draw samples the changed area, and the decoded page cache is off in the launcher
  (`WIPEOUT_DECODED_CACHE=0`). Primitive and ordering-table buffers are found by address instead of hashed (as in the
  3DS build).
- **Speed, second pass:** only the parts of video memory that changed are sent, and the GPU draws them into the
  texture instead of the processor waiting for it. The trackside video screens are copied on the GPU, not read back.
  Each game frame is drawn once and shown at the game's own swap, the game's clock is held to the panel's refresh, and
  after a hiccup the race goes on instead of skipping pictures to catch up. The settings the device can keep up with
  are the defaults here (`HandheldSettings`, `platform/settings.c`).
- **Two screens:** SDL keeps one window on the top panel; the bottom panel is driven directly through SDL's DRM
  device (dumb buffers imported into EGL, flipped on the bottom CRTC). The HUD is drawn in one pass per game frame
  and scaled onto the bottom panel; at 60 pictures a second it is refreshed every other frame
  (`WIPEOUT_BOTTOM_EVERY`) so the GPU keeps up. Touch is read from evdev.
- **Music:** RANDOM starts on a different track each launch.

Measured in unattended autopilot races of two laps on 2026-12-27, as pictures really shown on the panel:

| Track | Resolution (30) before | now | Performance (60) before | now |
|---|---|---|---|---|
| Talon's Reach | 28.0 | 30.0 | 56.9 | about 60 |
| Sagarmatha | 28.4 | not measured | 55.0 | 60.0 |
| Valparaiso | 26.5 | 30.0 | 30.0 | 60.0 |
| Vostok Island | 28.2 | 30.0 | 30.0 | 60.0 |
| Spilskinanke | 27.3 | 30.0 | 32.5 | 60.0 |

Gare d'Europa, Odessa Keys and Phenitia Park have not been measured since the changes. Some of the "now" races used
builds from earlier the same day.
