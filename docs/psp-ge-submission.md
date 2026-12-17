# PSP GE submission and vertex uploads

The GU backend publishes accumulated rendering commands after **12 draws** or
**220 triangles**, whichever threshold is reached first. A single large draw
publishes immediately. The SDK's `sceGuFinish` publishes any remaining tail
before synchronization, including frames with fewer than twelve draws.

Sprites count as two triangles per quad, regardless of screen coverage.
The ME also posts its cursor after each sprite draw so the GE can start
large overlays while the ME prepares later commands. The driver can pick
up several such draws in one mailbox poll. Allegrex keeps the normal
thresholds to limit kernel calls. Both paths respect pending texture
transfers and object scopes. Call-list contexts use the SDK entry points.

`gfx_psp_submit.c` uses the command encoding and display-list cursor ABI from
[PSPSDK](https://github.com/pspdev/pspsdk/tree/master/src/gu). Backend draw and
inline-allocation calls use these helpers; SDK and intraFont functions retain
their original behavior. The SDK ABI is checked at compile time on PSP.
[PSPSDK's license](PSPSDK-LICENSE.txt) is also included in installable archives.

## Cached arena

Base and fog passes upload into a **2 MiB cached vertex arena**, inspired by
[Sonic-R-PSP's cached frame arena](https://github.com/ghurone/Sonic-R-PSP/blob/main/src/psp/render_gu.c).
Each upload gets its own 64-byte-aligned allocation. Uploads are not written
back one at a time: the arena is a bump allocator, so everything not yet
visible to the GE is the single range since the last publication.
`gfx_psp_submit_publish_vertices` writes that range back with one
`sceKernelDcacheWritebackRange` immediately before the stall address advances:
at the batch threshold, on early ME sprite publication, in `sceGuFinish` (redirected to
`gfx_psp_submit_finish` in the backend), and before intraFont, which publishes
through the SDK. The GE never executes past the stall address, so every draw
still sees its vertices in RAM. A Gerudo Fortress gprof capture measured about
11 µs per per-draw writeback call at roughly 300 draws per frame; publication
batching reduces those kernel calls by about a factor of twelve. Secondary
texture and fog passes retain separate copies, so changing their UVs or alpha
cannot modify a queued base pass.

Anything new that can advance the GE stall address outside
`gfx_psp_submit.c` (another SDK draw/list call, a font library, a call list)
must call `gfx_psp_submit_publish_vertices` first.

`gfx_psp_submit_publish_vertices` also drains queued Media Engine texture
jobs. Batch publication stops short of any GE texture transfer whose job is
still running ([psp-me-textures.md](psp-me-textures.md)).

Arena exhaustion, texture-cache eviction and command-list rollover finish and
synchronize the previous list before recycling storage. Every list restart
restores the current draw buffer, including the spare used by triple buffering.
The command list is now **256 KiB**, since it no longer contains 3D/fog vertex
uploads. The combined command/vertex allocation grows by 256 KiB compared with
the former 2 MiB list. UI and shadow inline data remain uncached.

## Triangle output

Shade-only materials use a separate output loop. It selects textured/untextured
output outside the vertex loop, copies the shade color directly, emits the
appropriate fog stream separately, and updates batch counters once per polygon.
White RGB multipliers and fully opaque alpha multipliers are removed when
preparing material state, so these exact identities do not force character
surfaces through the general output loop.
Multipass materials, color tints, environment/primitive multiplication, LOD color
and independent alpha sources continue through the general emitter. Clipping,
winding, lighting, triangle order and animation timing are unchanged.

The general emitter resolves fixed primitive/environment colors and their
RGB/alpha multipliers once per polygon, then copies that result to its vertices.
Shade and LOD sources retain per-vertex evaluation, including independent shade
or LOD alpha. Corrected material tints keep the original multiplication and
rounding order; texture blend weights and fog remain per vertex.

Fog vertices are generated only after a batch acquires visible fog. Clear
shade batches inspect fog alpha without writing an overlay stream; the general
emitter also skips zero-fog work until the first visible vertex. If fog appears
later in a batch, the earlier transparent overlay vertices are reconstructed
once from the base stream, including secondary alpha for two-texture fog.
Entirely clear batches avoid both fog-buffer construction and its GPU draw.

The shade-copy and general vertex emitters are separate PSP functions so the
compiler cannot inline the full tint/LOD/multipass fallback into the triangle
handler. In the current release build, that handler shrinks from 15,512 to
4,040 bytes and its stack frame from 136 to 80 bytes. The common shade emitter
is 1,248 bytes; the general emitter remains separate. These are compiler output
measurements, not hardware timing results. Triangle order, clipping, batching
and vertex calculations are preserved.

## Validation and measurement

- `tools/tests/test_psp_ge_submit.py` checks command words, both publication
  thresholds, short-frame tails, indexed/native draws, object/call-list behavior,
  cache-line alignment, immutable multipass uploads and fenced rollover.
- `tools/tests/test_psp_triangle_output.py` compares 100,000 randomized output
  cases byte-for-byte with the general emitter, including clipped polygons,
  texture coordinates, surface alpha and both fog vertex formats. Another
  10,000 material cases compare output before and after removing identity
  multipliers, including non-white tints that must retain their multiplication.
  Mixed shade/general batches verify clear-to-fog transitions and transparent
  vertices against eager fog generation, and clear batches leave fog storage
  untouched. `test_psp_zero_fog.py` compares 294,912 material/fog combinations
  against eager emission, including both texture-alpha fog passes.
  Another 50,000 cases compare fixed material colors against per-vertex
  evaluation, including shade/LOD alpha, tint correction, clipped polygons,
  scrolling UVs and two-texture/fog output streams.
- The existing PSP rendering and frame-pacing tests cover the surrounding paths.

For a synthetic workload of 120 small uploaded draws, the old allocation/draw
path needed 240 GE-update calls plus finish. The new path needs 120 cache
writebacks, 10 batched GE updates and finish. That is a call-count model, not an
on-device performance measurement; external SDK/font activity can publish more
often, and large batches reach the triangle threshold sooner.

The requested roughly 40% reduction and 0.9 ms Castle Courtyard gain have not
been measured in this checkout. Compare the same scene, camera, video output
and FPS setting on hardware. `make psp-port PSP_OOTDEBUG=1` enables the existing
`oot-psp-performance.csv` renderer/display-list/submit timing report. Check fog,
shadows, multipass effects, HUD, pause/HOME and LCD/TV transitions as well as FPS.
