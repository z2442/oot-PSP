# Experimental PS Vita port

The Vita target shares the PC game loop, SDL2 controller and audio code,
and Fast3D renderer. The Vita backend submits game and overlay draws
directly through SceGxm. It uses the PSP build's 32-bit asset tables.
The native renderer still needs a boot and gameplay test on hardware.

## Graphics

`src/port/vita/gxm.c` owns the context, shader patcher, GPU memory and
display queue. A 960 × 544 game surface persists across presentations.
The menu uses a separate display surface so it can show the last game frame.
The renderer reserves 24 MiB of CDRAM for RGBA textures and 8 MiB of mapped
main memory for streamed vertices. It waits for GPU completion before
recycling those buffers or accessing rendered pixels from the CPU.

## CPU scheduling

The game and GXM submission run on core 0. Core 1 mixes audio. Core 2 prepares
Fast3D draws and textures alongside audio output and timers. The renderer
copies draw data into three 64 KiB buffers so GXM can submit one batch
while Fast3D prepares the next. It finishes each display list before the
game reuses its memory. If the worker cannot start, the renderer processes
the list on the game thread.

## Build

Set `VITASDK` and put `$VITASDK/bin` on your PATH. Install VitaSDK with
SDL2, SDL2_gfx, vitaShaRK, SceShaccCgExt, taiHEN and kuBridge
stubs, math-neon, libjpeg and zlib. Use GNU Make and Python 3 with PyYAML.
From the repository root, run

```sh
python3 -m venv .venv
.venv/bin/python3 -m pip install PyYAML
make -j8 vita-port
```

The default is NTSC 1.0. The build restores generated headers and tables
from the checked-in snapshots. The VPK contains only the executable and
application metadata.

## Install and test

1. Use a homebrew-enabled Vita with the runtime shader compiler
   `libshacccg.suprx` available to vitaShaRK.
2. Install `build/vita-port/ntsc-1.0/oot-vita.vpk` with VitaShell.
   The title ID is `OOTV00001`.
3. Copy your own big-endian NTSC 1.0 ROM to `ux0:data/oot/baserom.z64`.
   Leave at least 55 MiB free for the first-launch cache.
4. On first launch, check the conversion progress bar and text. Then check
   the title screen, 3D geometry, fog, translucent effects and HUD clipping.
5. Open and close the pause screen and Select menu. Check that each shows
   the last game frame and gameplay resumes without stale textures.

The cache lives at `ux0:data/oot/data/segments/oot_pc_assets.bin`.
Desktop caches use a different pointer size. Let the Vita build its own.
Back up `ux0:data/oot/oot-pc-save.bin` before testing updates.

| Vita control | Action |
| --- | --- |
| Left stick | Move |
| Right stick | C buttons |
| Cross / Square | A / B |
| Left shoulder / Right shoulder | Z / R |
| Triangle / Circle | L / C-down |
| Start / Select | Start / port menu |
| D-pad | D-pad |

The display is fixed at 960 × 544. The default is 16:9 at 20 FPS.

In the Video menu, **4:3** keeps the original view, **16:9** shows more of the
world to either side, and **16:9 Stretch** fills the widescreen viewport with
the original view. Both widescreen modes keep the HUD anchored. The setting
is saved as `aspect` in `video.ini`.

Use Select to change the aspect ratio, frame rate or controls. Test a
save and reload before relying on the port for longer sessions.
Some effects can look different because the Vita backend approximates
nontrivial constant blend factors with source alpha.
