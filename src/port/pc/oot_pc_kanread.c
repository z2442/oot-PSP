/* C version of src/code/kanread.s (MIPS assembly) for the PC port. The index
 * table is extracted from kanread.s at build time (oot_pc_kanread_table.inc). */

#include "ultra64.h"
#include "kanread.h"
#include "font.h"

static const u16 sNonKanjiIndices[] = {
#include "oot_pc_kanread_table.inc"
};

s32 Kanji_OffsetFromShiftJIS(s32 sjis) {
    u32 byte1 = (u32)sjis >> 8;
    u32 byte2 = sjis & 0xFF;

    byte2 -= 0x40;
    if (byte2 >= 0x40) {
        byte2--;
    }
    if (sjis >= 0x8800) {
        byte1 -= 0x88;
        return (0x30A + byte2 + byte1 * 0xBC) * FONT_CHAR_TEX_SIZE;
    }
    byte1 -= 0x81;
    return sNonKanjiIndices[byte2 + byte1 * 0xBC] * FONT_CHAR_TEX_SIZE;
}
