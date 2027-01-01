<h1 align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/logo-dark.svg">
    <img src="docs/logo-light.svg" alt="Raspberry Half-Life" width="100%">
  </picture>
</h1>

A single-purpose firmware image that turns a **Raspberry Pi 4 or 5** into a
Half-Life machine. There is no desktop, no package manager and no
general-purpose OS: the Pi boots a minimal [Buildroot](https://buildroot.org)
Linux system whose only job is to run Half-Life fullscreen, **software
rendered**, from **your own copy of the game**.

The engine is [Xash3D FWGS](https://github.com/FWGS/xash3d-fwgs), an open
engine compatible with Half-Life's, with its software renderer, ported to
talk directly to the kernel: DRM/KMS for video, evdev for keyboard and
mouse, ALSA for sound. No X11, Wayland, SDL or OpenGL. It shares its
hardware layer (`src/platform`) and its Buildroot foundations with its
siblings, [Raspberry DOOM](https://github.com/ryanthomasdonald/raspberry-doom)
and [Raspberry Quake](https://github.com/ryanthomasdonald/raspberry-quake).

> **Status: it runs on a Raspberry Pi 4**, at 960x600 in full colour and a steady 60
> FPS in the chapters tried so far, the resonance cascade included; what is left are
> single slow frames, when it saves and loads. On a PC build of the same code every
> campaign map loads and renders, and saves (including ones made by Half-Life on a
> PC and by Steam's) load. The campaign is still to be played through on a Pi. The **Pi 5** has its
> own image, which runs too.

## Quick start

You need a Raspberry Pi 4 or 5, a microSD card (4 GB or more), an HDMI monitor, a
USB keyboard and mouse, headphones or speakers for the 3.5 mm jack
(the Pi 5 has none: a monitor with speakers, or a USB sound card), and
**your own Half-Life** (the 25th Anniversary edition from Steam is what this
is tested with).

1. **Write the image** to the card with Raspberry Pi Imager ("Use custom"),
   or [build it](#building-the-sd-card-image) first.
2. **Add your game**: put the card in your PC, open the `HALFLIFE` drive, and
   copy the `valve` folder of your Half-Life into its `Half-Life` folder. (In
   Steam: right-click Half-Life > Manage > Browse local files.) It is about
   600 MB.
3. **Play**: put the card in the Pi, connect everything, power on.

Your key bindings and saved games come along with the `valve` folder. When
you're done, just pull the plug: the system is read-only, and the game drive
is only written while something is being saved.

## Your game, and nothing else

None of Half-Life's files are in this repository or in the image. The engine
is GPL; the game code (weapons, monsters, HUD) is built from Valve's own
Half-Life SDK, which is fetched when the image is built.

## Video modes

The game draws at the resolution chosen in **Configuration > Video > Video
modes**, and the picture is scaled to the screen, as large as fits.

| Resolution | Shape | |
|---|---|---|
| 320x240 ... 1600x1200 | 4:3 | 800x600 is an exact 2x on 1920x1200, and the default on other screens |
| 640x360, 960x540, 1280x720, 1600x900, 1920x1080 | 16:9 | **960x540** is the default on 1920x1080: an exact 2x, filling it |
| 640x400, 960x600, 1280x800, 1600x1000, 1920x1200 | 16:10 | **960x600** is the default on 1920x1200: an exact 2x, filling it |

Of the wide ones the menu has those in your screen's shape. The largest are for the
Pi 5, which plays at 1920x1200; a Pi 4 is at home up to 1280x800. A 4K screen runs at
1080p.

## Settings: `rhl.env`

`rhl.env` on the `HALFLIFE` drive is read at every start; each setting is
explained in the file. The main ones: `RHL_ARGS` (extra engine arguments),
`RHL_FIT`, `RHL_BUFFERED` (smoother in busy scenes, for one more frame of
delay), `RHL_STATS` (`off`, `simple`, `verbose`), `RHL_AUDIO_CARD`
(`Headphones`, `hdmi`, `usb`, `auto`), `RHL_ROTATE`, `RHL_MODE`,
`RHL_VSYNC`, `RHL_MOUSE_POLL_MS` and `RHL_MOUSE_SMOOTH`.

## Building the SD card image

You need a Linux machine (or WSL2/VM) with the usual
[Buildroot prerequisites](https://buildroot.org/downloads/manual/manual.html#requirement-mandatory)
(`build-essential`, `rsync`, `cpio`, `unzip`, `bc`, `file`, `wget`,
`libssl-dev`, ...).

```bash
scripts/build.sh
```

The first build downloads Buildroot, a prebuilt cross toolchain, the
Raspberry Pi kernel (its whole history: about 6 GB) and the game code, then
builds everything; later builds are incremental
(`scripts/build.sh rhl-engine-rebuild all` after changing the engine). The
result is `output-pi4/images/sdcard.img`; with `RHL_BOARD=pi5` in front, the
Pi 5's, in `output-pi5`.

This is a **development image**: it has a root login (password `freeman`) on
the serial console (GPIO 14/15, on the Pi 5 its UART connector; 115200 baud), over SSH (Ethernet, DHCP) and
on the screen after the game quits. The log is `/tmp/rhl.log`.
`RHL_RELEASE=1 scripts/build.sh` builds a release image with none of that.

### On a PC

The same engine builds for a Linux PC, drawing into picture files and
recording its sound, for testing without a Pi:

```bash
scripts/pc-build.sh
```

See `scripts/pc-run.sh`, and `scripts/map-sweep.sh`, which loads every
campaign map and reports crashes.

## Repository layout

```
xash3d/                   the Xash3D FWGS engine (GPL-3.0), ported
  UPSTREAM.md             where it comes from, what was left out
  engine/platform/rpi/    video, input and sound on src/platform
  ref/soft/               the software renderer
  filesystem/cardguard.c  power-cut-safe writing to the card
src/platform/             hardware layer, shared with DOOM and Quake
buildroot/                Buildroot external tree (BR2_EXTERNAL)
scripts/                  image build, PC build, tests
docs/DEVELOPMENT.md       development notes
```

## Licence

GPL-3.0-or-later (see `LICENSE`): the engine is Xash3D FWGS, and this port
follows it. The game code fetched at build time is covered by Valve's
Half-Life 1 SDK licence instead, which allows sharing it for free only.
Half-Life and its data are Valve's: bring your own copy. This project isn't
affiliated with or endorsed by Valve.

The logo (`docs/logo-*.svg`) is not under the GPL: its letters are taken from,
or drawn to match, Valve's Half-Life 2: Deathmatch font. Half-Life and the
lambda symbol are trademarks of Valve.
