/* PC asset image: built on first launch, then held entirely in memory (above
 * 4 GiB, like all game data). Implements the shared asset port API. */

#include "oot_pc_asset_loader.h"
#include "oot_pc_effects.h"
#include "oot_pc_platform.h"
#include "oot_psp_asset_loader.h"
#ifdef TARGET_VITA
#include "oot_psp_texture.h"
#endif

#include <SDL2/SDL_atomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define OOT_PC_MKDIR(path) _mkdir(path)
#else
#define OOT_PC_MKDIR(path) mkdir(path, 0777)
#endif

static uint8_t* sAssetImage;
static size_t sAssetImageSize;

static long FileSize(const char* path) {
    FILE* f = fopen(path, "rb");
    long size;

    if (f == NULL) {
        return -1;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fclose(f);
    return size;
}

static void JoinPath(char* out, size_t outSize, const char* baseDir, const char* relative) {
    if (baseDir == NULL || baseDir[0] == '\0') {
        snprintf(out, outSize, "%s", relative);
    } else {
        snprintf(out, outSize, "%s/%s", baseDir, relative);
    }
}

int OotPc_AssetInit(const char* baseDir, OotPcAssetProgressFn progress) {
#ifdef TARGET_VITA
    static const char* const romNames[] = { "baserom.z64", "data/baserom.z64" };
#else
    static const char* const romNames[] = { "data/baserom.z64", "data/basrom.z64" };
#endif
    char packedPath[1024];
    char path[1024];
    size_t expected = OotPc_PackedSize();
    FILE* f;
    size_t i;

    JoinPath(packedPath, sizeof(packedPath), baseDir, OOT_PC_PACKED_ASSET_PATH);
    if (FileSize(packedPath) != (long)expected) {
        const char* romPath = NULL;

        for (i = 0; i < sizeof(romNames) / sizeof(romNames[0]); i++) {
            JoinPath(path, sizeof(path), baseDir, romNames[i]);
            if (FileSize(path) >= 0) {
                romPath = path;
                break;
            }
        }
        if (romPath == NULL) {
            if (progress != NULL) {
#ifdef TARGET_VITA
                progress(0, "Place your NTSC 1.0 ROM at ux0:data/oot/baserom.z64", 1);
#else
                progress(0, "ROM not found: put baserom.z64 (NTSC 1.0) in the data folder", 1);
#endif
            }
            return 0;
        }
        {
            char dir[1024];

            JoinPath(dir, sizeof(dir), baseDir, "data");
            OOT_PC_MKDIR(dir);
            JoinPath(dir, sizeof(dir), baseDir, "data/segments");
            OOT_PC_MKDIR(dir);
        }
        if (!OotPcAssetBuilder_BuildFromRom(romPath, packedPath, progress)) {
            return 0;
        }
    }

    f = fopen(packedPath, "rb");
    sAssetImage = OotPcMemory_AllocHigh(expected);
    if (f == NULL || sAssetImage == NULL || fread(sAssetImage, 1, expected, f) != expected) {
        if (f != NULL) {
            fclose(f);
        }
        OotPcMemory_FreeHigh(sAssetImage);
        sAssetImage = NULL;
        if (progress != NULL) {
            progress(0, "Could not load data/segments/oot_pc_assets.bin", 1);
        }
        return 0;
    }
    fclose(f);
#ifdef TARGET_VITA
    /* PSP stores little-endian texture words. Normalize once, before
     * publishing the image, so partial reads keep the correct byte order. */
    for (i = 0; i < gOotPspExternalAssetTextureRangeCount; i++) {
        const OotPspExternalAssetTextureRange* range = &gOotPspExternalAssetTextureRanges[i];
        size_t offset = range->vromStart - OOT_PC_ASSET_VROM_BASE;
        size_t length = range->vromEnd - range->vromStart;

        if (offset > expected || length > expected - offset) {
            OotPc_Fatal("Invalid texture range in Vita asset table");
        }
        OotPsp_TextureWordsToBytes(sAssetImage + offset, length);
    }
#endif
    sAssetImageSize = expected;
    OotPc_LoadEffects();
    return 1;
}

size_t OotPc_PackedAssetSize(void) {
    return sAssetImageSize;
}

const void* OotPc_AssetPointer(uintptr_t vrom, size_t size) {
    uintptr_t offset;

    if (sAssetImage == NULL || vrom < OOT_PC_ASSET_VROM_BASE) {
        return NULL;
    }
    offset = vrom - OOT_PC_ASSET_VROM_BASE;
    if (offset > sAssetImageSize || size > sAssetImageSize - offset) {
        return NULL;
    }
    return sAssetImage + offset;
}

const OotPcExternalAsset* OotPc_FindAsset(uintptr_t vrom) {
    size_t lo = 0;
    size_t hi = gOotPcExternalAssetCount;

    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        const OotPcExternalAsset* asset = &gOotPcExternalAssets[mid];

        if (vrom < asset->vromStart) {
            hi = mid;
        } else if (vrom >= asset->vromEnd) {
            lo = mid + 1;
        } else {
            return asset;
        }
    }
    return NULL;
}

/* Translates an original ROM range (dmadata VROMs, as in the generated tables)
 * to asset handles. Native assets were re-laid out, so only their exact start
 * (and end) translate; raw assets translate any inner offset. */
static int OotPc_NormalizeRange(uintptr_t start, uintptr_t end, uintptr_t* outStart, uintptr_t* outEnd) {
    size_t i;

    if (start >= OOT_PC_ASSET_VROM_BASE) {
        *outStart = start;
        *outEnd = end;
        return OotPc_FindAsset(start) != NULL;
    }
    for (i = 0; i < gOotPcExternalAssetCount; i++) {
        const OotPcExternalAsset* asset = &gOotPcExternalAssets[i];

        if (start < asset->originalVromStart || start >= asset->originalVromEnd) {
            continue;
        }
        if (start == asset->originalVromStart && (end == asset->originalVromEnd || end == start)) {
            *outStart = asset->vromStart;
            *outEnd = end == start ? asset->vromStart : asset->vromEnd;
            return 1;
        }
        if (!(asset->flags & OOT_PC_EXTERNAL_ASSET_NATIVE) && end <= asset->originalVromEnd) {
            *outStart = asset->vromStart + (start - asset->originalVromStart);
            *outEnd = asset->vromStart + (end - asset->originalVromStart);
            return 1;
        }
        return 0;
    }
    return 0;
}

/* --- Shared port API (src/port/psp/oot_psp_asset_loader.h) --- */

uintptr_t OotPsp_NormalizeVrom(uintptr_t vrom) {
    uintptr_t start;
    uintptr_t end;

    return OotPc_NormalizeRange(vrom, vrom, &start, &end) ? start : vrom;
}

void OotPsp_NormalizeRomFile(RomFile* file) {
    uintptr_t start;
    uintptr_t end;

    if (file == NULL || file->vromStart == 0) {
        return;
    }
    if (OotPc_NormalizeRange(file->vromStart, file->vromEnd, &start, &end)) {
        file->vromStart = start;
        file->vromEnd = end;
    }
}

/*
 * Asset provenance for the renderer's texture cache: each read registers the
 * RAM it filled under a new serial, so a texture is converted again only when
 * the bytes behind its address were replaced (as on the PSP). Data inside the
 * immutable asset image has a fixed serial per asset.
 */
#define OOT_PC_LOADED_RANGE_COUNT 1024
#define OOT_PC_IMAGE_SERIAL_BIT 0x80000000U

typedef struct OotPcLoadedRange {
    uintptr_t start;
    uintptr_t end;
    u32 serial;
} OotPcLoadedRange;

static OotPcLoadedRange sLoadedRanges[OOT_PC_LOADED_RANGE_COUNT];
static size_t sLoadedRangeNext;
static u32 sLoadedSerial = 1;

/* Keep FIFO replacement order in sLoadedRanges, with a sorted index of
 * live, non-overlapping ranges for Fast3D. Audio DMA can update the index
 * while the render worker looks up textures. */
static uint16_t sRangeOrder[OOT_PC_LOADED_RANGE_COUNT];
static size_t sRangeCount;
static SDL_SpinLock sRangeLock;

/* First range whose exclusive end is beyond address. Caller holds the lock. */
static size_t OotPc_FindRangeIndex(uintptr_t address) {
    size_t lo = 0, hi = sRangeCount;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (sLoadedRanges[sRangeOrder[mid]].end <= address) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static void OotPc_RemoveRanges(size_t first, size_t end) {
    for (size_t i = first; i < end; i++) {
        sLoadedRanges[sRangeOrder[i]].serial = 0;
    }
    memmove(sRangeOrder + first, sRangeOrder + end, (sRangeCount - end) * sizeof(*sRangeOrder));
    sRangeCount -= end - first;
}

static void OotPc_RegisterLoadedRange(void* ram, size_t size) {
    const uintptr_t start = (uintptr_t)ram;
    const uintptr_t end = start + size;
    if (end <= start) {
        return;
    }

    SDL_AtomicLock(&sRangeLock);
    OotPcLoadedRange* range = &sLoadedRanges[sLoadedRangeNext];
    if (range->serial != 0) {
        size_t old = OotPc_FindRangeIndex(range->start);
        OotPc_RemoveRanges(old, old + 1);
    }
    size_t first = OotPc_FindRangeIndex(start);
    size_t last = first;
    while (last < sRangeCount && sLoadedRanges[sRangeOrder[last]].start < end) {
        last++;
    }
    if (last != first) {
        OotPc_RemoveRanges(first, last);
    }
    memmove(sRangeOrder + first + 1, sRangeOrder + first, (sRangeCount - first) * sizeof(*sRangeOrder));
    sRangeOrder[first] = sLoadedRangeNext;
    sRangeCount++;
    sLoadedRangeNext = (sLoadedRangeNext + 1) % OOT_PC_LOADED_RANGE_COUNT;
    range->start = start;
    range->end = end;
    range->serial = sLoadedSerial++;
    if (sLoadedSerial >= OOT_PC_IMAGE_SERIAL_BIT) {
        sLoadedSerial = 1;
    }
    SDL_AtomicUnlock(&sRangeLock);
}

u32 OotPsp_GetExternalAssetRangeSerial(const void* ptr, size_t size) {
    const uintptr_t start = (uintptr_t)ptr;
    const uintptr_t end = start + size;

    if (ptr == NULL || size == 0 || end < start) {
        return 0;
    }
    if (sAssetImage != NULL && start >= (uintptr_t)sAssetImage &&
        end <= (uintptr_t)sAssetImage + sAssetImageSize) {
        const OotPcExternalAsset* asset = OotPc_FindAsset(OOT_PC_ASSET_VROM_BASE + (start - (uintptr_t)sAssetImage));

        if (asset != NULL) {
            return OOT_PC_IMAGE_SERIAL_BIT | (u32)(asset - gOotPcExternalAssets);
        }
        return 0;
    }
    u32 serial = 0;
    SDL_AtomicLock(&sRangeLock);
    size_t index = OotPc_FindRangeIndex(start);
    if (index < sRangeCount) {
        const OotPcLoadedRange* range = &sLoadedRanges[sRangeOrder[index]];
        if (start >= range->start && end <= range->end) {
            serial = range->serial;
        }
    }
    SDL_AtomicUnlock(&sRangeLock);
    return serial;
}

s32 OotPsp_AssetRead(void* ram, uintptr_t vrom, size_t size) {
    const void* src;

    if (vrom < OOT_PC_ASSET_VROM_BASE) {
        uintptr_t end;

        if (!OotPc_NormalizeRange(vrom, vrom + size, &vrom, &end)) {
            return OOT_PSP_ASSET_READ_FAILED;
        }
    }
    src = OotPc_AssetPointer(vrom, size);
    if (src == NULL) {
        return OOT_PSP_ASSET_READ_FAILED;
    }
    memcpy(ram, src, size);
    OotPc_RegisterLoadedRange(ram, size);
    return OOT_PSP_ASSET_READ_OK;
}

const void* OotPsp_GetCachedAssetPointer(uintptr_t vrom, size_t size) {
    uintptr_t end;

    if (vrom < OOT_PC_ASSET_VROM_BASE && !OotPc_NormalizeRange(vrom, vrom + size, &vrom, &end)) {
        return NULL;
    }
    return OotPc_AssetPointer(vrom, size);
}

s32 OotPsp_IsLoadedNativeExternalAssetRange(const void* ptr, size_t size) {
    uintptr_t start = (uintptr_t)ptr;
    const OotPcExternalAsset* asset;

    if (sAssetImage == NULL || ptr == NULL || start < (uintptr_t)sAssetImage ||
        start + size > (uintptr_t)sAssetImage + sAssetImageSize) {
        return false;
    }
    asset = OotPc_FindAsset(OOT_PC_ASSET_VROM_BASE + (start - (uintptr_t)sAssetImage));
    return asset != NULL && (asset->flags & OOT_PC_EXTERNAL_ASSET_NATIVE) != 0;
}

const OotPspMessageEntry* OotPsp_FindMessageEntry(const OotPspMessageEntry* entries, size_t count, u16 textId) {
    size_t left = 0;
    size_t right = count;

    /* Generated message tables are sorted by text ID. */
    while (left < right) {
        size_t mid = left + (right - left) / 2;

        if (entries[mid].textId < textId) {
            left = mid + 1;
        } else if (entries[mid].textId > textId) {
            right = mid;
        } else {
            return &entries[mid];
        }
    }
    return NULL;
}
