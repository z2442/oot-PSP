#include "oot_pc_effects.h"

#include "gfx.h"
#include "oot_pc_asset_loader.h"
#include "oot_pc_platform.h"
#include <string.h>

const uint8_t* OotPc_PatchSource(const char* name, size_t required) {
    for (size_t i = 0; i < gOotPcExternalAssetCount; i++) {
        const OotPcExternalAsset* asset = &gOotPcExternalAssets[i];
        if (strcmp(asset->name, name) == 0 && required <= asset->vromEnd - asset->vromStart) {
            const uint8_t* data = OotPc_AssetPointer(asset->vromStart, required);
            if (data != NULL) {
                return data;
            }
        }
    }
    OotPc_Fatal("Missing runtime patch source");
}

void OotPc_CopyBytes(void* dst, const uint8_t* src, size_t size) {
    memcpy(dst, src, size);
}

void OotPc_CopyShorts(void* dst, const uint8_t* src, size_t size) {
    for (size_t i = 0; i < size; i++) {
        ((uint8_t*)dst)[i] = src[i ^ 1];
    }
}

void OotPc_CopyWords(void* dst, const uint8_t* src, size_t size) {
    for (size_t i = 0; i < size; i++) {
        ((uint8_t*)dst)[i] = src[i ^ 3];
    }
}

void OotPc_CopyVertices(void* dst, const uint8_t* src, size_t size) {
    for (size_t i = 0; i < size; i += 16) {
        OotPc_CopyShorts((uint8_t*)dst + i, src + i, 12);
        memcpy((uint8_t*)dst + i + 12, src + i + 12, 4);
    }
}

void OotPc_CopyKnots(void* dst, const uint8_t* src, size_t size) {
    for (size_t i = 0; i < size; i += 12) {
        OotPc_CopyShorts((uint8_t*)dst + i, src + i, 8);
        OotPc_CopyWords((uint8_t*)dst + i + 8, src + i + 8, 4);
    }
}

static uint32_t ReadWord(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

void OotPc_CopyCommands(void* dst, const uint8_t* src, size_t size) {
    Gfx* dl = dst;
    for (size_t i = 0; i < size; i += 8, dl++) {
        dl->words.w0 = ReadWord(src + i);
        /* Keep native links to local arrays and gameplay_keep. Dynamic
         * segments (e.g. the carpet vertices) have zero placeholders. */
        if ((src[i] != G_VTX && src[i] != G_SETTIMG) || dl->words.w1 < OOT_PC_LOW_ADDRESS_LIMIT) {
            dl->words.w1 = ReadWord(src + i + 4);
        }
    }
}

#define PATCH_DISPATCH
#include "oot_pc_patches.inc"
