# Media Engine rendering

The standard `make psp-port` build (`build/psp-port/`) has the Media Engine
interpret the display list of frame N while Allegrex runs game logic for frame
N+1, the same overlap the N64 has between its CPU and RSP. `PSP_ME_RENDER=0`
opts out (built into `build/psp-port-no-me-render/`); it is also off
automatically for `PSP_AUDIO_MEDIA_ENGINE=0` and `PSP_ENABLE_GPROF=1` builds.

The design follows mupen-psp's Media Engine renderer. The shared GE list
production follows mcidclan's
[gu-shared-list sample](https://github.com/mcidclan/psp-media-engine-custom-core/tree/main/samples/gu-shared-list)
(MIT license, copyright (c) 2026 mcidclan).

## Renderer instructions in local RAM

At boot and after wake, the worker reserves 192 KiB on its ME-local stack for
the renderer. The linker groups renderer instructions into a contiguous part
of the ordinary PRX text section. The ME copies that range once, rebases
internal MIPS J and JAL destinations, writes back the data cache and invalidates
the instruction cache before the first call. Relative branches keep their
original offsets. Calls outside the range and global data still use main RAM.
The Allegrex fallback always runs the original code.

The interpreter uses branch dispatch because absolute switch tables would
jump back into main RAM. The ME build also disables the eight-entry native
mesh cache. In Hyrule Field the lookup and fallback work cost more than the
cache saved. These changes leave the scene geometry and LCD resolution intact.

Run `python3 tools/tests/test_psp_me_cache_layout.py` after a PSP build to
check the renderer size and entry point. The ME uses the original code if a
custom build exceeds the reserved space.

## Visibility of animated models

For selected opaque flex skeletons, the game records a bounds command after
setting segment D. Joint updates, limb callbacks, focus positions and shadows
run normally. Each render pass reads the same interpolated matrices used by
the vertex transform. It skips the model commands only if every transformed
limb sphere is completely outside a common side of the current frustum.
The Gerudo guard's glaive uses a separate radius so the guard remains in
view when the blade crosses a screen edge.

The radius supplied to `SkelAnime_DrawFlexOpaBounded` covers all vertices in
local model units, including alternate heads and accessories. Only use this
path for self-contained geometry with load-only segment D transforms. Keep
the ordinary draw call for models that change projection or leave state
needed by a later display list. After changing meshes or limb order, run
`python3 tools/tests/test_psp_flex_bounds.py` against the extracted NTSC 1.0
objects. The test checks asset bounds and matrix slots and exercises the
plane test with randomized poses.

## Frame flow

1. The game builds frame N in `gGfxPools[N & 1]` and submits it.
   `Sched_Notify` captures the segment table and the interpolation sample
   pair, then queues the task for the **render driver thread** (priority 0x1f)
   and returns. It does not send the completion message yet.
2. The game runs frame N+1. `Graph_TaskSet00` waits for N's completion message
   before submitting N+1, as it always has.
3. The driver paces and renders each pass:
   - On Allegrex, `gfx_run` starts the GU list.
   - The driver writes back its whole data cache and hands `gfx_run_body` to
     the ME.
   - Allegrex finishes the list and presents it.
4. After the last pass the driver posts the completion message.

Audio tasks bypass the queue. Null and JPEG tasks queue behind frames to keep
their order.

## What runs on the ME, and what goes back to Allegrex

The ME runs the interpreter body: command decoding, transforms, lighting,
clipping, combiner setup and texture conversion. It writes the GE commands
uncached into the list. It has no kernel, VFPU or coherent cache:

| Need | On the ME |
|---|---|
| VFPU transform, clip, cross product, light direction, matrix multiply, memcpy, swizzle | Scalar C paths. `test_psp_vertex_pipeline.py` compares them with the interpreted assembly |
| GE stall updates at 12 draws, 220 triangles or a sprite draw | Posted in the mailbox; the driver applies them (polled every 100 µs) |
| List rollover, texture-cache fences, arena exhaustion, VisMono | `OotPspMeRender_CallMain`: blocking calls on Allegrex, with both caches published around them |
| Cache maintenance | me-core range operations; invalidation always writes back first |
| Texture stores to VRAM or texture RAM | Staged in the vertex arena, then copied by a queued GE transfer |
| Stack buffers | The ME stack is ME-local memory below physical 4 MiB, not main RAM. Address checks that accept only main RAM (`texman_buffer_is_readable`) also accept that range on the ME. The GE must never read a stack buffer |
| Logging, `abort`, `assert` | Logs are dropped and counted. Failures return to the ME loop, and Allegrex disables ME rendering |

While ME rendering is active, AudioGen builds and mixes each synthesis job
on Allegrex in parallel with display-list translation. This applies at both
frame rates. The ME still checks for pending audio commands every 256
display-list commands and while waiting on Allegrex. With ME rendering
disabled, eligible synthesis jobs run on the ME as before.

## Memory rules

- **Isolated renderer data.** `tools/psp_me_render_ld.py` puts every writable
  section of the renderer objects and libpspgu into `.merender.data` and
  `.merender.bss`, aligned to 64 bytes at both ends. No renderer line can carry
  stale game bytes, or the reverse. `test_psp_me_cache_layout.py` checks the
  linked image.
- **Handoffs.** Both processors write back and invalidate their whole data
  cache at every handoff.
- **Facade waits.** Every renderer entry point other threads use waits for the
  driver to go idle (`OotPspRenderer_WaitIdle`). The same wait runs before a
  game state is destroyed, before JPEG decoding, and before DMA transfers of
  4 KiB or more (object, room and skybox loads). Link's per-tick animation
  DMA does not wait.
- **Interpolation history.** It has three buffers, so the game can record tick
  N+1 while the ME resolves N against N-1.
- **Depth reads.** Lens flare and light visibility read the depth buffer
  without a fence, as N64 code reads the Z-buffer.

## Known limits

- **Shared memory.** Game code that changes data an in-flight frame still
  reads draws with the new data, as on the N64. With 60 FPS interpolation that
  window spans the whole tick instead of one RSP task.
- **Slower interpreter.** The ME runs scalar math at the same 333 MHz. One
  frame takes longer on the ME than on Allegrex; the gain is overlap. If the
  render passes take longer than the tick, the game waits at
  `Graph_TaskSet00`.
- **Faults and timeouts.** An ME fault, or a frame over 3 s, prints
  `oot-psp ME render disabled` and falls back to Allegrex rendering. Renderer
  state may be partly updated at that point.
- **Unverified on hardware.** VRAM writes from the ME are avoided entirely,
  rather than relied on.

## Testing on hardware

Compare the two `EBOOT.PBP`s in the same scenes, at 20 and 60 FPS:

- Hyrule Field;
- Kakariko, which has JPEG backgrounds;
- room transitions and boss rooms;
- the pause menu and HOME menu;
- sleep and resume.

Listen for audio dropouts. Watch the log for `ME render disabled`.
`PSP_ZONE_PROFILE=1` works in both builds. In the ME build, renderer zones
come only from the Allegrex parts, and `WAIT` includes time spent in
`Graph_TaskSet00` waiting for the ME.

### Four-scene refresh test

The normal `make psp-port` PRX and EBOOT exclude the benchmark. Build the
test PRX separately with `make -j8 psp-port-bench`. This target produces
no EBOOT. Place matching game assets and video.ini in the benchmark
directory. With host0 mounted at the repository root, 60 FPS and VSync
enabled, and the PSP using its LCD, run the following commands.

```sh
pspsh -e 'cd host0:/build/psp-bench/ntsc-1.0/'
pspsh -e 'ldstart host0:/build/psp-bench/ntsc-1.0/oot-psp-bench.prx --fps-bench'
python3 tools/psp_fps_bench.py
```

The argument starts a single four-scene in-memory debug game with 240 simulation
ticks per scene. It visits Kakariko Village, Gerudo Fortress, daytime
Castle Town Market as child Link, and Hyrule Field. Omit the argument to
start the normal game. After Hyrule Field the PSP returns to the title screen
automatically. Start the reader promptly to capture the first scene.

The reader skips scene changes and warmup, then counts display refreshes
between triple-buffer submissions. It exits unsuccessfully for missed
refreshes, extra submissions, a failed buffer switch, less than 360 sampled
refreshes in any scene, or a simulation count more than two ticks from
one tick per three refreshes. It checks the previous queued framebuffer
against actual scanout before the next submission. It also samples scene pixels for color changes between buffers.
Confirm animated poses and visual correctness separately. Avoid taking screenshots during timed runs.
