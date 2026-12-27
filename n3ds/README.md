# WipEout XL / 2097 on the New Nintendo 3DS

A native port of [wipeout-xl-rewrite](https://github.com/Yash-Singh1/wipeout-xl-rewrite) with a citro3d renderer and
stereoscopic 3D. It is a work in progress and has not been played from start to finish. No game data is included.

Races run at the game's full 30 pictures per second with every picture option on and the 3D slider up (measured on a
New 3DS XL, Valparaiso: median 29.8 per second, heavy moments down to about 24).

## What you need

- A New 3DS, New 3DS XL or New 2DS XL, with custom firmware and the Homebrew Launcher.
- `/3ds/dspfirm.cdc` on the SD card (dumped with DSP1), for sound.
- Your own disc image of the US version (SCUS-94351) as CUE/BIN.

## Download

The [Releases page](https://github.com/KClough/wipeout-xl-rewrite/releases) has two versions of the same game; pick one.
There is nothing to build: go on with [Running it](#running-it).

- `wipeoutxl.cia` puts it on the HOME menu (from v0.1.1): install it with FBI.
- `wipeoutxl.3dsx` starts from the Homebrew Launcher.

## Building

With [Docker](https://www.docker.com) on Windows, Linux or macOS, in the root of this repository on the branch `n3ds`:

```sh
docker run --rm -v "${PWD}:/src" -w /src devkitpro/devkitarm:20260610 make -f Makefile.3ds -j8
```

This is the image the releases are built in, and it writes `wipeoutxl.3dsx`. `n3ds/cia/build.sh` then makes
`wipeoutxl.cia`; it needs `makerom` from [Project_CTR](https://github.com/3DSGuy/Project_CTR).

Or with devkitPro's `3ds-dev` packages installed (devkitARM, libctru, citro3d, picasso and the 3DS tools):

```sh
export DEVKITPRO=/opt/devkitpro DEVKITARM=/opt/devkitpro/devkitARM
make -f Makefile.3ds -j8
```

## Running it

Put these in `/3ds/wipeoutxl/` on the SD card, then start it from the HOME menu (CIA) or the Homebrew Launcher (`.3dsx`):

- `wipeoutxl.3dsx`, unless you installed the CIA
- `Wipeout XL (USA).cue`, with exactly that name, and the BIN file or files it refers to

Saves go to `/3ds/wipeoutxl/save/`.

## Controls

The buttons lie as on the PlayStation's pad: B is cross, A circle, Y square, X triangle, L and R are L1 and R1, ZL and ZR
are L2 and R2. The Circle Pad steers. The 3D slider sets the depth.

In a race, the bottom screen shows position, laps, times and the weapon, with buttons to change the music. Tapping its
upper half changes the picture: left third filtered textures, middle third perspective-correct textures, right third
anti-aliasing.

## Settings

`/3ds/wipeoutxl/gfx.txt` holds four numbers: anti-aliasing (1, 2 or 4), filtered textures, widescreen and
perspective-correct textures (0 or 1). **Widescreen is off by default**; for everything on, write:

```
2 1 1 1
```

An empty file named `hudtop` in the same folder keeps the race display on the top screen.

## License

The code written for the 3DS port is under the [MIT license](LICENSE). That does not cover the HOME menu banner and icon in
`cia/`, which use the game's logo, a ship model and a menu sound. The rewrite it is built on has no license.
