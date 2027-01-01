# Raspberry Half-Life: development notes

The working memory of the project: where things stand, why they are the way
they are, and the traps already found. The user-facing overview is in
`README.md`.

## Where things stand

**It runs on a Pi 4** (test2, 2026-12-26): 60 FPS some of the time at 800x600,
with one core drawing (RENDER 10.3 ms, SCALE 3.4 ms at the tram's round door).
Update 3 draws on all four: 6.4 ms there, 3 to 5 ms in the first labs. Update 4
is in full colour, as fast. Update 5: 60 FPS (RENDER 7.0 ms) in the lab with the
headcrab in the tube, no more hitches at a line of speech. Update 6: autosaves can't
be noticed. The slow spot left is just after the resonance cascade (`c1a0e`, 150
pieces of debris, lightning, a full-screen flash): 17 to 20 ms a frame, of which 10
on the main thread and 3.7 scaling. Update 7: 60 FPS there (`c1a0e` averages 7.0 ms
instead of 10.7), but for 20 ms frames at the first arrival on Xen. Update 9: one frame
of 17.2 ms there (update 10). Update 11: the mouse no longer jumps when turning
steadily. Update 12 at 960x600: 7.8 to 8.7 ms a frame, the cascade included; every slow
frame but one autosave is a menu or a level loading.

Update 13: walls and sky eight pixels at a time, frames drawn straight into the
display's memory, pictures of the HUD and the menu and screen tints four at a time,
autosaves with a quarter less to do. On a Pi 4 at 960x600: scaling 1.7 ms down to 0.3,
`c1a0e` 7.8 ms a frame down to 6.9, no slow frame in `c1a0c` (worst 15.6). At a size that
isn't an exact 2x it was 18 ms, 10.5 of them scaling. Update 14: the display chip does
those too: 1280x800 averages 9.0 ms in `c1a0e` and 9.6 in `c1a0c`, with 0.9% of the
cascade's frames too slow and the menus at 15 to 23 ms. Update 15 has glows, lightning
and water eight pixels at a time, and menus and HUD on all cores: the menus are down to
5.5 ms (8.8 at 1280x800), but arriving on Xen takes as long as before, 16.5 ms of
drawing. Where the main thread was says that it waits for its pixels: a strip of the
screen with its depth is 120 KB, the cache 32. And 2.3 ms of a slow frame of lightning
went into looking up the light on pieces of debris. Update 16 looks that up every 50 ms
(`R_KnownLight`). Updates 16 to 18 timed ways to draw against each other, frame by frame
(ns for each pixel, 1280x800, a Pi 4):

| Tried | Before | After | |
|---|---|---|---|
| Overlapping triangles in tiles of 512, 256 | 7.28 | 7.41, 7.43 | dropped |
| Walls: first the places of the texels, then the pixels | 14.50 | 15.85 | dropped |
| Walls: depth only where something comes in front, lines claimed with `dc zva` | 14.64 | 17.10 | dropped |
| Big beams: first the texels, then the light (`R_FetchRow`, `R_ShineRow`) | 8.21 | 7.20 | **kept** |
| Other triangles: the same | 21.61 | 22.14 | dropped |

By the processor's counters a pixel of wall takes 21 cycles for 10 instructions, and moves
10 bytes from and to memory. The third of these moved 9, not half as much as hoped: the
A72 doesn't fetch most of what is written over in a row anyway. Counting
isn't free: update 18 was slower as a whole (1.3% of the frames too slow, 0.9% before), and
update 19 has none of it, only the winners.

Update 20 leaves out the black ends of lightning and glows (`R_TrimRow`): 24 to 29% of
their pixels when arriving on Xen, for the same picture.

Then the Pi was asked everything at once, instead of one idea for each update: updates 20
and 21 (commits 6ff8b21 and abe1852) had a self-test, `ref/soft/r_measure.h`, that loaded
two maps at the first start and drew the walls of six views in 16 and 17 ways, with the
processor's counters. Take it from there if there are questions again. The answers, ms:

| 0.58 million pixels of wall | | 1.02 million pixels of wall | |
|---|---|---|---|
| as it was, on 1, 2 cores | 4.18, 2.66 | as it was, on 3, 4 cores | 4.22, 3.87 |
| on 3, 4 cores | 2.29, 2.26 | without depth | 3.30 |
| without texture | 2.09 | depth after the picture | 3.93 |
| without depth | 1.69 | picture written past the cache (`stnp`) | 3.79 |
| without the picture | 1.33 | claimed first (`dc zva`) | 3.86 |
| texels asked for early (`prfm`, 7 ways) | 2.34 to 2.49 | a line in the cache, then stored whole | 3.36 |
| | | the same without depth | 2.62 |
| | | **the same, stored past the cache** | **2.42** |

**The memory is full with three cores** (four of them write 3 GB/s at best), and what costs
is writing. So update 22 draws a line of the world into the cache and stores it whole
(`R_StoreLine`), and works out the world's depth only where something is drawn in front of
it, in blocks of 32 pixels (`R_WorldDepth`): 60 to 99% less in the cascade. The second of
these is proven in play, 8 frames each way in turn: 9.16 ms a frame instead of 9.53, and 13
of 3483 frames too slow instead of 27 of 3497.

**Both together, on a Pi 4 at 1280x800** (update 22, 2026-12-29): `c1a0e` averages 7.8 ms
and `c1a0c` 8.5, where update 21 had 9.0 and 9.8, and 10 of 6035 frames are too slow (43 of
6345). None of them in the lightning. What is left: six frames of arriving on Xen, 19.3 ms
at most; the first shot, whose marks are read from the card then (8 ms); the first look at
some pictures; and the level change itself.

A trap: copies of `build-arm` keep the path of the original, and never rebuild. Give
`scripts/arm-run.sh` a new `RHL_ARM_BUILD` instead.

**From the Pi 5 PC** (2027-01-01). `ryanthomasdonald/pi-5-pc`, a menu for DOOM, Quake and
Half-Life in one case, has this repository as a submodule, and had its improvements as
patches on top (`hub/patches/half-life`, `rhl-gamecode`, `linux`). They are in here now, but
for three that only make sense there: telling the front of the case how the game goes
(`0001`), its own path for the game (`0002`), and its font (`all/0001`). Those three still fit
on top of this. What came over, and what was measured there, on a Pi 5 in 1920x1200:

* Sizes up to 1920x1200, in the screen's shape (`VID_OwnHeight`). 4K screens at 1080p: a
  kernel patch calls that their preferred mode, so the screen never changes modes.
* **Strips** (`R_DrawStrip`, `R_HoldView`): what glows or fades reads what is there already, and
  fetched it from the memory. Now a strip with much over it (`OVER_MUCH`) waits until all of
  the view and the HUD are known, is drawn in the core's own cache, and written out once.
  `c1a0e` 9.4 ms down to 7.1, `c1a0c` 10.1 to 6.7. **Not measured on a Pi 4 yet**: there a
  strip is 123 KB at 1280x800, and four cores share 1 MB, where a Pi 5's have 512 KB each.
* Menus only draw the strips that changed (`R_StripKey`): 15.3 ms down to 4.8.
* Marks on walls are loaded with the level, and `FS_Search` uses the lists of folders it has:
  no stops of 30 to 80 ms in a fight.
* Level changes: no file sizes for a single player, the map's text read once
  (`Mod_FindModelOrigins`), and FAT keeps its folders when the card is made read-only (a kernel
  patch). Was 122 to 146 ms on a Pi 5; the new number is still to come.
* The HUD's large pictures stay over a level change (`SPR_KeepSharp`), its digits are in line
  (`SPR_AlignDigits`), and the cursor is drawn in the size it has (`RPi_LoadCursor`).
* Game code: saves of Steam's Half-Life (crates, barrels and chargers were read as empty), and
  scenes that no stray blow ends.

Checked here again: 108 frames of the cascade and 52 of other places are the same with and
without drawing in the cache, and the view is as in update 22. (The test's clock moves each
time it is asked: two builds that ask differently often show beams a moment apart. Compare
one build with a switch instead.)

**The Pi 5 image** (`RHL_BOARD=pi5`) is Raspberry DOOM's, proven on hardware: the
same kernel commit with bcm2712's configuration and 4K pages, code for the
Cortex-A76, no GPU firmware on the card (it is in the Pi's EEPROM), sound over
HDMI or USB. **It runs** (2026-12-27, update 6): the cascade doesn't drop below 60 FPS.
An update folder names its board
(`engine/board.txt`): the launcher ignores the other's.

Then: Opposing Force and Blue Shift.

### On the first Pi boot, check

1. The card without a game: the "NO GAME FOUND" screen.
2. With `valve` copied: the main menu, the mouse cursor, menu sounds and
   music on the jack.
3. New game: the tram ride, 800x600 at an exact 2x on 1920x1200, FPS 60 on
   the stats panel. Note RENDER, SCALE and GAME there, and in: c1a0 (the
   lobby), c2a5 (Surface Tension), c4a1 (Xen: the slowest on the PC).
4. Save, load, a level change (is there a pause? each one writes to the
   card), pull the plug, power on, load.
5. Uncapped speed: `RHL_VSYNC=0` in rhl.env, or `gl_vsync 0` and `fps_max 0`
   in the console.

## Key design decisions (and why)

* **Xash3D FWGS + hlsdk-portable.** Half-Life's engine isn't open, and
  Valve's own builds are x86 only. Xash3D runs the original data, and the SDK
  builds for arm64.
* **The engine is vendored, the game code is fetched.** The renderer will
  change a lot, and diffs against the import commit show it. The SDK's
  licence isn't the GPL, so it stays out of the repository
  (`buildroot/package/rhl-gamecode`, pinned).
* **The user's `valve` folder is used as it is.** `XASH3D_RODIR`
  (`/usr/share/rhl`) holds our game code (`hl_arm64.so`: the engine adds the
  suffix, so Valve's `hl.so`/`hl.dll` never get in the way) and the engine's
  artwork. `XASH3D_BASEDIR` is `/boot/Half-Life`.
* **The card is read-only except around writes** (`filesystem/cardguard.c`):
  as in DOOM and Quake, but Half-Life writes in bursts, so it goes back to
  read-only 0.7 s after the last write, on its own thread. Files are written
  beside the old one and renamed over it, except the running game's
  `save/*.HL?` scratch files.
* **Pixels are 8-8-8-8** (`pixel_t`), the screen's own format, and the renderer
  draws right into the frame the scaler reads. Upstream's 5-6-5 showed as rings
  on every lit wall, or as dots with dithering. Light is in colour, on surfaces,
  decals and models. A triangle has one tint and a brightness at each corner
  (`_TriColor4f`), which is what beams fade with.
* **Saving doesn't stop the game** (`filesystem/cardguard.c`): files are written
  to memory, and a thread puts them on the card, in order. The running game's own
  `save/*.HL?` files never leave RAM.
* **The whole 3D view is drawn on every core** (`ref/soft/r_spans.c`). The main
  thread queues surfaces to light, spans (world, brush models) and triangles
  (models, sprites, beams). The helpers start on the world while the main thread
  is still queueing the rest. Strips of 16 lines, each drawn in the order it was
  queued: exactly the same picture for any number of threads (`sw_threads`).
  Whoever reuses or frees a texture waits first (`R_FinishSpans`,
  `R_FlushSpans`). The HUD and the menu are drawn at once, on the main thread.
  **What jobs read must not change during the view**: hence `r_framedlights`.
* **What is in front is worked out on every core** too (`ref/soft/r_scan.c`):
  Quake's edge list, in bands of lines. Where an edge crosses a line can be told
  without the line before, so the bands don't wait for each other. The spans are
  drawn from where each band left them. Preparing a surface may need the queue
  drawn half way (conveyor belts, a surface shared by two entities): `R_StartWorld`.
* **Triangles are drawn four pixels at a time** (`R_TrianglePixels4`), with GCC's
  vector types: NEON on the Pis, SSE on a PC, the same code and the same bits.
  About 10 cycles a pixel on a Cortex-A72 instead of 28. Arriving on Xen, the beams
  cover the screen 3.7 times.
* **What is out of view isn't drawn** (`R_CullBox`): upstream's software renderer
  transformed, lit and clipped away everything in the same part of the world, 70%
  of the models, sprites and beams.
* **The display chip enlarges the picture** (`platform/video_drm.c`): by a whole
  number of times with its "Nearest Neighbor" filter, which gives square pixels, by any other with its smooth one.
  The stats panel is a plane of its own then. Anything the
  driver refuses (it is asked first) goes to the CPU's scaler, as before.
  `RHL_HW_SCALE=0` turns it off. With it, frames are drawn straight into the memory
  the chip reads (`rv_frame`: cached, from the kernel's dma-buf heap, three buffers in
  turn), and nothing is copied; `RHL_NO_COPY=0` turns that off. The renderer copies
  the last picture first when something counts on it (`R_KeepPicture`): on a PC,
  `RHL_FAKE_POISON=1` shows in magenta whatever forgot to.
* **The HUD has one size**: laid out for 600 lines and scaled up from there
  (`hud_scale 0`, `CL_GetScreenInfo`), drawn with the anniversary edition's larger
  pictures (`SPR_FindSharp`), averaged down (`R_ScaleTexels`).
* **Pictures are drawn on all cores**, in strips (`R_FinishPictures`). Whoever changes or
  reads what a queued one uses calls `R_FlushSpans` first.
* **Where a Pi loses its time**: the end of `slow-frames.txt` has where the main thread
  was in slow frames, 1000 times a second; `scripts/where.py` names the functions, given
  the libraries of that build. (`RHL_PROFILE=0` turns it off.)
* **Slow frames explain themselves** (`platform/rpi/slow_rpi.c`): with
  `RHL_SLOW_LOG=1`, `valve/slow-frames.txt` on the card says what each frame over
  16.7 ms was spent on, and the averages of each map. It is written 5 s into the game,
  then every minute with news, and on quitting. On a PC, `RHL_FRAME_CSV`.
* **Sounds, sprites, models and music are played from memory**: the launcher copies
  them to a RAM disk in the background and mounts it over the card's folders. Reading
  them ahead into Linux's cache wasn't enough (see the traps).
* **Texture size follows how far a texture is stretched** (`D_MipAdjust`):
  one surface in six is.
* **Updates without flashing**: a test image takes the engine's files from an
  `engine` folder on the card (`scripts/engine-update.sh` makes one).
* **Each frame gets an even share of what the mouse moved** (`src/platform/motion.c`),
  by the time of each report, not what happened to come since the last frame. And the
  mouse is asked every 1 ms (see the traps). `RHL_MOUSE_SMOOTH=0` and
  `RHL_MOUSE_POLL_MS=16` bring the old ways back, to compare.
* **The frame starts right after a vertical blank**: `Platform_RunEvents`
  waits for the screen, then reads the input. With vsync on, the engine
  ignores `fps_max`.

## Upstream bugs fixed

* `r_studio.c`: a missing `int` (the software renderer didn't compile).
* Light gamma was taken of the sum of the three colours instead of the
  average: mid-tones too dark.
* The lowest bit of each colour skipped the lighting: speckles in the dark.
* Screen fades had 8 opacities and 2 bits of blue: black faded through
  purple.
* SIGTERM only quit the dedicated server properly.
* The save code didn't check whether it could open what it had listed.
* A crash exited with status 0.
* Stretched textures were drawn from copies that were too small.
* **Marks on walls** (bullets, the crowbar, a laser's trail, blood) went missing: the
  test of whether one touches a surface needs the polygons only the OpenGL renderer
  has, and without them left its answer as it was: whatever was on the stack. One
  made out of view stayed invisible, as the surface was repainted in the next frame
  or never. Across a surface's left edge they were stretched.
* Loading a save from the map one is in, then shooting a wall that had marks: the game
  froze (`R_ClearDecals`: walls kept their lists of marks, whose entries were reused).
* Pictures drawn in normal mode kept their transparent parts, which OpenGL doesn't: the
  loading screen had holes where it is black.
* After a level change the HUD's large pictures were others: a 9 for the health's cross.
* The resolution was only saved on a proper quit: pull the plug, and it was lost.
* `FS_Printf` of a text longer than its buffer used its arguments twice, and crashed.
* The loading picture is made for 4:3, was drawn as wide as the screen, and hung from its
  lower edge: on wide screens Gordon had no head (`Con_DrawLoadingPicture`).
* **Grey bands over the bars of glass doors**, from some way off (c1a0b, and wherever
  glass runs through its frame): the depth buffer's 16 bits were 32768 / distance in whole
  numbers, as in Quake. At 256 units the next one is 2 units on, which is how far the glass
  is behind the front of the bars; at 1000 it is 30. They are the upper bits of a
  floating-point number now (`R_Depth8` in `r_vector.h`): a quarter of a unit at 1000,
  in the same two bytes a pixel. Limbs and straps of distant monsters are also in their
  right order. Compared in 87 maps, 430 pictures: 398 look the same, and in the rest what
  was behind no longer shows through.
* The quit signal (SIGTERM) could land on a helper thread, which then hung quitting.
* Most of a conveyor belt was lit with the light of whichever surface was drawn
  before it.
* At every connection (each level change), a loop counted from zero up to a random
  sequence number, up to 134 million.

Worth offering upstream.

## Traps already hit (don't repeat them)

* **`*.d` in `.gitignore` also matches the folder `init.d`**: `S10mdev` was only on the
  machine it was written on, and images built from a clone went without it. Look at
  `git status --ignored` now and then.
* **macOS leaves a `._name` beside every file it copies to the card.** They match
  `*.HL?`, `*.wad`, `*.sav`..., and the engine refuses to open names starting
  with a dot: the first autosave (stepping out of the tram) crashed. Our
  `listdirectory` skips them. Test with them: they are on every Mac user's card.
* **The Pi has no clock**: each power-on was 1970, so new saves were listed last,
  below all the old ones. The launcher starts the clock from the newest save.
* **The main thread must not touch the save folder while it is written to**: Linux
  makes it wait for the other thread's work in the same folder, and `CG_Settle`
  for the whole queue. (The thumbnail asked whether it existed: 100 ms and more.)
  `FS_SavePath` works out the names without looking.
* **The Raspberry Pi's kernel asks mice for news every 16 ms** (`usbhid.mousepoll`,
  `drivers/hid/usbhid/hid-core.c`; other kernels: as often as the mouse says). With 60
  frames a second, one got two of the mouse's steps every 0.4 s, and the view jumped when
  turning steadily. DOOM and Quake have it as well. 8 ms, which most mice say, still gives
  half a step more five times a second, so the rate alone isn't enough. Keyboards keep
  their own rate; they are asked every 1 ms as well: a key gets here sooner.
  (To see it without a Pi: the `raspi3b` emulation ignores the rate. QEMU's `virt`
  machine with `-device qemu-xhci -device usb-mouse,usb_version=1` doesn't; the kernel
  needs `pci-host-generic` built as a module.)
* **Each remount makes Linux forget the card's folders** (`shrink_dcache_sb`), and
  going back to read-only what it had read of them. The next file is looked for by
  reading its whole folder again: 7 to 40 ms for a sound that was in the cache.
* **Swinging the crowbar along a wall leaves no mark**: Half-Life's own code. The wall
  is touched sideways, and the hit is noted at the player's eyes.
* **ARM multiplies and adds with one rounding, where the compiler likes**: the same
  sum written twice had two results, a corner was on both sides of a wall, and part of
  a vent was drawn right across the screen (`c1a1f`). It couldn't happen on a PC.
  `-ffp-contract=off` for the whole engine: a Pi now computes what a PC does.
* **`__builtin_convertvector` from 16 to 32 bits** compiles to a move per number on
  ARM (GCC 14): `__builtin_shuffle` with zeros is one instruction. `memcpy` of half a
  vector goes through the stack, written in two parts and read as one, which stalls:
  read a 64-bit number instead (`llvm-mca` doesn't know: look for `[sp`). `llvm-mca
  -mcpu=cortex-a72` on the assembly tells what a loop costs on the Pi, without one.
* **Flickering lights**: 200 to 300 surfaces to light again in one frame. Brush
  models are cut up by the world's walls: each piece asked for the same surface.
  And each lamp that changed had its surfaces drawn twice: upstream took it for a
  dynamic light, which has to be taken away again in the next frame.
* **A new place all at once** (a teleport) is a million texels to light in one frame.
  Over `sw_texbudget`, what was never drawn before is half as sharp for a frame or two.
* **Two test runs must not share a game folder**: the level changes write the
  same `save/*.HL?` files.
* **waf refuses a copied build folder** (it prints that it isn't configured, and
  builds nothing).
* **Drivers all missing, "no display driver is loaded"** (first Pi boot,
  2026-12-26). Buildroot's `S10mdev` loads the drivers with `find | xargs sort
  -u | modprobe`; BusyBox's `sort` prints nothing if a file is gone, and the
  user's Logitech mouse re-registers itself (`hid_logitech_hidpp`) at that very
  moment, 2 s after power-on. Nothing was loaded: no vc4, no `i2c_brcmstb`
  (vc4's HDMI waits for it: loading vc4 alone isn't enough). A race: DOOM and
  Quake have the same script and have been lucky. Fixed with our own `S10mdev`
  and `rhl-coldplug`; the launcher runs it again after 3 s without a display.
* **The emulator boots the real image**: `qemu-system-aarch64 -M raspi3b` with
  the kernel's `bcm2710-rpi-3-b.dtb`, `-drive if=sd` (the image padded to 4
  GiB), `console=ttyAMA0,115200 dwc_otg.fiq_enable=0
  dwc_otg.fiq_fsm_enable=0`. No display, but init, drivers, the launcher and
  writing to the FAT partition all run.
* **The tram isn't missing.** At the start of c0a0 you look out of its front
  window, 25 units away: no part of the tram is in view. Turn around.
* **`+commands` run too early for tests**: use `RHL_TEST_COMMANDS`
  ("frame:command;...") and `RHL_FAKE_INPUT`.
* **`struct file_s` is only for the filesystem library**, but `XASH_RPI` must
  be defined before the subprojects are configured: it is in the top
  `wscript`.
* **`PKG_CONFIG` is `PKGCONFIG` to waf.**
* **Light must stay in 0..31.99** in `BLEND_LM`: below 0 or above wraps
  around to the other end (white specks). See `LM_LIGHT_MIN`/`MAX`.
* **The user's config decides the keys**: a test that presses W may well
  switch weapons.

## Testing without a Pi

* `scripts/pc-build.sh`, `scripts/pc-run.sh`, `scripts/map-sweep.sh`.
  `RHL_PC_TYPE=sanitize RHL_PC_BUILD=/tmp/asan scripts/pc-build.sh` builds
  with the address and undefined-behaviour sanitizers.
* `scripts/arm-run.sh` runs the Pi's own code under qemu, drawing to files: 10 s for a
  save. Its pictures should be the PC's, but for smoke, shells and the like.
* Use a copy of the game folder: settings and saves are written to it.

## Next

* Sound: about 0.4% of samples clip in busy scenes; the mix has no headroom.
* Opposing Force and Blue Shift (their game code is on other
  branches of hlsdk-portable). A boot menu, as Raspberry DOOM's.
