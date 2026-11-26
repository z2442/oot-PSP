#ifndef GFX_PSP_ME_TEX_H
#define GFX_PSP_ME_TEX_H

/* Media Engine texture conversion.
 *
 * The approach follows mcidclan's gu-shared-list sample: the ME produces data
 * for the GE in shared memory while Allegrex keeps building its own list and
 * controls when the GE may read it. MIT license, copyright (c) 2026
 * mcidclan; see docs/psp-me-textures.md.
 * https://github.com/mcidclan/psp-media-engine-custom-core/tree/main/samples/gu-shared-list
 *
 * Here the shared product is a swizzled texture. Allegrex reserves its final
 * storage, queues an ME job writing a staging copy and emits a GE transfer
 * into that storage, then continues interpreting. The GE stall address never
 * passes a transfer whose job has not finished. Either processor can execute
 * a job: Allegrex takes over unclaimed jobs whenever it must publish the whole
 * list, so it never waits for an ME that is busy mixing audio. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum GfxPspTexOp {
    GFX_PSP_TEX_OP_COPY,   /* RGBA32 and I8: copy rows of width*bytesPerTexel */
    GFX_PSP_TEX_OP_RGBA16, /* -> 5551 */
    GFX_PSP_TEX_OP_IA4,    /* -> 8888 */
    GFX_PSP_TEX_OP_IA8,    /* -> 4444 */
    GFX_PSP_TEX_OP_IA16,   /* -> 8888 */
    GFX_PSP_TEX_OP_I4,     /* -> 4444 */
    GFX_PSP_TEX_OP_CI4,    /* -> 5551 through a 16-entry big-endian palette */
    GFX_PSP_TEX_OP_CI8,    /* -> 5551 through a 256-entry big-endian palette */
};

typedef struct GfxPspTexDecode {
    const uint8_t* src;
    uint32_t stride; /* bytes between source rows */
    uint16_t width;
    uint16_t height;
    uint8_t op;
    uint8_t nibbleOffset; /* 4-bit formats: first texel's nibble index in a row */
    uint8_t bytesPerTexel; /* output: 1, 2 or 4 */
    uint8_t reserved;
} GfxPspTexDecode;

#define GFX_PSP_ME_TEX_MAX_BYTES 32768U
#define GFX_PSP_ME_TEX_PALETTE_BYTES 512U

/* Pure conversion shared by both processors: no VFPU, kernel or libc calls. */
void gfx_psp_tex_decode(const GfxPspTexDecode* decode, const uint8_t* palette, void* out);
/* GE 16-byte x 8-row block swizzle of an aligned linear image. */
void gfx_psp_tex_swizzle(void* out, const void* in, uint32_t widthBytes, uint32_t height);
/* Bytes of each source row the decoder reads. */
uint32_t gfx_psp_tex_source_row_bytes(const GfxPspTexDecode* decode);

/* Allegrex, inside a direct list. Returns false when the caller must use the
 * synchronous upload path. On success the active texture is reserved, bound
 * and will contain the converted image by the time the GE draws with it. */
bool gfx_psp_me_tex_upload(const GfxPspTexDecode* decode, const uint8_t* palette, uint32_t paletteBytes,
                           unsigned int psm);
/* Highest command-list address the GE may be allowed to execute. */
void* gfx_psp_me_tex_stall_limit(void* cursor);
/* Complete every queued job. Required before the stall address can move to
 * the end of the list (finish, intraFont and other SDK publishers). */
void gfx_psp_me_tex_drain(void);
/* A new direct list has started after a full GE sync. */
void gfx_psp_me_tex_list_reset(void);
/* True if a CPU write to [location, location + size) could be overwritten by
 * a GE transfer still queued in the current list. */
bool gfx_psp_me_tex_cpu_write_conflicts(const void* location, size_t size);

/* Media Engine worker loop. Online/offline bracket the loop; poll runs at
 * most one job and returns nonzero if it did. */
void gfx_psp_me_tex_me_online(void);
void gfx_psp_me_tex_me_offline(void);
int gfx_psp_me_tex_me_poll(void);

#endif
