#include "oot_pc_effects.h"

#include "gfx.h"
#include "oot_pc_asset_loader.h"
#include <string.h>

static uint32_t ReadWord(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* The generated overlay includes contain placeholders. The packed image
 * retains the original big-endian overlays on both Windows and Vita. */
void OotPc_LoadEffect(const char* name, size_t offset, const OotPcEffectBlock* blocks, size_t count) {
    const uint8_t* data = NULL;
    size_t size = 0;

    for (size_t i = 0; i < gOotPcExternalAssetCount; i++) {
        const OotPcExternalAsset* asset = &gOotPcExternalAssets[i];

        if (strcmp(asset->name, name) == 0) {
            size = asset->vromEnd - asset->vromStart;
            data = OotPc_AssetPointer(asset->vromStart, size);
            break;
        }
    }
    if (data == NULL || size < 24) {
        return;
    }

    /* The relocation footer starts with text and data sizes. Oceff puts a
     * 32-byte ActorProfile first. Arrow overlays put their textures first. */
    size_t footer = ReadWord(data + size - 4);
    if (footer < 24 || footer > size) {
        return;
    }
    size_t textSize = ReadWord(data + size - footer);
    size_t dataSize = ReadWord(data + size - footer + 4);
    if (textSize > size - footer || dataSize > size - footer - textSize || dataSize < offset) {
        return;
    }
    data += textSize + offset;
    dataSize -= offset;

    for (size_t i = 0; i < count; i++) {
        const OotPcEffectBlock* block = &blocks[i];
        size_t stride = block->type == EFFECT_TEXTURE ? 1 : block->type == EFFECT_VERTICES ? 16 : 8;

        if (block->count > dataSize / stride) {
            return;
        }
        if (block->type == EFFECT_TEXTURE) {
            memcpy(block->destination, data, block->count);
        } else if (block->type == EFFECT_VERTICES) {
            Vtx* vertices = block->destination;

            for (size_t j = 0; j < block->count; j++) {
                const uint8_t* src = data + j * stride;
                uint8_t* dst = (uint8_t*)&vertices[j];

                /* Six big-endian halfwords followed by four color bytes. */
                for (size_t k = 0; k < 12; k++) {
                    dst[k] = src[k ^ 1];
                }
                memcpy(dst + 12, src + 12, 4);
            }
        } else {
            Gfx* dl = block->destination;

            for (size_t j = 0; j < block->count; j++) {
                const uint8_t* src = data + j * stride;

                dl[j].words.w0 = ReadWord(src);
                /* Keep the compiled native pointers, including gameplay_keep
                 * texture references and the second batch of Wipe vertices. */
                if (src[0] != G_VTX && src[0] != G_SETTIMG) {
                    dl[j].words.w1 = ReadWord(src + 4);
                }
            }
        }
        data += block->count * stride;
        dataSize -= block->count * stride;
    }
}
