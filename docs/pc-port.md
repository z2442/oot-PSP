# PC port for macOS, Windows and PS Vita

See the [experimental Vita build and installation guide](vita-port.md).

## Native macOS build

Install the Xcode Command Line Tools and Homebrew. From the repository root, run

```sh
brew install make pkg-config sdl2-compat jpeg-turbo python
python3 -m venv .venv
.venv/bin/python3 -m pip install PyYAML
gmake -j"$(sysctl -n hw.logicalcpu)" pc-port VERSION=ntsc-1.0
```

The build uses Apple Clang, the macOS SDK and Homebrew SDL2. The executable
links to Homebrew SDL2 and libjpeg-turbo dynamically. Keep both installed. The checked-in snapshots
supply the generated headers and tables for a normal build.

Put your own NTSC 1.0 ROM next to the executable under `data/baserom.z64`.
For example, replace the source path in the following commands with your ROM path.

```sh
game=build/pc-port-macos/ntsc-1.0
mkdir -p "$game/data"
cp /path/to/your.z64 "$game/data/baserom.z64"
"$game/oot-pc"
```

First launch builds the asset cache. Return presses Start, WASD moves the stick,
X and C press A and B, and Escape opens the home menu. To run a bounded test,
use `"$game/oot-pc" --frames 1100 --dump-frame 900`. The Mac build uses Cocoa's
main thread, OpenGL 4.1 core and Core Text. It has been tested on Apple Silicon.

**Back up saves before cleaning.** `pc-port-clean` removes the selected build
directory, including any saves, settings, ROM and generated data inside it.

## Windows cross-build

With GNU Make, Python and PyYAML as above, install CMake and the x86-64 MinGW-w64 toolchain
and run these commands from Linux or WSL. On macOS use `gmake` in place of `make`.

```sh
tools/pc/fetch_deps.sh
make -j8 pc-port PC_PORT_TARGET=windows VERSION=ntsc-1.0
```

Rerun `tools/pc/fetch_deps.sh` on existing checkouts to add the static JPEG decoder.
Windows remains the default outside macOS. The output is
`build/pc-port/ntsc-1.0/oot-pc.exe`. Use the same ROM layout beside the executable.
The maintainer-only `pc-port-reference-objects` target requires
`PC_PORT_TARGET=windows` for COFF objects, even on macOS.

## Decisions

| Topic | Choice |
|---|---|
| Target | 64-bit Windows with MinGW-w64 or native macOS with Apple Clang |
| Platform library | SDL2 (window, GL context, gamepads, audio) |
| Graphics | New Fast3D interpreter + OpenGL 3.3 core backend under `src/port/pc/gfx` |
| Assets | Same model as PSP: exe ships with no ROM data; first launch converts `data/baserom.z64` into `data/segments/oot_pc_assets.bin` |
| Conditionals | `TARGET_PC=1` / `PLATFORM_PC=1`. `PLATFORM_PSP` is **left undefined** on PC so `defined(PLATFORM_PSP)` checks stay false. PSP builds must stay byte-identical. |

## Shared-header changes (done)

- `include/libc/*.h`: the "use the host libc" branch is taken for `TARGET_PC` too.
- `include/libc/alloca.h`: skip the declaration when the host libc already defines the `alloca` macro.
- `include/ultra64/gbi.h`: on `TARGET_PC`, `Gwords.w0/w1` are `uintptr_t` and `GfxWordValue` is the cast every
  `g*`/`gs*` macro uses for `w1`. Elsewhere `GfxWordValue` is `unsigned int`, so N64/PSP output is unchanged
  (PSP objects verified identical after the change).
- `src/port/pc/oot_pc_compat.h`: force-included PC prelude (`#undef errno`, since the decomp uses it as a field name).
- `src/audio/game/session_init.c`: PC uses fixed soundfont constants like PSP, with a 64-bit upper bound for now.
- `z_kaleido_map.c`: first classified conditional (native asset handles → `PLATFORM_PSP || PLATFORM_PC`).
- `include/command_macros_base.h`: PC uses the PSP little-endian command packing; `CMD_PTR` is `uintptr_t` on PC.
- `include/scene.h`: on PC every scene command payload sits at offset 0x08 (`SCmdWord`, `SCMD_WORD_PAD`,
  `SCMD_PAD`), so the pointer-sized `base.data2` and the typed views agree. Static asserts pin the layout.
- `assets/objects/gameplay_keep/gameplay_keep_0x4D160.c`: PC uses the PSP's modified `gSunDL`.

PSP check after these changes: `z_scene.c` and 62 sampled scene/room objects have identical code, data,
relocations and symbols. Only `-g3` macro-debug groups differ.

## 64-bit model

`Gfx` is 16 bytes on PC. Any structure with a pointer field changes size and layout, including asset data
(display lists, skeleton limb tables, scene/room headers, collision, soundfonts). Two rules keep pointer handling
tractable:

1. **Game memory lives above 4 GiB.** macOS reserves the low 4 GiB with Mach-O `__PAGEZERO`. The Windows exe keeps MinGW's default image base (`0x140000000`), and the game
   arenas are reserved with `VirtualAlloc` above 4 GiB. Any pointer-typed value below `2^32` is therefore a
   segmented address (`0x0S......`) or an asset ROM handle (`0x2.......`), never a host address.
   `SegmentedToVirtualCompat` on PC uses that rule instead of the PSP's RAM-range heuristics.
2. **Asset pointer fields hold zero-extended segment addresses**, exactly like the 32-bit PSP data, just widened.

`make pc-port` with `-Wpointer-to-int-cast -Wint-to-pointer-cast` compiles all 640 shared sources and reports
157 unique truncation sites in 16 files, mostly `audio/internal/load.c`, `z_DLF.c`, `__osMalloc_gc.c`, `libu64/runtime.c`, `abi.h`. Silent
narrowing (`u32 x = (uintptr_t)p`) does not warn; it will be found with `-Wconversion` passes and at runtime.

## Asset pipeline for 64-bit (done)

The PSP transform (`OPZ4`) only works when the native asset has the same size as the ROM data. On PC the
first-launch builder chains three steps per native asset:

1. **Stage 1 (`OPZ4`)**: ROM segment → 32-bit native layout (D32, native byte order). This is the PSP format,
   regenerated from the current PSP asset objects into `assets/pc/<version>/asset_transform.z`. The checked-in PSP
   one is stale for `men_scene`: 52 bytes in an unnamed s16 region and one segment address come out byte-swapped.
2. **Texture restore**: texture/TLUT ranges are copied back from the ROM segment, so textures are in N64 byte order.
   Only offsets are stored.
3. **Stage 2 (`OPW1`, `asset_widen.z`)**: D32 → 64-bit layout (D64) with `FILL0`, `FILLFF`, `COPY` (delta-coded
   source offset) and `PTR` (32-bit segmented address written as 8 bytes) ops. No ROM bytes are stored.

`tools/pc_port_assets.py build <version>` (maintainer only, needs `extracted/` and
`make pc-port-reference-objects`):

- Compiles every asset source twice: PSP (`psp-gcc`, ELF, ROM layout) and PC (`-fdata-sections`, COFF).
- Places symbols in ROM order with 64-bit sizes from DWARF, keeping gap spacing, so size-preserving data (textures,
  `Vtx`) keeps its relative layout. Symbols nested in a size-preserving symbol become aliases.
- Resolves `IMAGE_REL_AMD64_ADDR64` relocations to segmented addresses and walks both DWARF type trees in
  parallel to emit ops. Union initializers fill the first member (`Gfx.words`, `SCmdBase`).
- Verifies that ROM → stage 1 → textures → stage 2 equals the PC-compiled reference for all 891 native segments
  (35.4 MiB → 41.3 MiB). The image is 57 MiB including raw audio and messages.
- Writes `asset_transform.z` (245 KB), `asset_widen.z` (398 KB) and `generated.zip`, which holds the asset symbol
  equates (`.set gSunDL, 0x04058A10`) and the asset/message tables. Normal builds restore `generated.zip` and
  never need `extracted/`.

`src/port/pc/oot_pc_asset_builder.c` is plain C + zlib. `tools/tests/test_pc_asset_builder.py` builds it on the
host with ASan/UBSan, runs it over the extracted ROM segments, and checks the 57 MiB image against the Python chain.
It matches. `oot_pc_asset_loader.c` builds the image on first launch if it is missing, then reads it whole into RAM.

Absolute asset symbols link correctly in a 64-bit PE: MinGW reaches them through `.refptr` (`ADDR64`), and ld emits
no base relocations for absolute symbols, so ASLR leaves them intact (tested in a PE run from WSL).

Hardcoded `0x06xxxxxx` literals in game code are rare (the decomp references assets by symbol), so moved assets
are low risk.

Still open, with Phase 2: **linked placeholders**. These are code/overlay textures compiled into the exe as zero
placeholders; the PSP refills them from the ROM via `runtime_patches.z` resolved against the MIPS ELF. PC needs a
PE/COFF resolver. Also, the builder only accepts big-endian `.z64` ROMs.

## Platform layer (`src/port/pc`)

| PSP file | PC replacement |
|---|---|
| `libultra_psp.c` | `libultra_pc.c`: SDL threads, message queues, `osGetTime`, VI state |
| `sched_psp.c`, `oot_psp_renderer.c` | `sched_pc.c`, `oot_pc_renderer.c`: run gfx tasks on the main thread, frame pacing |
| `oot_psp_game.c`, `oot_psp_probe.c` | `oot_pc_game.c`, `oot_pc_main.c`: boot, DMA, SRAM file, fault/assert |
| `oot_psp_asset_loader.c`/`_builder.c` | `oot_pc_asset_loader.c`/`_builder.c`: whole packed file read into memory |
| `gfx/*` | `gfx/gfx_pc.c` (Fast3D: F3DEX2 + S2DEX), `gfx/gfx_opengl.c` (GLSL combiners), `gfx/gfx_sdl.c` |
| `oot_psp_audio_backend.c`, `oot_psp_mixer.c` | Reuse the mixer's portable CPU reference path; `oot_pc_audio.c` feeds an SDL audio stream |
| `oot_psp_controls.c` | `oot_pc_controls.c`: keyboard + SDL GameController, remappable, `controls.ini` |
| `oot_psp_home_menu.c` | `oot_pc_menu.c`: F1 overlay for controls, video and interpolation settings |

### Features carried over

Frame interpolation (higher than 20/30 fps), HUD anchors (widescreen HUD), VisMono, shadow masks, fog projection,
the performance overlay, controls and video settings saved to ini files, and first-boot ROM conversion.

PC adds resolution/fullscreen/vsync/aspect options, internal-resolution scaling and MSAA.

In the Video menu, **4:3** keeps the original view, **16:9** shows more of the
world to either side, and **16:9 Stretch** fills the widescreen viewport with
the original view. Both widescreen modes keep the HUD anchored. The setting
is saved as `aspect` in `video.ini`.


### PSP-only, not carried over

Media Engine/VME offload, DVE TV-out, sleep/resume snapshots, battery meter, intraFont, and the VFPU and GE
code paths.

## Shared-code conditionals

The shared game code has about 476 PSP conditionals in 78 files. Each one is classified as one of:

- **Native data layout** (little-endian asset fields, native pointers in asset data, audio table formats): becomes
  `#if PLATFORM_PSP || PLATFORM_PC`.
- **PSP hardware or memory map** (`0x08800000` RAM ranges, VFPU, GE, ME, `sce*`): stays `PLATFORM_PSP`. If PC needs
  the same behavior, it goes behind a small port API (for example `Port_IsHostPointer()`).

## Phases

0. **Scaffolding** (done): `make pc-port` builds all shared sources for x86-64, SDL2 fetched by
   `tools/pc/fetch_deps.sh`. Exit: every shared object compiles. PC objects currently depend on the PSP snapshot
   restore for generated headers (`PSP_PORT_RUNTIME_GENERATED_ASSET_STAMP`); Phase 1 replaces that.
1. **Assets** (done): COFF/DWARF reference tool, `OPZ4`+`OPW1` transforms, first-launch builder and in-RAM
   loader. Exit met: the image built by the C builder matches the reference byte-for-byte.
2. **Runtime**: libultra/sched/DMA/SRAM, linked-placeholder refill, game arenas above 4 GiB, plus the 64-bit
   truncation fixes and the PSP conditional classification (including object-slot sizes, which must grow for the
   larger 64-bit objects).
   Exit: boots to the title state and runs game logic headless.
3. **Renderer**: Fast3D + OpenGL. Exit: title, file select, Kokiri Forest and the pause menu render correctly.
4. **Audio**: Exit: music and SFX play at the right pitch and tempo.
5. **Features**: menu overlay, remapping, interpolation, widescreen HUD. Exit: PSP feature parity, minus the
   PSP-only items.
