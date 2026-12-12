/* Port API entry points the PC build does not implement yet, and N64-only
 * symbols the shared code still references. Each block names the phase
 * (docs/pc-port.md) that replaces it. */

#include "ultra64.h"
#include "attributes.h"
#include "audiomgr.h"
#include "array_count.h"
#include "sfx.h"
#include "audio.h"
#include "seqcmd.h"
#include "sys_ucode.h"
#include "oot_psp_renderer.h"
#include "oot_psp_video.h"
#include "oot_pc_platform.h"

#include <string.h>

/* The asset snapshot uses N64 word and matrix sizes even on LP64 hosts. */
_Static_assert(sizeof(s32) == 4 && sizeof(u32) == 4 && sizeof(Mtx) == 64 && sizeof(Gfx) == 16,
               "Unexpected PC asset layout");

/* --- libc functions newlib provides on the PSP but the MinGW CRT does not --- */

#ifndef __APPLE__
void bcopy(const void* src, void* dst, unsigned int size) {
    memmove(dst, src, size);
}

void bzero(void* dst, unsigned int size) {
    memset(dst, 0, size);
}
#endif

/* --- RSP microcode: the PC never runs RSP tasks; only the symbols remain --- */

static u64 sDummyUCode[2] __attribute__((aligned(16)));

u64 gspS2DEX2d_fifoTextStart[1] __attribute__((aligned(16)));
u64 gspS2DEX2d_fifoTextEnd[1] __attribute__((aligned(16)));
u64 gspS2DEX2d_fifoDataStart[1] __attribute__((aligned(16)));
u64 gspS2DEX2d_fifoDataEnd[1] __attribute__((aligned(16)));
u64 aspMainTextStart[1] __attribute__((aligned(16)));
u64 aspMainTextEnd[1] __attribute__((aligned(16)));
u64 aspMainDataStart[1] __attribute__((aligned(16)));
u64 aspMainDataEnd[1] __attribute__((aligned(16)));
u64 njpgdspMainTextStart[1] __attribute__((aligned(16)));
u64 njpgdspMainTextEnd[1] __attribute__((aligned(16)));
u64 njpgdspMainDataStart[1] __attribute__((aligned(16)));
u64 njpgdspMainDataEnd[1] __attribute__((aligned(16)));

u64* SysUcode_GetUCodeBoot(void) {
    return sDummyUCode;
}

size_t SysUcode_GetUCodeBootSize(void) {
    return sizeof(sDummyUCode);
}

u64* SysUcode_GetUCode(void) {
    return sDummyUCode;
}

u64* SysUcode_GetUCodeData(void) {
    return sDummyUCode;
}

/* --- JPEG room backgrounds (Phase 3) --- */

s32 OotPc_JpegDecode(UNUSED void* data, UNUSED void* zbuffer) {
    return -1;
}
