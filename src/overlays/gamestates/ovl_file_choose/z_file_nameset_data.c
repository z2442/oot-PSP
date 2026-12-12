#include "file_select.h"

#include "ultra64.h"
#include "gfx.h"
#include "versions.h"

#if PLATFORM_PC
#include "array_count.h"
#include "oot_pc_asset_loader.h"
#include "oot_pc_platform.h"
#include "segment_symbols.h"
#include <string.h>

DECLARE_ROM_SEGMENT(ovl_file_choose)

/* The PC snapshot supplies zero-filled includes. The original big-endian
 * keyboard and options data lives in the packed NTSC 1.0 overlay. */
Vtx gNameEntryVtx[24];
s16 gCharPageHira[65];
s16 gCharPageKata[65];
s16 gCharPageEng[65];
s16 gNextCharPage[9];
Vtx gOptionsMenuHeadersVtx[16];
Vtx gOptionsMenuSettingsVtx[32];
Vtx gOptionsDividerSoundVtx[4];
Vtx gOptionsDividerZTargetVtx[4];
Vtx gOptionsDividerBrightnessVtx[4];

static void FileSelect_ReadShorts(s16* dst, const u8* src, size_t count) {
    for (size_t i = 0; i < count; i++, src += 2) {
        dst[i] = (s16)((src[0] << 8) | src[1]);
    }
}

static void FileSelect_ReadVertices(Vtx* dst, const u8* src, size_t count) {
    for (size_t i = 0; i < count; i++, src += 16) {
        FileSelect_ReadShorts(dst[i].v.ob, src, 3);
        dst[i].v.flag = (src[6] << 8) | src[7];
        FileSelect_ReadShorts(dst[i].v.tc, src + 8, 2);
        memcpy(dst[i].v.cn, src + 12, 4);
    }
}

void FileSelect_LoadPcData(void) {
    /* baseroms/ntsc-1.0/config.yml and assets/xml/overlays/ovl_file_choose.xml */
    const u8* data = OotPc_AssetPointer((uintptr_t)_ovl_file_chooseSegmentRomStart + 0xEC50, 0x6E0);

    if (data == NULL) {
        OotPc_Fatal("Missing file select overlay data");
    }
    FileSelect_ReadVertices(gNameEntryVtx, data, ARRAY_COUNT(gNameEntryVtx));
    FileSelect_ReadShorts(gCharPageHira, data + 0x180, ARRAY_COUNT(gCharPageHira));
    FileSelect_ReadShorts(gCharPageKata, data + 0x204, ARRAY_COUNT(gCharPageKata));
    FileSelect_ReadShorts(gCharPageEng, data + 0x288, ARRAY_COUNT(gCharPageEng));
    FileSelect_ReadShorts(gNextCharPage, data + 0x30C, ARRAY_COUNT(gNextCharPage));
    FileSelect_ReadVertices(gOptionsMenuHeadersVtx, data + 0x320, ARRAY_COUNT(gOptionsMenuHeadersVtx));
    FileSelect_ReadVertices(gOptionsMenuSettingsVtx, data + 0x420, ARRAY_COUNT(gOptionsMenuSettingsVtx));
    FileSelect_ReadVertices(gOptionsDividerSoundVtx, data + 0x620, ARRAY_COUNT(gOptionsDividerSoundVtx));
    FileSelect_ReadVertices(gOptionsDividerZTargetVtx, data + 0x660, ARRAY_COUNT(gOptionsDividerZTargetVtx));
    FileSelect_ReadVertices(gOptionsDividerBrightnessVtx, data + 0x6A0, ARRAY_COUNT(gOptionsDividerBrightnessVtx));
}
#else
Vtx gNameEntryVtx[] = {
#include "assets/overlays/ovl_file_choose/gNameEntryVtx.inc.c"
};

#if OOT_NTSC
s16 gCharPageHira[] = {
#include "assets/overlays/ovl_file_choose/gCharPageHira.inc.c"
};

s16 gCharPageKata[] = {
#include "assets/overlays/ovl_file_choose/gCharPageKata.inc.c"
};

s16 gCharPageEng[] = {
#include "assets/overlays/ovl_file_choose/gCharPageEng.inc.c"
};

s16 gNextCharPage[] = {
#include "assets/overlays/ovl_file_choose/gNextCharPage.inc.c"
};
#endif

Vtx gOptionsMenuHeadersVtx[] = {
#include "assets/overlays/ovl_file_choose/gOptionsMenuHeadersVtx.inc.c"
};

#if OOT_PAL && PLATFORM_GC
Vtx gOptionsMenuHeadersGERVtx[] = {
#include "assets/overlays/ovl_file_choose/gOptionsMenuHeadersGERVtx.inc.c"
};
#endif

Vtx gOptionsMenuSettingsVtx[] = {
#include "assets/overlays/ovl_file_choose/gOptionsMenuSettingsVtx.inc.c"
};

#if OOT_PAL && PLATFORM_GC
Vtx gOptionsMenuSettingsGERVtx[] = {
#include "assets/overlays/ovl_file_choose/gOptionsMenuSettingsGERVtx.inc.c"
};
#endif

#if OOT_PAL && PLATFORM_N64
Vtx gOptionsMenuBrightnessVtx[] = {
#include "assets/overlays/ovl_file_choose/gOptionsMenuBrightnessVtx.inc.c"
};

Vtx gOptionsMenuLanguageVtx[] = {
#include "assets/overlays/ovl_file_choose/gOptionsMenuLanguageVtx.inc.c"
};

u8 ovl_file_choose_zeros_000640[320] = { 0 };
#endif

Vtx gOptionsDividerSoundVtx[] = {
#include "assets/overlays/ovl_file_choose/gOptionsDividerSoundVtx.inc.c"
};

Vtx gOptionsDividerZTargetVtx[] = {
#include "assets/overlays/ovl_file_choose/gOptionsDividerZTargetVtx.inc.c"
};

Vtx gOptionsDividerBrightnessVtx[] = {
#include "assets/overlays/ovl_file_choose/gOptionsDividerBrightnessVtx.inc.c"
};

#if OOT_PAL && PLATFORM_N64
Vtx gOptionsDividerLanguageVtx[] = {
#include "assets/overlays/ovl_file_choose/gOptionsDividerLanguageVtx.inc.c"
};
#endif

#if OOT_PAL
s16 gCharPageEng[] = {
#include "assets/overlays/ovl_file_choose/gCharPageEng.inc.c"
};
#endif
#endif // PLATFORM_PC
