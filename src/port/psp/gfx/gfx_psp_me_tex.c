/* Media Engine texture conversion; see gfx_psp_me_tex.h and
 * docs/psp-me-textures.md.
 *
 * The shared-memory GE production pattern is adapted from mcidclan's
 * gu-shared-list sample (MIT license):
 * Copyright (c) 2026 mcidclan (m-c/d, m-cid)
 * https://github.com/mcidclan/psp-media-engine-custom-core/tree/main/samples/gu-shared-list
 *
 * This file is built with the ME compiler flags (no -pg). Everything named
 * *_me_* or reached from gfx_psp_me_tex_me_poll runs on the Media Engine: no
 * VFPU, kernel or libc calls there, and no zone-profile stores. */
#include "gfx_psp_me_tex.h"

#ifndef GFX_PSP_ME_TEX_TEST
#include <pspge.h>
#include <pspgu.h>
#include <pspkernel.h>
#include <me-core-mapper/me-lib.h>
#include "gfx_psp_submit.h"
#include "psp_texture_manager.h"
#include "oot_psp_me_render_tu.h"
#define GFX_PSP_ME_TEX_UNCACHED(addr) ((uintptr_t)(addr) | 0x40000000U)
#define GFX_PSP_ME_TEX_SYNC() __asm__ volatile("sync" ::: "memory")
#define GFX_PSP_ME_TEX_ME_WBINV(addr, size) meLibDcacheWritebackInvalidateRange((u32)(addr), (u32)(size))
#endif

#ifndef GFX_PSP_ME_TEX_PHYSICAL
/* Cached, uncached and VRAM aliases of one byte compare equal. */
#define GFX_PSP_ME_TEX_PHYSICAL(addr) ((uintptr_t)(addr) & 0x1FFFFFFFU)
#endif

#define GFX_PSP_ME_TEX_SLOTS 32U
#define GFX_PSP_ME_TEX_SLOT_MASK (GFX_PSP_ME_TEX_SLOTS - 1U)
/* Staging lives in the per-list vertex arena. Cap it so texture-heavy frames
 * (scene loads) do not exhaust the arena and force extra vertex fences. */
#define GFX_PSP_ME_TEX_STAGING_BUDGET (512U * 1024U)
#define GFX_PSP_ME_TEX_MAX_PENDING_DESTS 256U
/* An ME-owned job is actively executing and takes well under 1 ms. */
#define GFX_PSP_ME_TEX_WAIT_TIMEOUT_US 100000U

enum {
    GFX_PSP_ME_TEX_CLAIM_YIELDED = 0,
    GFX_PSP_ME_TEX_CLAIM_TRYING = 1,
    GFX_PSP_ME_TEX_CLAIM_OWNED = 2,
};

/* Each processor writes only its own claim word, tagged with the job sequence
 * so values left over from an older use of the slot never match:
 *   ME:        claimMe = tag|TRYING; sync; read claimSc and seq;
 *              stolen or reused -> claimMe = tag|YIELDED, else tag|OWNED.
 *   Allegrex:  claimSc = tag|TRYING; sync; wait while claimMe == tag|TRYING;
 *              claimMe == tag|OWNED -> ME owns the job, else Allegrex does.
 * The owner publishes done = seq after its output reached RAM. */
typedef struct GfxPspMeTexJob {
    uint32_t seq;
    uint32_t claimMe;
    uint32_t claimSc;
    uint32_t done;
    void* staging;
    uint32_t paletteBytes;
    GfxPspTexDecode decode;
    uint8_t palette[GFX_PSP_ME_TEX_PALETTE_BYTES];
    uint8_t pad[24];
} GfxPspMeTexJob;

typedef struct GfxPspMeTexControl {
    uint32_t head;   /* Allegrex: one past the newest published sequence */
    uint32_t meNext; /* ME: next sequence it will examine */
    uint32_t meOnline;
    uint32_t pad[13];
} GfxPspMeTexControl;

typedef struct GfxPspMeTexShared {
    GfxPspMeTexControl control;
    GfxPspMeTexJob jobs[GFX_PSP_ME_TEX_SLOTS];
} GfxPspMeTexShared;

#if UINTPTR_MAX == UINT32_MAX
_Static_assert(sizeof(GfxPspTexDecode) == 16, "ME texture decode layout changed");
_Static_assert((sizeof(GfxPspMeTexJob) & 63U) == 0, "ME texture jobs must fill whole cache lines");
_Static_assert(sizeof(GfxPspMeTexControl) == 64, "ME texture control must be one cache line");
#endif

/* Accessed only through the uncached alias. The .uncached section is loaded
 * from the image, so neither CPU holds a cached copy of these lines. */
GfxPspMeTexShared gGfxPspMeTexSharedStorage __attribute__((aligned(64), section(".uncached")));
/* ME-private conversion output. Allegrex never touches it, so the ME cache can
 * write these lines back whenever it likes. */
uint8_t gGfxPspMeTexScratch[GFX_PSP_ME_TEX_MAX_BYTES] __attribute__((aligned(64)));
/* Allegrex-private conversion output for jobs it takes over. */
static uint8_t sScTexScratch[GFX_PSP_ME_TEX_MAX_BYTES] __attribute__((aligned(64)));

#define sShared ((volatile GfxPspMeTexShared*)GFX_PSP_ME_TEX_UNCACHED(&gGfxPspMeTexSharedStorage))

/* ------------------------------------------------------------------------ */
/* Conversion, shared by both processors. Byte-for-byte the import_texture_*
 * conversions in gfx_fast3d.c (tools/tests/test_psp_me_textures.py). */

static inline uint16_t gfx_psp_tex_rgba16_to_5551(uint16_t color) {
    return ((color & 0x0001U) << 15) | ((color & 0x003EU) << 9) | ((color & 0x07C0U) >> 1) |
           ((color & 0xF800U) >> 11);
}

static inline uint16_t gfx_psp_tex_be16(const uint8_t* addr, uint32_t offset) {
    return ((uint16_t)addr[offset] << 8) | addr[offset + 1];
}

static inline uint8_t gfx_psp_tex_read_4b(const uint8_t* row, uint32_t texel) {
    return (row[texel >> 1] >> (4 - (texel & 1) * 4)) & 0xF;
}

uint32_t gfx_psp_tex_source_row_bytes(const GfxPspTexDecode* decode) {
    switch (decode->op) {
        case GFX_PSP_TEX_OP_IA4:
        case GFX_PSP_TEX_OP_I4:
        case GFX_PSP_TEX_OP_CI4:
            return ((uint32_t)decode->width + decode->nibbleOffset + 1) >> 1;
        case GFX_PSP_TEX_OP_IA8:
        case GFX_PSP_TEX_OP_CI8:
            return decode->width;
        case GFX_PSP_TEX_OP_RGBA16:
        case GFX_PSP_TEX_OP_IA16:
            return (uint32_t)decode->width * 2;
        default:
            return (uint32_t)decode->width * decode->bytesPerTexel;
    }
}

void gfx_psp_tex_decode(const GfxPspTexDecode* decode, const uint8_t* palette, void* out) {
    const uint32_t width = decode->width;
    const uint32_t height = decode->height;
    const uint32_t nibble = decode->nibbleOffset;
    uint8_t* out8 = out;
    uint16_t* out16 = out;

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = decode->src + (size_t)y * decode->stride;

        switch (decode->op) {
            case GFX_PSP_TEX_OP_COPY: {
                const uint32_t rowBytes = width * decode->bytesPerTexel;
                for (uint32_t x = 0; x < rowBytes; x++) {
                    *out8++ = row[x];
                }
                break;
            }
            case GFX_PSP_TEX_OP_RGBA16:
                for (uint32_t x = 0; x < width; x++) {
                    *out16++ = gfx_psp_tex_rgba16_to_5551(gfx_psp_tex_be16(row, 2 * x));
                }
                break;
            case GFX_PSP_TEX_OP_IA4:
                for (uint32_t x = 0; x < width; x++) {
                    const uint8_t part = gfx_psp_tex_read_4b(row, nibble + x);
                    const uint8_t intensity = (uint8_t)((part >> 1) * 0x24);
                    out8[0] = intensity;
                    out8[1] = intensity;
                    out8[2] = intensity;
                    out8[3] = (part & 1) ? 255 : 0;
                    out8 += 4;
                }
                break;
            case GFX_PSP_TEX_OP_IA8:
                for (uint32_t x = 0; x < width; x++) {
                    const uint16_t intensity = row[x] >> 4;
                    const uint16_t alpha = row[x] & 0xF;
                    *out16++ = (alpha << 12) | (intensity << 8) | (intensity << 4) | intensity;
                }
                break;
            case GFX_PSP_TEX_OP_IA16:
                for (uint32_t x = 0; x < width; x++) {
                    const uint8_t intensity = row[2 * x];
                    out8[0] = intensity;
                    out8[1] = intensity;
                    out8[2] = intensity;
                    out8[3] = row[2 * x + 1];
                    out8 += 4;
                }
                break;
            case GFX_PSP_TEX_OP_I4:
                for (uint32_t x = 0; x < width; x++) {
                    const uint16_t intensity = gfx_psp_tex_read_4b(row, nibble + x);
                    *out16++ = (intensity << 12) | (intensity << 8) | (intensity << 4) | intensity;
                }
                break;
            case GFX_PSP_TEX_OP_CI4:
                for (uint32_t x = 0; x < width; x++) {
                    const uint8_t index = gfx_psp_tex_read_4b(row, nibble + x);
                    *out16++ = gfx_psp_tex_rgba16_to_5551(gfx_psp_tex_be16(palette, index * 2U));
                }
                break;
            case GFX_PSP_TEX_OP_CI8:
                for (uint32_t x = 0; x < width; x++) {
                    *out16++ = gfx_psp_tex_rgba16_to_5551(gfx_psp_tex_be16(palette, row[x] * 2U));
                }
                break;
        }
    }
}

/* Same block order as swizzle_fast() in psp_texture_manager.c, with word
 * copies instead of VFPU quad moves (the ME has no VFPU). */
void gfx_psp_tex_swizzle(void* out, const void* in, uint32_t widthBytes, uint32_t height) {
    const uint32_t widthBlocks = widthBytes / 16;
    const uint32_t heightBlocks = height / 8;
    const uint32_t pitch = widthBytes / 4;
    const uint32_t* ysrc = in;
    uint32_t* dst = out;

    for (uint32_t blocky = 0; blocky < heightBlocks; blocky++) {
        const uint32_t* xsrc = ysrc;
        for (uint32_t blockx = 0; blockx < widthBlocks; blockx++) {
            const uint32_t* src = xsrc;
            for (uint32_t j = 0; j < 8; j++) {
                dst[0] = src[0];
                dst[1] = src[1];
                dst[2] = src[2];
                dst[3] = src[3];
                dst += 4;
                src += pitch;
            }
            xsrc += 4;
        }
        ysrc += pitch * 8;
    }
}

static inline uint32_t gfx_psp_me_tex_output_bytes(const GfxPspTexDecode* decode) {
    return (uint32_t)decode->width * decode->bytesPerTexel * decode->height;
}

static inline uint32_t gfx_psp_me_tex_source_span(const GfxPspTexDecode* decode) {
    return decode->stride * (decode->height - 1U) + gfx_psp_tex_source_row_bytes(decode);
}

/* Copy a job out of uncached memory into a private decode descriptor. */
static void gfx_psp_me_tex_load_job(volatile GfxPspMeTexJob* job, GfxPspTexDecode* decode, uint8_t* palette) {
    const uint32_t paletteBytes = job->paletteBytes;

    decode->src = job->decode.src;
    decode->stride = job->decode.stride;
    decode->width = job->decode.width;
    decode->height = job->decode.height;
    decode->op = job->decode.op;
    decode->nibbleOffset = job->decode.nibbleOffset;
    decode->bytesPerTexel = job->decode.bytesPerTexel;
    decode->reserved = 0;
    for (uint32_t i = 0; i < paletteBytes; i++) {
        palette[i] = job->palette[i];
    }
}

/* ------------------------------------------------------------------------ */
/* Media Engine side. */

void gfx_psp_me_tex_me_online(void) {
    sShared->control.meOnline = 1;
    GFX_PSP_ME_TEX_SYNC();
}

void gfx_psp_me_tex_me_offline(void) {
    sShared->control.meOnline = 0;
    GFX_PSP_ME_TEX_SYNC();
}

static void gfx_psp_me_tex_me_run(volatile GfxPspMeTexJob* job, uint32_t seq) {
    GfxPspTexDecode decode;
    uint8_t palette[GFX_PSP_ME_TEX_PALETTE_BYTES];
    uintptr_t begin;
    uintptr_t end;
    void* staging = job->staging;

    gfx_psp_me_tex_load_job(job, &decode, palette);
    /* Allegrex wrote the source back before queueing; drop any older ME copy.
     * Writeback-invalidate never discards a dirty line some ME owner left. */
    begin = (uintptr_t)decode.src & ~(uintptr_t)63U;
    end = ((uintptr_t)decode.src + gfx_psp_me_tex_source_span(&decode) + 63U) & ~(uintptr_t)63U;
    GFX_PSP_ME_TEX_ME_WBINV(begin, end - begin);

    gfx_psp_tex_decode(&decode, palette, gGfxPspMeTexScratch);
    gfx_psp_tex_swizzle(staging, gGfxPspMeTexScratch, (uint32_t)decode.width * decode.bytesPerTexel,
                        decode.height);
    /* Staging is a whole-line arena allocation the GE reads from RAM. */
    GFX_PSP_ME_TEX_ME_WBINV((uintptr_t)staging, gfx_psp_me_tex_output_bytes(&decode));
    GFX_PSP_ME_TEX_SYNC();
    job->done = seq;
    GFX_PSP_ME_TEX_SYNC();
}

int gfx_psp_me_tex_me_poll(void) {
    volatile GfxPspMeTexShared* shared = sShared;
    const uint32_t head = shared->control.head;
    uint32_t next = shared->control.meNext;

    while ((int32_t)(head - next) > 0) {
        volatile GfxPspMeTexJob* job;
        uint32_t seq;
        uint32_t tag;

        if ((head - next) > GFX_PSP_ME_TEX_SLOTS) {
            next = head - GFX_PSP_ME_TEX_SLOTS;
        }
        seq = next++;
        shared->control.meNext = next;
        job = &shared->jobs[seq & GFX_PSP_ME_TEX_SLOT_MASK];
        if (job->seq != seq || job->done == seq) {
            continue;
        }
        tag = seq << 2;
        job->claimMe = tag | GFX_PSP_ME_TEX_CLAIM_TRYING;
        GFX_PSP_ME_TEX_SYNC();
        if (job->claimSc == (tag | GFX_PSP_ME_TEX_CLAIM_TRYING) || job->seq != seq) {
            job->claimMe = tag | GFX_PSP_ME_TEX_CLAIM_YIELDED;
            GFX_PSP_ME_TEX_SYNC();
            continue;
        }
        job->claimMe = tag | GFX_PSP_ME_TEX_CLAIM_OWNED;
        GFX_PSP_ME_TEX_SYNC();
        gfx_psp_me_tex_me_run(job, seq);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Allegrex side. Only the game thread (the list producer) calls these. */

#ifndef GFX_PSP_ME_TEX_TEST
typedef struct GfxPspMeTexGuDisplayList {
    unsigned int* start;
    unsigned int* current;
    int parent_context;
} GfxPspMeTexGuDisplayList;
extern GfxPspMeTexGuDisplayList* gu_list;
extern int gu_curr_context;
extern int gu_object_stack_depth;
#endif

static bool sInitialized;
static bool sMeDisabled;
static uint32_t sHead;    /* next sequence to assign */
static uint32_t sRetired; /* oldest sequence not known to be done */
static void* sGate[GFX_PSP_ME_TEX_SLOTS];
static size_t sStagingUsed;
static uintptr_t sPendingDestBegin[GFX_PSP_ME_TEX_MAX_PENDING_DESTS];
static uintptr_t sPendingDestEnd[GFX_PSP_ME_TEX_MAX_PENDING_DESTS];
static uint32_t sPendingDestCount;

static void gfx_psp_me_tex_init(void) {
    sHead = sRetired = 1;
    /* Sequence 0 never exists: every slot starts with seq == done == 0. Move
     * the ME cursor before head so it never examines that empty state. */
    sShared->control.meNext = 1;
    GFX_PSP_ME_TEX_SYNC();
    sShared->control.head = 1;
    GFX_PSP_ME_TEX_SYNC();
    sInitialized = true;
}

static inline bool gfx_psp_me_tex_done(uint32_t seq) {
    return sShared->jobs[seq & GFX_PSP_ME_TEX_SLOT_MASK].done == seq;
}

static void gfx_psp_me_tex_sc_run(volatile GfxPspMeTexJob* job, uint32_t seq) {
    GfxPspTexDecode decode;
    uint8_t palette[GFX_PSP_ME_TEX_PALETTE_BYTES];
    void* staging = job->staging;

    gfx_psp_me_tex_load_job(job, &decode, palette);
    gfx_psp_tex_decode(&decode, palette, sScTexScratch);
    gfx_psp_tex_swizzle(staging, sScTexScratch, (uint32_t)decode.width * decode.bytesPerTexel, decode.height);
    /* Earlier arena publications may already have passed this allocation. */
    sceKernelDcacheWritebackRange(staging, gfx_psp_me_tex_output_bytes(&decode));
    job->done = seq;
}

/* Returns true if Allegrex now owns the job. */
static bool gfx_psp_me_tex_sc_claim(volatile GfxPspMeTexJob* job, uint32_t seq) {
    const uint32_t tag = seq << 2;
    uint32_t claim;

    job->claimSc = tag | GFX_PSP_ME_TEX_CLAIM_TRYING;
    GFX_PSP_ME_TEX_SYNC();
    do {
        claim = job->claimMe;
    } while (claim == (tag | GFX_PSP_ME_TEX_CLAIM_TRYING));
    return claim != (tag | GFX_PSP_ME_TEX_CLAIM_OWNED);
}

static void gfx_psp_me_tex_wait(uint32_t seq) {
    volatile GfxPspMeTexJob* job = &sShared->jobs[seq & GFX_PSP_ME_TEX_SLOT_MASK];
    const uint32_t start = sceKernelGetSystemTimeLow();

    while (!gfx_psp_me_tex_done(seq)) {
        if (sceKernelGetSystemTimeLow() - start >= GFX_PSP_ME_TEX_WAIT_TIMEOUT_US) {
            /* The ME stopped mid-job. Produce the texture here and stop
             * queueing work for a processor that no longer answers. */
            sMeDisabled = true;
            gfx_psp_me_tex_sc_run(job, seq);
            return;
        }
    }
}

/* Finish one job, taking it over unless the ME is already executing it. */
static void gfx_psp_me_tex_complete(uint32_t seq) {
    volatile GfxPspMeTexJob* job = &sShared->jobs[seq & GFX_PSP_ME_TEX_SLOT_MASK];

    if (gfx_psp_me_tex_done(seq)) {
        return;
    }
    if (gfx_psp_me_tex_sc_claim(job, seq)) {
        gfx_psp_me_tex_sc_run(job, seq);
        return;
    }
    gfx_psp_me_tex_wait(seq);
}

void gfx_psp_me_tex_drain(void) {
    uint32_t seq;

    if (sRetired == sHead) {
        return;
    }
    /* Take over everything the ME has not started first, oldest first, while
     * the ME keeps working from the same end; then wait for its own jobs. */
    for (seq = sRetired; seq != sHead; seq++) {
        volatile GfxPspMeTexJob* job = &sShared->jobs[seq & GFX_PSP_ME_TEX_SLOT_MASK];

        if (!gfx_psp_me_tex_done(seq) && gfx_psp_me_tex_sc_claim(job, seq)) {
            gfx_psp_me_tex_sc_run(job, seq);
        }
    }
    for (seq = sRetired; seq != sHead; seq++) {
        gfx_psp_me_tex_wait(seq);
    }
    sRetired = sHead;
}

void* gfx_psp_me_tex_stall_limit(void* cursor) {
    while (sRetired != sHead && gfx_psp_me_tex_done(sRetired)) {
        sRetired++;
    }
    if (sRetired != sHead && !sShared->control.meOnline) {
        /* The worker left its loop (suspend or shutdown): nobody else will
         * run the rest, so do it now instead of holding the GE back. */
        gfx_psp_me_tex_drain();
    }
    return sRetired == sHead ? cursor : sGate[sRetired & GFX_PSP_ME_TEX_SLOT_MASK];
}

void gfx_psp_me_tex_list_reset(void) {
    /* Lists restart only after a finish (which drains) and a full GE sync, so
     * every queued transfer has executed and its staging may be recycled. */
    gfx_psp_me_tex_drain();
    sStagingUsed = 0;
    sPendingDestCount = 0;
}

bool gfx_psp_me_tex_cpu_write_conflicts(const void* location, size_t size) {
    const uintptr_t begin = GFX_PSP_ME_TEX_PHYSICAL(location);
    const uintptr_t end = begin + size;

    for (uint32_t i = 0; i < sPendingDestCount; i++) {
        if (begin < sPendingDestEnd[i] && sPendingDestBegin[i] < end) {
            return true;
        }
    }
    return false;
}

#ifndef GFX_PSP_ME_TEX_IS_MAIN_RAM
static bool gfx_psp_me_tex_is_main_ram(const void* addr, uint32_t size) {
    const uintptr_t physical = (uintptr_t)addr & 0x1FFFFFFFU;

    return physical >= 0x08000000U && physical < 0x0C000000U && size <= 0x0C000000U - physical;
}
#define GFX_PSP_ME_TEX_IS_MAIN_RAM(addr, size) gfx_psp_me_tex_is_main_ram(addr, size)
#endif

/* The swizzled image is contiguous: copy it as rows of 8888 pixels. Sizes are
 * powers of two >= 128 bytes, so 512-byte rows fit everything >= 512. */
static void gfx_psp_me_tex_emit_copy(const uint8_t* src, uint8_t* dst, uint32_t size) {
    const uint32_t rowBytes = size >= 512U ? 512U : 128U;
    const uint32_t widthPixels = rowBytes / 4U;
    uint32_t rows = size / rowBytes;

    while (rows != 0) {
        const uint32_t count = rows > 512U ? 512U : rows;

        sceGuCopyImage(GU_PSM_8888, 0, 0, (int)widthPixels, (int)count, (int)widthPixels, (void*)src, 0, 0,
                       (int)widthPixels, dst);
        src += count * rowBytes;
        dst += count * rowBytes;
        rows -= count;
    }
}

bool gfx_psp_me_tex_upload(const GfxPspTexDecode* decode, const uint8_t* palette, uint32_t paletteBytes,
                           unsigned int psm) {
    const uint32_t widthBytes = (uint32_t)decode->width * decode->bytesPerTexel;
    const uint32_t height = decode->height;
    const uint32_t size = widthBytes * height;
    volatile GfxPspMeTexJob* job;
    struct PSP_Texture* texture;
    unsigned int textureId;
    uint32_t seq;
    void* staging;

    if (sMeDisabled || gu_curr_context != GU_DIRECT || gu_object_stack_depth != 0) {
        return false;
    }
    /* A Media Engine frame converts inline; otherwise the worker must be up. */
    if (!OotPspMeRender_OnMe() && !sShared->control.meOnline) {
        return false;
    }
    /* Only the swizzled power-of-two path; padding, mirroring and resampling
     * stay on Allegrex. */
    if (widthBytes < 16 || (widthBytes & (widthBytes - 1)) || height < 8 || (height & (height - 1)) ||
        (decode->width & (decode->width - 1)) || size > GFX_PSP_ME_TEX_MAX_BYTES ||
        paletteBytes > GFX_PSP_ME_TEX_PALETTE_BYTES ||
        !GFX_PSP_ME_TEX_IS_MAIN_RAM(decode->src, gfx_psp_me_tex_source_span(decode))) {
        return false;
    }
    if (sStagingUsed + size > GFX_PSP_ME_TEX_STAGING_BUDGET ||
        sPendingDestCount == GFX_PSP_ME_TEX_MAX_PENDING_DESTS) {
        return false;
    }
    if (!sInitialized) {
        gfx_psp_me_tex_init();
    }
    if (sHead - sRetired >= GFX_PSP_ME_TEX_SLOTS) {
        gfx_psp_me_tex_complete(sRetired);
        sRetired++;
    }

    staging = gfx_psp_submit_alloc_vertices(size);
    if (staging == NULL) {
        return false;
    }
    texture = texman_prepare_swizzled_copy(decode->width, height, psm, &textureId);
    if (texture == NULL) {
        return false;
    }

    if (OotPspMeRender_OnMe()) {
        /* Already on the ME (rendering a frame): convert now. The source was
         * published at the frame handoff; only staging must reach RAM. */
        gfx_psp_tex_decode(decode, palette, gGfxPspMeTexScratch);
        gfx_psp_tex_swizzle(staging, gGfxPspMeTexScratch, widthBytes, height);
        GFX_PSP_ME_TEX_ME_WBINV((uintptr_t)staging, size);
        sceGuTexSync();
        gfx_psp_me_tex_emit_copy(staging, texture->location, size);
        sceGuTexSync();
        sceGuTexFlush();
        texman_bind_tex(textureId);
        sStagingUsed += (size + 63U) & ~(size_t)63U;
        return true;
    }

    /* The ME reads the source from RAM; publish any game-side writes. Drop
     * Allegrex's lines over staging so none can be evicted over ME output. */
    sceKernelDcacheWritebackRange(decode->src, gfx_psp_me_tex_source_span(decode));
    sceKernelDcacheInvalidateRange(staging, size);

    seq = sHead;
    job = &sShared->jobs[seq & GFX_PSP_ME_TEX_SLOT_MASK];
    job->staging = staging;
    job->paletteBytes = paletteBytes;
    job->decode.src = decode->src;
    job->decode.stride = decode->stride;
    job->decode.width = decode->width;
    job->decode.height = decode->height;
    job->decode.op = decode->op;
    job->decode.nibbleOffset = decode->nibbleOffset;
    job->decode.bytesPerTexel = decode->bytesPerTexel;
    for (uint32_t i = 0; i < paletteBytes; i++) {
        job->palette[i] = palette[i];
    }
    job->seq = seq;
    GFX_PSP_ME_TEX_SYNC();
    sShared->control.head = seq + 1;
    GFX_PSP_ME_TEX_SYNC();
    sHead = seq + 1;

    /* Nothing from here on may execute before the job completes. */
    sGate[seq & GFX_PSP_ME_TEX_SLOT_MASK] = gu_list->current;
    sceGuTexSync();
    gfx_psp_me_tex_emit_copy(staging, texture->location, size);
    sceGuTexSync();
    sceGuTexFlush();
    texman_bind_tex(textureId);

    sStagingUsed += (size + 63U) & ~(size_t)63U;
    sPendingDestBegin[sPendingDestCount] = GFX_PSP_ME_TEX_PHYSICAL(texture->location);
    sPendingDestEnd[sPendingDestCount] = sPendingDestBegin[sPendingDestCount] + size;
    sPendingDestCount++;
    return true;
}
