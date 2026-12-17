# PSP port review and license audit

Date: 2026-12-15
Reviewed commit: `c050b24` (import of `z2442/oot-PSP` commit `afc762c4d1a30a4f71411720be486c035af3de35`)
Scope: host-side review and tests. This is an engineering and provenance review, not legal advice.

## Follow-up remediation (2026-12-15)

- Replaced the Nintendo artwork in `assets/psp/ICON0.PNG` with original artwork.
- Added `docs/psp-third-party-notices.txt` and `docs/COPYING.GPL-2.0.txt` and included
  both files in the installable ZIP.
- Removed the hard-coded SM64 shader-ID special cases from `src/port/psp/gfx/gfx_scegu.c`.
- Rebuilt the package and submitted version 1.0.0 to PSPStore for review.

## Summary

- All 37 host-side test scripts under `tools/tests/` pass after the required host tools are installed.
- The build was not rerun in this review. `test_psp_me_cache_layout.py` checked the existing
  `build/psp-port/ntsc-1.0/oot-psp-port.base.elf` image.
- No game ROM or PSP hardware was available. Gameplay, rendering, audio, save data, sleep/resume,
  VFPU code, GE output and Media Engine timing are not proven on a PSP.
- Two code risks need attention: the Media Engine timeout fallback can overlap two renderers, and
  old Super Mario 64 shader-ID special cases are still active in the PSP backend.
- Several license and notice items are unresolved. Do not publish or redistribute a build as a
  project release until the items in "Required actions" are closed.

## Host-side tests

The tests are standalone Python scripts, not a pytest suite. Run them from the repository root.
Initial run: 34 of 37 passed. The three failures were missing host tools, not test failures:

| Test | Initial cause | Fix used outside the repository |
| --- | --- | --- |
| `test_preprocess_pragmas.py` | `tools/preprocess_pragmas` was not built | `make -C tools preprocess_pragmas` |
| `test_psp_asset_layout.py` | Missing `zlib.h`, `jpeglib.h` and link libraries | Installed zlib and libjpeg-turbo development headers/libraries in `/tmp` |
| `test_psp_me_cache_layout.py` | Missing `psp-nm` and the PSP SDK | Extracted the CI-pinned PSPDEV `v20261001` toolchain in `/tmp` |

The pinned PSPDEV archive matched SHA-256
`a86efe624e770005290919617859e9df24bd8fcd3e364f4587f23ec7364b0acd`.
After these tools were added, **37 of 37 tests passed in 26.8 seconds**.

Required host setup:

- A built `tools/preprocess_pragmas` binary.
- A C compiler with AddressSanitizer and UndefinedBehaviorSanitizer support, plus zlib and
  libjpeg headers and libraries.
- PSPDEV (`psp-nm`, `psp-objdump`, `psp-config`) and `libpspgu.a` for
  `test_psp_me_cache_layout.py`.
- The existing `build/psp-port/ntsc-1.0/oot-psp-port.base.elf` for
  `test_psp_me_cache_layout.py`.

Test coverage limits:

- Most PSP tests compile selected production functions against PSP stubs on the host. They do not
  run the game, the GU backend, the GE hardware, or the Media Engine.
- There is no end-to-end test for the first-boot asset builder and ROM validation, the controls INI
  parser, in-game save files, DVE/TV output (the DVE functions are stubbed), or the full audio
  backend. Hardware behavior and timing need separate tests.
- The CI workflow (`.github/workflows/psp-build.yml`) builds and packages only. It does not run
  `tools/tests/`.

## Code review findings

### 1. Media Engine timeout can leave the ME running beside the CPU renderer

In `src/port/psp/oot_psp_me_render.c:448-497`, a frame that takes longer than 3 seconds calls
`OotPspMeRender_Disable("frame timed out")` and returns immediately. It does not stop the ME, wait
for the ME to leave `gfx_run_body`, or clear the mailbox state. The mailbox stays in
`OOT_PSP_ME_RENDER_RUN`.

After that return, `OotPspMeRender_IsActive()` is false because `sDisabled` is set. Later frames
therefore use the Allegrex renderer. If the ME finishes late, it still writes shared renderer state
and the GE list while Allegrex renders. The fault path is different: a fault jumps back to
`OotPspMeRender_MePoll`, which sets `FAULT` and returns to the ME worker loop. The timeout path has
no equivalent handshake. Host tests do not exercise this timeout path.

Before relying on the documented fallback (`docs/psp-me-render.md`), stop and drain the ME, or keep
it isolated from all renderer state and lists, before CPU rendering starts.

### 2. Old SM64 shader-ID special cases remain active

`src/port/psp/gfx/gfx_scegu.c:1393-1414` still selects blend modes by hard-coded shader IDs from
Super Mario 64 (`mario's eyes`, `peach letter`, `goddard`, `Bowser/Peach Paintings`). The comments
also admit that one case is still broken. These branches are compiled into the Ocarina of Time
backend. If an OoT combiner hashes to one of these IDs, it gets the wrong blend mode. The tests do
not cover these specific branches. Remove the SM64-specific cases, or prove the IDs against OoT
material data.

### 3. Hardware-only behavior is still unverified

The repository's own documents state that real hardware testing is still needed for:

- Media Engine rendering and texture jobs, VFPU code and GE output;
- sleep/wake cycles, audio recovery and backup restore;
- 60 FPS interpolation and frame pacing;
- TV output and DVE routes on Slim and later models.

The earlier PPSSPP boot reached only the missing-ROM setup screen. PPSSPP does not prove the Media
Engine paths. No performance claim in this repository is backed by on-device measurements here.

### 4. Smaller documentation and maintenance points

- `README.md` says CI publishes to the `z2442/oot-PSP` release page, while the workflow uses the
  repository that runs it. Clarify this if the fork is hosted elsewhere.
- The test suite has no single runner or prerequisites section. Several tests slice functions from
  source text, so refactors can break tests for structural reasons even when behavior is unchanged.
- `docs/psp-install.txt:28-29` says no game assets are included, but the EBOOT contains Nintendo
  artwork in `ICON0.PNG` (see below).

The host tests do cover a useful amount of production logic: texture byte order and caches,
combiner decode, clipping and projection, triangle emission, fog, lighting, shadows, GE submission,
texture jobs, frame pacing, video-thread handoff, suspend/restore and cache-line ownership in the
linked image.

## License and provenance audit

### Project code and upstream status

- `zeldaret/oot` has no root `LICENSE` file, no GitHub license metadata, and no license section in
  its README. Its code is a decompilation of Nintendo's copyrighted game.
- `z2442/oot-PSP` also has no root `LICENSE` file and no GitHub license metadata. Its history
  contains the `zeldaret/oot` history, but GitHub reports it as a separate repository, not a fork.
  On 2026-12-15 its `main` branch and `latest` tag both pointed to the imported commit
  `afc762c4d1a30a4f71411720be486c035af3de35`.
- No license grant from the upstream PSP author is recorded for the PSP changes. Missing license
  terms do not grant permission to copy or redistribute those changes. This is unresolved.

### DaedalusX64 / GPL-2.0 code

- Upstream commit [`103f5a0374`](https://github.com/z2442/oot-PSP/commit/103f5a0374) has the title
  "vfpu memcpy from daedalusx64!" and adds `src/port/psp/oot_psp_memory.c`.
  The [DaedalusX64/daedalus](https://github.com/DaedalusX64/daedalus) repository is licensed under
  GPL-2.0 (`copying.txt`).
- Other places reference or credit Daedalus: `oot_psp_probe.c:181`, `oot_psp_dve.c:103`,
  `gfx_scegu.c:2219-2344`, `dvemgr/imports.s:16`, and the credits at `gfx_scegu.c:1039`.
- `oot_psp_me_render.c:4-8` says its handoff, service calls and fault recovery follow mupen-psp's
  Media Engine renderer at `third_party/daedalus-graphics/Source/SysPSP/ME`. No public URL for that
  tree is given, and the extent of copying versus independent implementation is not stated.
- The package includes no GPL-2.0 license text or corresponding-source offer. If any of this code is
  copied or adapted from GPL-2.0 sources, binary distribution needs GPL-2.0 compliance and a
  compatible license for the combined work, or the code must be replaced. This is a blocker.

### Fast3D renderer lineage

- `src/port/psp/gfx/gfx_fast3d.c` contains no Emill/MaikelChan copyright notice. It shares 55 of 59
  function names and 30.6% identical non-empty lines with
  [Emill/n64-fast3d-engine's `gfx_pc.c`](https://github.com/Emill/n64-fast3d-engine/blob/master/gfx_pc.c).
  The home menu also credits "Original SM64 Fast3d renderer: Mr.Neo240" (`gfx_scegu.c:1037`).
  The `z2442/sm64-port` and `mrneo240/sm64-port` repositories have no root license metadata.
- Emill's [`LICENSE.txt`](https://github.com/Emill/n64-fast3d-engine/blob/master/LICENSE.txt) is
  copyright 2020 Emill and MaikelChan. Source redistribution must retain the notice and terms.
  Binary redistribution is not allowed except where the binary contains no assets the distributor
  has no right to distribute; the README states source-only distribution.
- A later [libultraship Fast3D fork](https://github.com/Kenix3/libultraship/blob/main/src/fast/LICENSE.txt)
  uses MIT with the same copyright holders. Which lineage this file came through is not documented.
  Resolve the actual source lineage, add the required notice, and confirm binary redistribution
  rights. The Nintendo icon in the EBOOT also weakens the "no restricted assets" exception.

### Irrlicht clipping code

- `gfx_fast3d.c:1377-1379` states that the clipping code comes from the Irrlicht Engine, copyright
  2002-2006 Nikolaus Gebhardt/Alten Thomas. Irrlicht uses a zlib-style license: the origin must not
  be misrepresented, altered source versions must be marked, and the notice must not be removed
  (see [Irrlicht license](https://irrlicht.sourceforge.io/?page_id=294)).
- The file has a short attribution comment, but the repository and archive contain no full
  Irrlicht notice or license terms. Preserve the complete notice and confirm compliance before
  release.

### PSPSDK and other statically linked libraries

- `docs/PSPSDK-LICENSE.txt` is included in the installable ZIP. It covers the 2005 PSPSDK authors
  listed in the file, including Jesper Svennevid for `gfx_psp_submit.c`.
- `gfx/pspmath.h:4-7` is marked BSD and copyright 2007 Steve Galatis and Christophe Avoinme. Those
  names are not in `docs/PSPSDK-LICENSE.txt`.
- `gfx/psp_texture_manager.c` and `.h` are copyright 2020 Hayden Kowalchuk under BSD-3-Clause. The
  full notice, conditions and disclaimer are not in the package or repository license file.
- The EBOOT links `-ljpeg` and `-lz` (PSPSDK libraries). The archive includes no zlib or libjpeg
  notices. Collect the notices for all code linked into the EBOOT, not only the author's source
  files.

### Media Engine custom core and sample

- The pinned `mcidclan/psp-media-engine-custom-core` revision has an MIT license, copyright 2025
  m-c/d. `docs/psp-install.txt:31-52` (packaged as `README.txt`) reproduces that notice and license.
- `oot_psp_me_render.c` and `gfx_psp_me_tex.c` say they adapt the `gu-shared-list` sample,
  copyright 2026 mcidclan (MIT). That 2026 notice appears in source comments and docs, but the
  packaged README lists only the 2025 m-c/d notice. The sleep/wake sample is also referenced.
  Include both copyright lines and the full MIT notice for the adapted sample code.

### Embedded icon and assets

- `assets/psp/ICON0.PNG` is 25,836 bytes at 144x80. It shows Deku Tree artwork with the Ocarina of
  Time logo. The built `EBOOT.PBP` contains a byte-identical copy in its ICON0 section.
- This is Nintendo artwork, while `docs/psp-install.txt:28-29` says no game assets are included.
  Replace the icon with original, redistributable artwork, or confirm the rights to use it.
- `assets/psp/ntsc-1.0/` holds generated placeholders and conversion metadata, not a ROM. The
  project still needs a user-supplied NTSC 1.0 ROM and remains tied to Nintendo's game content.

## Required actions

1. **Resolve license terms before redistributing.** Ask the upstream PSP author for an explicit
   license and a provenance statement. Resolve the GPL-2.0 Daedalus code (rewrite it or comply with
   GPL-2.0). Confirm the Fast3D lineage and binary rights. Collect all required third-party
   notices. Get a rights decision on the Nintendo decompilation and artwork.
2. **Replace or clear the Nintendo icon** in `assets/psp/ICON0.PNG` and rebuild the EBOOT.
3. **Fix the ME timeout fallback** so the ME cannot keep writing renderer state while Allegrex
   renders. Add a host test for that path.
4. **Review or remove the SM64 shader-ID hacks** in `gfx_scegu.c`.
5. **Run the host tests in CI**, and document the prerequisites in `tools/tests/`.
6. **Test on a real PSP-1000 with a legally dumped ROM.** Check gameplay, audio, save/load,
   sleep/wake, Media Engine rendering, 20/60 FPS and performance. Test TV output on a Slim or later
   model if claimed. The current host tests and PPSSPP boot do not replace these checks.
