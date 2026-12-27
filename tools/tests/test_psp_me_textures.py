#!/usr/bin/env python3
"""Media Engine texture conversion (src/port/psp/gfx/gfx_psp_me_tex.c).

* The shared decoder matches the actual import_texture_* conversions from
  gfx_fast3d.c byte for byte, across formats, strides, nibble offsets and
  palettes.
* The scalar swizzle matches the GE block order of swizzle_fast().
* Job protocol: GE stall gating, Allegrex takeover of unclaimed jobs, both
  sides of the claim race, ring wrap, staging budget, offline workers, GE
  transfer commands and CPU-write conflicts.
"""
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
GFX = ROOT / 'src/port/psp/gfx'
fast3d = (GFX / 'gfx_fast3d.c').read_text()


def function(name):
    match = re.search(r'^(?:static )?[^\n]*\b' + name + r'\([^;]*?\)\s*\{', fast3d, re.M)
    start = match.start()
    return fast3d[start:fast3d.index('\n}', fast3d.index('{', start)) + 2] + '\n'


reference_names = ('gfx_read_texture_source_u8', 'gfx_read_texture_source_be16', 'gfx_texture_row_bytes',
                   'gfx_texture_row', 'gfx_rgba16_to_gu5551', 'gfx_texture_read_4b', 'import_texture_rgba16',
                   'import_texture_rgba32', 'import_texture_ia4', 'import_texture_ia8', 'import_texture_ia16',
                   'import_texture_i4', 'import_texture_i8', 'import_texture_ci4', 'import_texture_ci8')

prelude = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define TARGET_PSP 1
#define GFX_PSP_GE 1
#define GFX_PSP_ME_TEX_TEST 1
#define GFX_PSP_ME_TEX_UNCACHED(addr) ((uintptr_t)(addr))
#define GFX_PSP_ME_TEX_SYNC() ((void)0)
#define GFX_PSP_ME_TEX_PHYSICAL(addr) ((uintptr_t)(addr))
static unsigned meInvalidations;
#define GFX_PSP_ME_TEX_ME_WBINV(addr, size) ((void)(addr), (void)(size), meInvalidations++)
static bool sourceInMainRam = true;
#define GFX_PSP_ME_TEX_IS_MAIN_RAM(addr, size) ((void)(addr), (void)(size), sourceInMainRam)
typedef uint32_t u32;
enum { GU_PSM_5650, GU_PSM_5551, GU_PSM_4444, GU_PSM_8888, GU_PSM_T4, GU_PSM_T8 };
#define GU_DIRECT 0
#define GU_CALL 1
#define G_IM_SIZ_4b 0
#define G_IM_SIZ_8b 1
#define G_IM_SIZ_16b 2
#define G_IM_SIZ_32b 3
#define SCALE_3_8(VAL_) ((VAL_) * 0x24)
#include "psp_texture_manager.h"

/* --- Allegrex/GE environment for the job module --- */
typedef struct { unsigned int* start; unsigned int* current; int parent_context; } GuList;
static unsigned int commands[4096];
static GuList guList = { commands, commands, 0 };
GuList* gu_list = &guList;
int gu_curr_context = GU_DIRECT, gu_object_stack_depth;
static unsigned char arena[1 << 20] __attribute__((aligned(64)));
static size_t arenaUsed;
void* gfx_psp_submit_alloc_vertices(size_t bytes) {
    size_t aligned = (bytes + 63) & ~(size_t)63;
    if (aligned > sizeof(arena) - arenaUsed) return NULL;
    void* result = arena + arenaUsed; arenaUsed += aligned; return result;
}
static unsigned char textureMemory[1 << 20] __attribute__((aligned(64)));
static struct PSP_Texture texture;
static unsigned activeTexture = 7, boundTexture, prepareCalls;
struct PSP_Texture* texman_prepare_swizzled_copy(int w, int h, unsigned int type, unsigned int* id) {
    prepareCalls++;
    texture.location = textureMemory + (prepareCalls % 64) * 16384;
    texture.width = w; texture.height = h; texture.type = type; texture.swizzled = 1;
    *id = activeTexture; return &texture;
}
void texman_bind_tex(unsigned int id) { boundTexture = id; *gu_list->current++ = 0xC2000000U | id; }
enum { CMD_TEXSYNC = 0xCC000000U, CMD_TEXFLUSH = 0xCB000000U, CMD_COPY = 0xEA000000U };
static void sceGuTexSync(void) { *gu_list->current++ = CMD_TEXSYNC; }
static void sceGuTexFlush(void) { *gu_list->current++ = CMD_TEXFLUSH; }
struct Copy { int w, h, srcw, dstw; const void* src; void* dst; };
static struct Copy copies[64]; static unsigned copyCount;
static void sceGuCopyImage(int psm, int sx, int sy, int w, int h, int srcw, void* src, int dx, int dy, int dstw,
                           void* dst) {
    assert(psm == GU_PSM_8888 && !sx && !sy && !dx && !dy && copyCount < 64);
    copies[copyCount++] = (struct Copy){ w, h, srcw, dstw, src, dst };
    *gu_list->current++ = CMD_COPY;
    /* The GE executes the transfer later; the test performs it on demand. */
}
static void run_ge_copies(void) {
    for (unsigned i = 0; i < copyCount; i++)
        memcpy(copies[i].dst, copies[i].src, (size_t)copies[i].w * copies[i].h * 4);
    copyCount = 0;
}
static unsigned scWritebacks, scInvalidations;
static void sceKernelDcacheWritebackRange(const void* p, unsigned int n) { (void)p; (void)n; scWritebacks++; }
static void sceKernelDcacheInvalidateRange(const void* p, unsigned int n) {
    assert(((uintptr_t)p & 63) == 0 && (n & 63) == 0); scInvalidations++;
}
static int onMe; /* the caller is an ME-rendered frame */
static int OotPspMeRender_OnMe(void) { return onMe; }
static uint32_t clockUs;
static uint32_t sceKernelGetSystemTimeLow(void) { return clockUs += 30000; }
'''

reference_env = r'''
/* --- Reference: the actual Allegrex importers from gfx_fast3d.c --- */
#undef GU_PSM_5551
static struct {
    struct { const uint8_t* addr; uint32_t row_stride_bytes; uint32_t source_nibble_offset; } loaded_texture[2];
    const uint8_t* palette;
} rdp;
static uint32_t refWidth, refHeight;
static uint32_t gfx_texture_import_width(int tile) { (void)tile; return refWidth; }
static uint32_t gfx_texture_import_height(int tile) { (void)tile; return refHeight; }
static void gfx_validate_palette_source(const char* context) { (void)context; }
static unsigned char captured[32768]; static size_t capturedBytes; static unsigned capturedType;
static size_t psm_bytes(unsigned type) { return type == GU_PSM_8888 ? 4 : type == GU_PSM_T8 ? 1 : 2; }
static void gfx_upload_texture(int tile, const uint8_t* buf, uint32_t w, uint32_t h, unsigned type) {
    (void)tile; assert(w == refWidth && h == refHeight);
    capturedBytes = w * h * psm_bytes(type); capturedType = type;
    assert(capturedBytes <= sizeof(captured)); memcpy(captured, buf, capturedBytes);
}
#define GU_PSM_5551 1
'''

tests = r'''
static uint32_t rng = 0x12345678;
static uint32_t next_random(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

struct Format { void (*import)(int); uint8_t op, bpp, siz, nibble; unsigned psm, maxTexels; };
static const struct Format formats[] = {
    { import_texture_rgba16, GFX_PSP_TEX_OP_RGBA16, 2, G_IM_SIZ_16b, 0, GU_PSM_5551, 4096 },
    { import_texture_rgba32, GFX_PSP_TEX_OP_COPY, 4, G_IM_SIZ_32b, 0, GU_PSM_8888, 1024 },
    { import_texture_ia4, GFX_PSP_TEX_OP_IA4, 4, G_IM_SIZ_4b, 1, GU_PSM_8888, 8192 },
    { import_texture_ia8, GFX_PSP_TEX_OP_IA8, 2, G_IM_SIZ_8b, 0, GU_PSM_4444, 4096 },
    { import_texture_ia16, GFX_PSP_TEX_OP_IA16, 4, G_IM_SIZ_16b, 0, GU_PSM_8888, 2048 },
    { import_texture_i4, GFX_PSP_TEX_OP_I4, 2, G_IM_SIZ_4b, 1, GU_PSM_4444, 8192 },
    { import_texture_i8, GFX_PSP_TEX_OP_COPY, 1, G_IM_SIZ_8b, 0, GU_PSM_T8, 4096 },
    { import_texture_ci4, GFX_PSP_TEX_OP_CI4, 2, G_IM_SIZ_4b, 1, GU_PSM_5551, 8192 },
    { import_texture_ci8, GFX_PSP_TEX_OP_CI8, 2, G_IM_SIZ_8b, 0, GU_PSM_5551, 4096 },
};

static uint8_t source[80000];
static uint8_t palette[512];
static uint8_t decoded[32768 + 64] __attribute__((aligned(64)));

static void check_decoder(void) {
    unsigned cases = 0;
    for (unsigned round = 0; round < 3000; round++) {
        const struct Format* f = &formats[round % (sizeof(formats) / sizeof(formats[0]))];
        uint32_t w, h;
        do { w = 1U << (next_random() % 8); h = 1U << (next_random() % 8); } while (w * h > f->maxTexels);
        uint32_t nibble = f->nibble ? next_random() & 1 : 0;
        uint32_t rowBytes = gfx_texture_row_bytes(w + nibble, f->siz);
        uint32_t stride = (next_random() & 1) ? 0 : rowBytes + (next_random() % 3) * 8;
        for (size_t i = 0; i < sizeof(source); i++) source[i] = next_random();
        for (size_t i = 0; i < sizeof(palette); i++) palette[i] = next_random();
        rdp.loaded_texture[0].addr = source; rdp.loaded_texture[0].row_stride_bytes = stride;
        rdp.loaded_texture[0].source_nibble_offset = nibble; rdp.palette = palette;
        refWidth = w; refHeight = h;
        f->import(0);

        /* gfx_import_texture_on_me() builds the same descriptor. */
        GfxPspTexDecode d = { source, stride, (uint16_t)w, (uint16_t)h, f->op, (uint8_t)nibble, f->bpp, 0 };
        if (d.stride == 0) d.stride = gfx_psp_tex_source_row_bytes(&d);
        assert(d.stride == (stride ? stride : rowBytes));
        memset(decoded, 0xEE, sizeof(decoded));
        gfx_psp_tex_decode(&d, palette, decoded);
        assert(capturedType == f->psm && capturedBytes == (size_t)w * h * f->bpp);
        if (memcmp(captured, decoded, capturedBytes) != 0) {
            fprintf(stderr, "decoder mismatch: format %u %ux%u nibble %u stride %u\n",
                    (unsigned)(f - formats), w, h, nibble, stride);
            abort();
        }
        assert(decoded[capturedBytes] == 0xEE); /* writes nothing past the image */
        cases++;
    }
    printf("decoder: %u cases match import_texture_* byte for byte\n", cases);
}

static void reference_swizzle(uint8_t* out, const uint8_t* in, uint32_t widthBytes, uint32_t height) {
    for (uint32_t by = 0; by < height / 8; by++)
        for (uint32_t bx = 0; bx < widthBytes / 16; bx++)
            for (uint32_t j = 0; j < 8; j++) {
                memcpy(out, in + (size_t)(by * 8 + j) * widthBytes + bx * 16, 16);
                out += 16;
            }
}

static uint8_t linear[32768] __attribute__((aligned(64)));
static uint8_t swizzled[32768] __attribute__((aligned(64)));
static uint8_t expected[32768] __attribute__((aligned(64)));

static void check_swizzle(void) {
    for (uint32_t wb = 16; wb <= 1024; wb *= 2)
        for (uint32_t h = 8; wb * h <= sizeof(linear); h *= 2) {
            for (uint32_t i = 0; i < wb * h; i++) linear[i] = next_random();
            gfx_psp_tex_swizzle(swizzled, linear, wb, h);
            reference_swizzle(expected, linear, wb, h);
            assert(memcmp(swizzled, expected, wb * h) == 0);
        }
    printf("swizzle: GE block order matches for 16..1024-byte rows\n");
}

/* The texture the GE samples once transfers ran, versus the CPU path. */
static void expect_texture(const GfxPspTexDecode* d, const uint8_t* pal) {
    const uint32_t wb = (uint32_t)d->width * d->bytesPerTexel;
    gfx_psp_tex_decode(d, pal, linear);
    reference_swizzle(expected, linear, wb, d->height);
    assert(memcmp(texture.location, expected, wb * d->height) == 0);
}

static GfxPspTexDecode make_job(uint16_t w, uint16_t h, uint8_t op, uint8_t bpp) {
    GfxPspTexDecode d = { source, 0, w, h, op, 0, bpp, 0 };
    d.stride = gfx_psp_tex_source_row_bytes(&d);
    return d;
}

static void new_list(void) {
    gfx_psp_me_tex_drain(); run_ge_copies();
    gu_list->current = commands; arenaUsed = 0;
    gfx_psp_me_tex_list_reset();
}

static void check_protocol(void) {
    volatile GfxPspMeTexShared* sh = sShared;
    for (size_t i = 0; i < sizeof(source); i++) source[i] = next_random();
    GfxPspTexDecode d = make_job(32, 32, GFX_PSP_TEX_OP_RGBA16, 2);

    /* Offline worker, non-direct contexts and ineligible images keep the CPU path. */
    assert(!gfx_psp_me_tex_upload(&d, NULL, 0, GU_PSM_5551));
    gfx_psp_me_tex_me_online();
    gu_curr_context = GU_CALL; assert(!gfx_psp_me_tex_upload(&d, NULL, 0, GU_PSM_5551));
    gu_curr_context = GU_DIRECT; gu_object_stack_depth = 1;
    assert(!gfx_psp_me_tex_upload(&d, NULL, 0, GU_PSM_5551)); gu_object_stack_depth = 0;
    GfxPspTexDecode bad = make_job(24, 32, GFX_PSP_TEX_OP_RGBA16, 2);
    assert(!gfx_psp_me_tex_upload(&bad, NULL, 0, GU_PSM_5551));      /* not a power of two */
    bad = make_job(4, 32, GFX_PSP_TEX_OP_RGBA16, 2);
    assert(!gfx_psp_me_tex_upload(&bad, NULL, 0, GU_PSM_5551));      /* rows under 16 bytes */
    bad = make_job(32, 4, GFX_PSP_TEX_OP_RGBA16, 2);
    assert(!gfx_psp_me_tex_upload(&bad, NULL, 0, GU_PSM_5551));      /* under 8 rows */
    sourceInMainRam = false; assert(!gfx_psp_me_tex_upload(&d, NULL, 0, GU_PSM_5551)); sourceInMainRam = true;
    assert(prepareCalls == 0 && arenaUsed == 0 && gu_list->current == commands);

    /* ME path: gate before the transfer, ME converts, stall catches up. */
    commands[0] = 0x04000003U; gu_list->current = commands + 1; /* an earlier draw */
    unsigned writebacks = scWritebacks;
    assert(gfx_psp_me_tex_upload(&d, NULL, 0, GU_PSM_5551));
    assert(scWritebacks == writebacks + 1 && scInvalidations == 1); /* source out, staging dropped */
    assert(commands[1] == CMD_TEXSYNC && commands[2] == CMD_COPY && commands[3] == CMD_TEXSYNC &&
           commands[4] == CMD_TEXFLUSH && commands[5] == (0xC2000000U | 7) && boundTexture == 7);
    assert(copyCount == 1 && copies[0].w == 128 && copies[0].h == 4 && copies[0].srcw == 128 &&
           copies[0].dstw == 128 && copies[0].dst == texture.location); /* 2048 bytes as 512-byte rows */
    unsigned* end = gu_list->current;
    assert(gfx_psp_me_tex_stall_limit(end) == commands + 1);
    assert(gfx_psp_me_tex_cpu_write_conflicts(texture.location + 100, 1));
    assert(!gfx_psp_me_tex_cpu_write_conflicts(texture.location + 2048, 64));
    assert(gfx_psp_me_tex_me_poll() == 1 && meInvalidations == 2);
    assert(gfx_psp_me_tex_me_poll() == 0);
    assert(gfx_psp_me_tex_stall_limit(end) == end);
    run_ge_copies(); expect_texture(&d, NULL);
    new_list();
    assert(!gfx_psp_me_tex_cpu_write_conflicts(texture.location + 100, 1));

    /* Full publication takes over a job the ME never reached. */
    assert(gfx_psp_me_tex_upload(&d, NULL, 0, GU_PSM_5551));
    writebacks = scWritebacks;
    gfx_psp_me_tex_drain();
    assert(scWritebacks == writebacks + 1); /* Allegrex wrote its staging back */
    assert(gfx_psp_me_tex_me_poll() == 0);  /* already done: the ME skips it */
    run_ge_copies(); expect_texture(&d, NULL);
    new_list();

    /* Claim race, ME first: it owns the job, so Allegrex must not run it. */
    for (size_t i = 0; i < 512; i++) palette[i] = next_random();
    GfxPspTexDecode ci = make_job(64, 32, GFX_PSP_TEX_OP_CI8, 2);
    assert(gfx_psp_me_tex_upload(&ci, palette, 512, GU_PSM_5551));
    uint32_t seq = sh->control.head - 1;
    volatile GfxPspMeTexJob* job = &sh->jobs[seq & GFX_PSP_ME_TEX_SLOT_MASK];
    memset(palette, 0, sizeof(palette)); /* the job holds its own palette copy */
    job->claimMe = (seq << 2) | GFX_PSP_ME_TEX_CLAIM_OWNED;
    writebacks = scWritebacks;
    gfx_psp_me_tex_drain(); /* waits for the ME, times out, then recovers */
    assert(sMeDisabled && scWritebacks == writebacks + 1);
    run_ge_copies();
    GfxPspTexDecode ciCopy = ci; uint8_t pal[512];
    for (int i = 0; i < 512; i++) pal[i] = job->palette[i];
    expect_texture(&ciCopy, pal);
    assert(!gfx_psp_me_tex_upload(&d, NULL, 0, GU_PSM_5551)); /* unresponsive ME stays disabled */
    sMeDisabled = false;
    new_list();

    /* Claim race, Allegrex first: the ME yields. */
    assert(gfx_psp_me_tex_upload(&d, NULL, 0, GU_PSM_5551));
    seq = sh->control.head - 1; job = &sh->jobs[seq & GFX_PSP_ME_TEX_SLOT_MASK];
    job->claimSc = (seq << 2) | GFX_PSP_ME_TEX_CLAIM_TRYING;
    assert(gfx_psp_me_tex_me_poll() == 0);
    assert(job->claimMe == ((seq << 2) | GFX_PSP_ME_TEX_CLAIM_YIELDED) && job->done != seq);
    gfx_psp_me_tex_drain(); /* re-claims as Allegrex and runs it */
    assert(job->done == seq);
    run_ge_copies(); expect_texture(&d, NULL);
    new_list();

    /* More jobs than slots: the oldest is completed to free its slot; the ME
     * skips sequences it fell behind on. Small images use 128-byte rows. */
    GfxPspTexDecode small = make_job(8, 8, GFX_PSP_TEX_OP_COPY, 2);
    for (unsigned i = 0; i < GFX_PSP_ME_TEX_SLOTS + 5; i++) {
        assert(gfx_psp_me_tex_upload(&small, NULL, 0, GU_PSM_5551));
        assert(sHead - sRetired <= GFX_PSP_ME_TEX_SLOTS);
    }
    assert(copies[0].w == 32 && copies[0].h == 1);
    while (gfx_psp_me_tex_me_poll()) {}
    assert(gfx_psp_me_tex_stall_limit(gu_list->current) == gu_list->current);
    new_list();

    /* Staging budget per list. */
    GfxPspTexDecode big = make_job(128, 64, GFX_PSP_TEX_OP_COPY, 4); /* 32 KiB */
    unsigned accepted = 0;
    while (gfx_psp_me_tex_upload(&big, NULL, 0, GU_PSM_8888)) {
        accepted++;
        gfx_psp_me_tex_me_poll();
        run_ge_copies();
    }
    assert(accepted == GFX_PSP_ME_TEX_STAGING_BUDGET / 32768);
    new_list();
    assert(gfx_psp_me_tex_upload(&big, NULL, 0, GU_PSM_8888)); /* budget resets with the list */

    /* A worker that went offline: batch publication runs the rest itself. */
    gfx_psp_me_tex_me_offline();
    assert(gfx_psp_me_tex_stall_limit(gu_list->current) == gu_list->current);
    assert(!gfx_psp_me_tex_upload(&big, NULL, 0, GU_PSM_8888));
    new_list();
    /* A frame rendered on the ME converts inline: no job, no gate, no
     * Allegrex cache calls, and the GE copy follows immediately. */
    gfx_psp_me_tex_me_online();
    onMe = 1;
    uint32_t head = sh->control.head;
    writebacks = scWritebacks; unsigned invalidations = meInvalidations;
    gu_list->current = commands;
    assert(gfx_psp_me_tex_upload(&d, NULL, 0, GU_PSM_5551));
    assert(sh->control.head == head && scWritebacks == writebacks && meInvalidations == invalidations + 1);
    assert(commands[0] == CMD_TEXSYNC && commands[1] == CMD_COPY && commands[2] == CMD_TEXSYNC &&
           commands[3] == CMD_TEXFLUSH && commands[4] == (0xC2000000U | 7));
    assert(gfx_psp_me_tex_stall_limit(gu_list->current) == gu_list->current);
    run_ge_copies(); expect_texture(&d, NULL);
    gfx_psp_me_tex_me_offline(); /* the ME's own frames do not need the worker flag */
    assert(gfx_psp_me_tex_upload(&d, NULL, 0, GU_PSM_5551));
    run_ge_copies(); expect_texture(&d, NULL);
    onMe = 0;
    new_list();
    printf("protocol: gating, takeover, both claim races, ring wrap, budget, offline worker, conflicts and "
           "inline ME-frame conversion\n");
}

int main(void) {
    check_decoder();
    check_swizzle();
    check_protocol();
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='oot-me-textures-') as directory:
    path = Path(directory)
    module = (GFX / 'gfx_psp_me_tex.c').read_text()
    reference = ''.join(function(name) for name in reference_names)
    (path / 'test.c').write_text(prelude + module + reference_env + reference + tests)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror',
                    '-Wno-unused-function', '-fsanitize=undefined,address', '-I', str(GFX),
                    str(path / 'test.c'), '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True)
