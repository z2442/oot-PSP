/* First-launch conversion of the user's ROM into the PC asset image.
 *
 * Per asset (see tools/pc_port_assets.py and docs/pc-port.md):
 *   raw assets     copied from the decompressed ROM segment
 *   native assets  stage 1 (OPZ4): ROM -> 32-bit native layout (byte order)
 *                  texture ranges restored from the ROM segment (N64 order)
 *                  stage 2 (OPW1): 32-bit -> 64-bit native layout
 * Plain C + zlib, no platform calls, so it can be tested on the host. */

#include "oot_pc_asset_loader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#define ROM_SIZE 0x02000000U
#define ROM_CRC32 0xCD16C529U
#define DMADATA_OFFSET 0x7430U
#define DMADATA_COUNT 1510U
#define OPZ4_ZERO_SELECTOR 56U
#define OPZ4_MAPPED_SELECTOR 57U

enum { OPW_FILL0, OPW_FILLFF, OPW_COPY, OPW_PTR };

typedef struct DmaEntry {
    uint32_t vromStart;
    uint32_t vromEnd;
    uint32_t romStart;
    uint32_t romEnd;
} DmaEntry;

typedef struct Cursor {
    const uint8_t* data;
    const uint8_t* end;
} Cursor;

static uint32_t ReadLe32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t ReadBe32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int ReadVarint(Cursor* c, uint64_t* out) {
    uint64_t value = 0;
    int shift = 0;

    while (c->data < c->end && shift < 64) {
        uint8_t byte = *c->data++;

        value |= (uint64_t)(byte & 0x7F) << shift;
        if (!(byte & 0x80)) {
            *out = value;
            return 1;
        }
        shift += 7;
    }
    return 0;
}

static void Report(OotPcAssetProgressFn progress, uint32_t permille, const char* status, int isError) {
    if (progress != NULL) {
        progress(permille, status, isError);
    }
}

size_t OotPc_PackedSize(void) {
    const OotPcExternalAsset* last = &gOotPcExternalAssets[gOotPcExternalAssetCount - 1];

    return last->fileOffset + (last->vromEnd - last->vromStart);
}

/* Inflates one per-asset block: header words, then zlib data. */
static uint8_t* InflateBlock(Cursor* c, size_t headerWords, uint32_t* header) {
    uint32_t payloadSize;
    uint32_t compressedSize;
    uLongf inflated;
    uint8_t* payload;
    size_t i;

    if ((size_t)(c->end - c->data) < (headerWords + 1) * 4) {
        return NULL;
    }
    for (i = 0; i < headerWords; i++) {
        header[i] = ReadLe32(c->data + i * 4);
    }
    payloadSize = header[headerWords - 1];
    compressedSize = ReadLe32(c->data + headerWords * 4);
    c->data += (headerWords + 1) * 4;
    if ((size_t)(c->end - c->data) < compressedSize) {
        return NULL;
    }
    payload = malloc(payloadSize != 0 ? payloadSize : 1);
    inflated = payloadSize;
    if (payload == NULL || uncompress(payload, &inflated, c->data, compressedSize) != Z_OK ||
        inflated != payloadSize) {
        free(payload);
        return NULL;
    }
    c->data += compressedSize;
    return payload;
}

/* Stage 1 (OPZ4): in place over the ROM segment, as oot_psp_asset_builder.c does. */
static int ApplyStage1(Cursor* c, const uint8_t* permutations, uint32_t permutationCount, size_t assetIndex,
                       uint8_t* data, size_t size) {
    /* OPZ4 block header: index, size, payload size; compressed size follows. */
    uint32_t header[3];
    uint8_t* payload;
    const uint8_t* selectors;
    const uint8_t* mappings;
    size_t selectorCount = (size + 7) / 8;
    size_t mappedCount = 0;
    size_t mappedCursor = 0;
    uint8_t* source;
    size_t block;
    int ok = 0;

    payload = InflateBlock(c, 3, header);
    if (payload == NULL) {
        return 0;
    }
    if (header[0] != assetIndex || header[1] != size || header[2] < selectorCount) {
        free(payload);
        return 0;
    }
    selectors = payload;
    mappings = payload + selectorCount;
    mappedCount = (header[2] - selectorCount) / 5;
    source = malloc(size);
    if (source == NULL) {
        free(payload);
        return 0;
    }
    memcpy(source, data, size);

    for (block = 0; block < selectorCount; block++) {
        size_t offset = block * 8;
        size_t blockSize = (size - offset) < 8 ? size - offset : 8;
        uint8_t selector = selectors[block];
        size_t i;

        if (selector < permutationCount) {
            const uint8_t* mapping = permutations + selector * 8;

            if (blockSize != 8) {
                goto done;
            }
            for (i = 0; i < 8; i++) {
                data[offset + i] = source[offset + mapping[i]];
            }
        } else if (selector == OPZ4_ZERO_SELECTOR) {
            memset(data + offset, 0, blockSize);
        } else if (selector == OPZ4_MAPPED_SELECTOR) {
            for (i = 0; i < blockSize; i++) {
                const uint8_t* m;
                uint32_t sourceOffset;

                if (mappedCursor >= mappedCount) {
                    goto done;
                }
                m = mappings + mappedCursor++ * 5;
                sourceOffset = ReadLe32(m);
                if (sourceOffset >= size) {
                    goto done;
                }
                data[offset + i] = (uint8_t)(source[sourceOffset] + m[4]);
            }
        } else {
            goto done;
        }
    }
    ok = (mappedCursor == mappedCount);

done:
    free(source);
    free(payload);
    return ok;
}

/* Texture restore + stage 2 (OPW1): d32 -> out (size64 bytes). */
static int ApplyStage2(Cursor* c, size_t assetIndex, uint8_t* d32, size_t size32, const uint8_t* rom,
                       uint8_t* out, size_t size64) {
    /* OPW1 block header: index, size32, size64, payload size; compressed size follows. */
    uint32_t header[4];
    uint8_t* payload = InflateBlock(c, 4, header);
    Cursor ops;
    uint64_t rangeCount;
    uint64_t value;
    uint64_t r;
    size_t rangeCursor = 0;
    size_t written = 0;
    int64_t srcCursor = 0;
    int ok = 0;

    if (payload == NULL) {
        return 0;
    }
    if (header[0] != assetIndex || header[1] != size32 || header[2] != size64) {
        goto done;
    }
    ops.data = payload;
    ops.end = payload + header[3];

    if (!ReadVarint(&ops, &rangeCount)) {
        goto done;
    }
    for (r = 0; r < rangeCount; r++) {
        uint64_t gap;
        uint64_t length;

        if (!ReadVarint(&ops, &gap) || !ReadVarint(&ops, &length)) {
            goto done;
        }
        rangeCursor += gap;
        if (rangeCursor + length > size32) {
            goto done;
        }
        memcpy(d32 + rangeCursor, rom + rangeCursor, length);
        rangeCursor += length;
    }

    while (ops.data < ops.end) {
        uint8_t kind = *ops.data++;
        uint64_t length;

        switch (kind) {
            case OPW_FILL0:
            case OPW_FILLFF:
                if (!ReadVarint(&ops, &length) || length > size64 - written) {
                    goto done;
                }
                memset(out + written, kind == OPW_FILL0 ? 0x00 : 0xFF, length);
                written += length;
                break;
            case OPW_COPY: {
                int64_t src;

                if (!ReadVarint(&ops, &value) || !ReadVarint(&ops, &length)) {
                    goto done;
                }
                src = srcCursor + (int64_t)((value >> 1) ^ (~(value & 1) + 1));
                if (src < 0 || (uint64_t)src + length > size32 || length > size64 - written) {
                    goto done;
                }
                memcpy(out + written, d32 + src, length);
                written += length;
                srcCursor = src + (int64_t)length;
                break;
            }
            case OPW_PTR: {
                uint32_t pointer;
                size_t i;

                if (ops.end - ops.data < 4 || size64 - written < 8) {
                    goto done;
                }
                pointer = ReadLe32(ops.data);
                ops.data += 4;
                for (i = 0; i < 8; i++) {
                    out[written + i] = i < 4 ? (uint8_t)(pointer >> (8 * i)) : 0;
                }
                written += 8;
                break;
            }
            default:
                goto done;
        }
    }
    ok = (written == size64);

done:
    free(payload);
    return ok;
}

int OotPcAssetBuilder_Convert(OotPcSegmentSourceFn source, void* ctx, uint8_t* packed, size_t packedSize,
                              const uint8_t* stage1, size_t stage1Size, const uint8_t* stage2, size_t stage2Size,
                              OotPcAssetProgressFn progress) {
    Cursor c1 = { stage1, stage1 + stage1Size };
    Cursor c2 = { stage2, stage2 ? stage2 + stage2Size : NULL };
    const uint8_t* permutations;
    uint32_t stage1Count;
    uint32_t stage2Count;
    uint32_t permutationCount;
    uint32_t nativeSeen = 0;
    size_t i;
    char status[96];

    if (stage1Size < 12 || memcmp(stage1, "OPZ4", 4) != 0 ||
        (stage2 && (stage2Size < 8 || memcmp(stage2, "OPW1", 4) != 0))) {
        Report(progress, 0, "Conversion data is missing", 1);
        return 0;
    }
    stage1Count = ReadLe32(stage1 + 4);
    permutationCount = ReadLe32(stage1 + 8);
    stage2Count = stage2 ? ReadLe32(stage2 + 4) : stage1Count;
    if (permutationCount != OPZ4_ZERO_SELECTOR || stage1Count != stage2Count ||
        stage1Size < 12 + (size_t)permutationCount * 8 || packedSize < OotPc_PackedSize()) {
        Report(progress, 0, "Conversion data is incompatible", 1);
        return 0;
    }
    permutations = stage1 + 12;
    c1.data = permutations + permutationCount * 8;
    c2.data = stage2 ? stage2 + 8 : NULL;

    for (i = 0; i < gOotPcExternalAssetCount; i++) {
        const OotPcExternalAsset* asset = &gOotPcExternalAssets[i];
        size_t size32 = asset->originalVromEnd - asset->originalVromStart;
        size_t size64 = asset->vromEnd - asset->vromStart;
        uint8_t* rom = source(ctx, asset, size32);
        int ok;

        if ((i & 15) == 0) {
            snprintf(status, sizeof(status), "Converting assets: %lu / %lu", (unsigned long)i,
                     (unsigned long)gOotPcExternalAssetCount);
            Report(progress, 100 + (uint32_t)((i * 900) / gOotPcExternalAssetCount), status, 0);
        }
        if (rom == NULL) {
            snprintf(status, sizeof(status), "Could not extract %.48s", asset->name);
            Report(progress, 0, status, 1);
            return 0;
        }
        if (!(asset->flags & OOT_PC_EXTERNAL_ASSET_NATIVE)) {
            ok = (size32 == size64);
            if (ok) {
                memcpy(packed + asset->fileOffset, rom, size32);
            }
        } else if (!stage2) {
            /* Vita uses the native 32-bit layout directly. */
            ok = size32 == size64 && ApplyStage1(&c1, permutations, permutationCount, i, rom, size32);
            if (ok) {
                memcpy(packed + asset->fileOffset, rom, size32);
            }
            nativeSeen++;
        } else {
            uint8_t* d32 = malloc(size32);

            ok = d32 != NULL;
            if (ok) {
                memcpy(d32, rom, size32);
                ok = ApplyStage1(&c1, permutations, permutationCount, i, d32, size32) &&
                     ApplyStage2(&c2, i, d32, size32, rom, packed + asset->fileOffset, size64);
            }
            free(d32);
            nativeSeen++;
        }
        free(rom);
        if (!ok) {
            snprintf(status, sizeof(status), "Could not convert %.48s", asset->name);
            Report(progress, 0, status, 1);
            return 0;
        }
    }
    if (nativeSeen != stage1Count || c1.data != c1.end || c2.data != c2.end) {
        Report(progress, 0, "Conversion data did not match the ROM", 1);
        return 0;
    }
    Report(progress, 1000, "Assets converted", 0);
    return 1;
}

/* --- ROM front end ---------------------------------------------------- */

typedef struct RomSource {
    const uint8_t* rom;
    DmaEntry dma[DMADATA_COUNT];
} RomSource;

static int DecompressYaz0(const uint8_t* input, size_t inputSize, uint8_t* output, size_t outputSize) {
    const uint8_t* inputEnd = input + inputSize;
    uint8_t* outputStart = output;
    uint8_t* outputEnd = output + outputSize;
    uint8_t code = 0;
    uint32_t validBits = 0;

    if (inputSize < 16 || memcmp(input, "Yaz0", 4) != 0 || ReadBe32(input + 4) != outputSize) {
        return 0;
    }
    input += 16;
    while (output < outputEnd) {
        if (validBits == 0) {
            if (input >= inputEnd) {
                return 0;
            }
            code = *input++;
            validBits = 8;
        }
        if (code & 0x80) {
            if (input >= inputEnd) {
                return 0;
            }
            *output++ = *input++;
        } else {
            size_t distance;
            size_t length;
            uint8_t* copy;

            if (inputEnd - input < 2) {
                return 0;
            }
            distance = (((size_t)input[0] & 0x0F) << 8) | input[1];
            length = input[0] >> 4;
            input += 2;
            if (length == 0) {
                if (input >= inputEnd) {
                    return 0;
                }
                length = (size_t)*input++ + 0x12;
            } else {
                length += 2;
            }
            if (distance + 1 > (size_t)(output - outputStart) || length > (size_t)(outputEnd - output)) {
                return 0;
            }
            copy = output - distance - 1;
            while (length-- != 0) {
                *output++ = *copy++;
            }
        }
        code <<= 1;
        validBits--;
    }
    return 1;
}

static uint8_t* RomSegment(void* ctx, const OotPcExternalAsset* asset, size_t size) {
    RomSource* src = ctx;
    const DmaEntry* dma = NULL;
    uint8_t* out;
    size_t i;

    for (i = 0; i < DMADATA_COUNT; i++) {
        if (src->dma[i].vromStart == asset->originalVromStart && src->dma[i].vromEnd == asset->originalVromEnd) {
            dma = &src->dma[i];
            break;
        }
    }
    if (dma == NULL || dma->romStart == 0xFFFFFFFFU || dma->vromEnd - dma->vromStart != size) {
        return NULL;
    }
    out = malloc(size != 0 ? size : 1);
    if (out == NULL) {
        return NULL;
    }
    if (dma->romEnd == 0) {
        if (dma->romStart + size > ROM_SIZE) {
            free(out);
            return NULL;
        }
        memcpy(out, src->rom + dma->romStart, size);
    } else if (dma->romEnd > ROM_SIZE || dma->romEnd < dma->romStart ||
               !DecompressYaz0(src->rom + dma->romStart, dma->romEnd - dma->romStart, out, size)) {
        free(out);
        return NULL;
    }
    return out;
}

extern const uint8_t gOotPcAssetTransform[];
extern const uint8_t gOotPcAssetTransformEnd[];
extern const uint8_t gOotPcAssetWiden[];
extern const uint8_t gOotPcAssetWidenEnd[];

int OotPcAssetBuilder_BuildFromRom(const char* romPath, const char* outputPath, OotPcAssetProgressFn progress) {
    static const uint8_t expectedHeader[16] = {
        0x80, 0x37, 0x12, 0x40, 0x00, 0x00, 0x00, 0x0F, 0x80, 0x00, 0x04, 0x00, 0x00, 0x00, 0x14, 0x49,
    };
    RomSource* src = NULL;
    uint8_t* rom = NULL;
    uint8_t* packed = NULL;
    size_t packedSize = OotPc_PackedSize();
    char tempPath[1024];
    FILE* f;
    long fileSize;
    size_t i;
    int ok = 0;

    Report(progress, 0, "Reading ROM", 0);
    f = fopen(romPath, "rb");
    if (f == NULL) {
        Report(progress, 0, "ROM not found: put baserom.z64 in the data folder", 1);
        return 0;
    }
    fseek(f, 0, SEEK_END);
    fileSize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fileSize != (long)ROM_SIZE) {
        fclose(f);
        Report(progress, 0, "NTSC 1.0 z64 ROM required (wrong size)", 1);
        return 0;
    }
    rom = malloc(ROM_SIZE);
    if (rom == NULL || fread(rom, 1, ROM_SIZE, f) != ROM_SIZE) {
        fclose(f);
        free(rom);
        Report(progress, 0, "Could not read the ROM", 1);
        return 0;
    }
    fclose(f);

    Report(progress, 50, "Validating ROM", 0);
    if (memcmp(rom, expectedHeader, sizeof(expectedHeader)) != 0) {
        Report(progress, 0, "NTSC 1.0 z64 ROM required (big-endian .z64 format)", 1);
        goto cleanup;
    }
    if ((uint32_t)crc32(crc32(0L, Z_NULL, 0), rom, ROM_SIZE) != ROM_CRC32) {
        Report(progress, 0, "ROM checksum failed - NTSC 1.0 required", 1);
        goto cleanup;
    }

    src = malloc(sizeof(*src));
    packed = calloc(1, packedSize);
    if (src == NULL || packed == NULL) {
        Report(progress, 0, "Not enough memory for asset setup", 1);
        goto cleanup;
    }
    src->rom = rom;
    for (i = 0; i < DMADATA_COUNT; i++) {
        const uint8_t* e = rom + DMADATA_OFFSET + i * 16;

        src->dma[i].vromStart = ReadBe32(e + 0);
        src->dma[i].vromEnd = ReadBe32(e + 4);
        src->dma[i].romStart = ReadBe32(e + 8);
        src->dma[i].romEnd = ReadBe32(e + 12);
    }

    if (!OotPcAssetBuilder_Convert(RomSegment, src, packed, packedSize, gOotPcAssetTransform,
                                   (size_t)(gOotPcAssetTransformEnd - gOotPcAssetTransform),
#ifdef TARGET_VITA
                                   NULL, 0,
#else
                                   gOotPcAssetWiden, (size_t)(gOotPcAssetWidenEnd - gOotPcAssetWiden),
#endif
                                   progress)) {
        goto cleanup;
    }

    snprintf(tempPath, sizeof(tempPath), "%s.tmp", outputPath);
    f = fopen(tempPath, "wb");
    if (f == NULL) {
        Report(progress, 0, "Could not create the asset file", 1);
        goto cleanup;
    }
    if (fwrite(packed, 1, packedSize, f) != packedSize || fclose(f) != 0) {
        remove(tempPath);
        Report(progress, 0, "Could not write the asset file", 1);
        goto cleanup;
    }
    remove(outputPath);
    if (rename(tempPath, outputPath) != 0) {
        remove(tempPath);
        Report(progress, 0, "Could not finish the asset file", 1);
        goto cleanup;
    }
    ok = 1;

cleanup:
    free(packed);
    free(src);
    free(rom);
    return ok;
}
