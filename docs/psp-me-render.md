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
