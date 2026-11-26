# Media Engine texture conversion

When the renderer imports an N64 texture, the Media Engine now converts it
while Allegrex keeps interpreting the display list. The ME already runs audio;
texture jobs use the time between audio jobs.

The approach follows mcidclan's
[gu-shared-list sample](https://github.com/mcidclan/psp-media-engine-custom-core/tree/main/samples/gu-shared-list)
(MIT license, copyright (c) 2026 mcidclan): the ME writes data for the GE into
shared memory, and Allegrex controls when the GE may read it.

## What runs where

`import_texture` tries `gfx_import_texture_on_me` after its cache lookups. A
texture qualifies when its conversion goes straight to a swizzled upload:

- power-of-two width and height, no mirroring (no padding or resampling);
- at least 16 bytes per row and 8 rows (the swizzle block size);
- source in main RAM, within the importer limits (32 KiB converted);
- a direct GU list outside an object scope, with the ME worker online.

Every format qualifies: RGBA16/32, IA4/8/16, I4/8 and CI4/8. Everything else
uses the existing Allegrex path unchanged.

For a qualifying texture, Allegrex:

1. reserves the texture's final storage (`texman_prepare_swizzled_copy`) and a
   staging buffer in the per-list vertex arena;
2. writes the source back from its cache and queues a job (CI palettes are
   copied into the job, so a later TLUT change cannot affect it);
3. records the current list address as the job's **gate**, then emits
   `TexSync`, a GE transfer from staging into the texture, `TexSync`,
   `TexFlush`, and the normal bind.

The ME decodes into a private buffer, swizzles into staging and writes staging
back. It has no VFPU, so `gfx_psp_tex_decode` and `gfx_psp_tex_swizzle` are
plain C, compiled with the ME flags (no `-pg`).

## Keeping the GE behind the ME

The GE never runs past a gate whose job has not finished:

- **Batch publication** (12 draws / 220 triangles) moves the stall address
  only up to the oldest unfinished gate, and retries on later draws.
- **Full publication** (`sceGuFinish`, intraFont, list rollover, texture-cache
  fences) first drains the queue. Allegrex runs every job the ME has not
  started itself, oldest first, so a frame never waits for an ME that is busy
  mixing audio. It waits only for jobs the ME is already running.

Either processor can run a job. Each side writes only its own claim word,
tagged with the job's sequence number, so the two cannot both take a job
(`gfx_psp_me_tex.c` describes the protocol). If an ME-owned job does not
finish within 100 ms, Allegrex runs it and stops queueing ME work.

## Memory ownership

- The job ring (`gGfxPspMeTexSharedStorage`) is in `.uncached`, so it is
  loaded from the image and only ever accessed through uncached aliases.
- The ME scratch buffer (`gGfxPspMeTexScratch`) is ME-only.
  `test_psp_me_cache_layout.py` checks that both own whole cache lines.
- Staging is whole-line arena memory. Allegrex invalidates its cache lines for
  staging before queueing.
- Texture storage in RAM (TV output) must own whole cache lines; storage that
  shares a line with a neighbor falls back to the CPU path. VRAM texture
  storage is uncached.
- A CPU upload into storage with a GE transfer still queued in the current
  list fences first (`gfx_psp_me_tex_cpu_write_conflicts`). Otherwise the
  transfer would overwrite the newer contents.

Staging is capped at 512 KiB per list, so texture-heavy frames do not exhaust
the vertex arena and force extra fences. Uploads past the cap use the CPU path.

## ME idle polling

While idle, the ME worker now re-checks its mailboxes about every 1.5 µs
instead of every few cycles. Constant uncached reads keep the shared bus busy
and slow Allegrex; this was measured in mupen-psp's ME renderer. Audio jobs
last milliseconds, so the added pickup latency does not matter.

## Validation and measurement

`tools/tests/test_psp_me_textures.py` compares 3,000 randomized conversions
byte for byte against the actual `import_texture_*` functions. The cases cover
every format, strides, nibble offsets and palettes. It also checks the swizzle
block order, GE command emission, gating, Allegrex takeover, both sides of the
claim race, ring wrap, the staging budget, an offline worker and CPU-write
conflicts.

These are host tests; no hardware timing has been taken. Compare the same
scene and camera with `make psp-port PSP_ZONE_PROFILE=1`. `RENDER_TEX_IMPORT`
should shrink, and `WAIT` shows any time spent waiting for the ME.
Scene loads and animated textures benefit most. Static scenes with a warm
texture cache convert few textures per frame. Check textures, CI palette
animation, TV output, pause/HOME, and suspend/resume.
