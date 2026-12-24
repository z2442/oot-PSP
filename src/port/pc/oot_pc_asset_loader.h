#ifndef OOT_PC_ASSET_LOADER_H
#define OOT_PC_ASSET_LOADER_H

/* PC asset image. data/segments/oot_pc_assets.bin is built from the user's ROM
 * on first launch (oot_pc_asset_builder.c) and then read whole into memory.
 * Asset "VROM" values are handles starting at OOT_PC_ASSET_VROM_BASE; the
 * packed file offset of a handle is (handle - OOT_PC_ASSET_VROM_BASE).
 * Only <stdint.h>/<stddef.h> types, so host-side tests can include it. */

#include <stddef.h>
#include <stdint.h>

#define OOT_PC_ASSET_VROM_BASE 0x20000000U
#define OOT_PC_EXTERNAL_ASSET_NATIVE 1
#define OOT_PC_PACKED_ASSET_PATH "data/segments/oot_pc_assets.bin"

#ifdef TARGET_VITA
#include "oot_psp_asset_loader.h"
typedef OotPspExternalAsset OotPcExternalAsset;
#define gOotPcExternalAssets gOotPspExternalAssets
#define gOotPcExternalAssetCount gOotPspExternalAssetCount
#else
typedef struct OotPcExternalAsset {
    uintptr_t vromStart;
    uintptr_t vromEnd;
    uintptr_t originalVromStart;
    uintptr_t originalVromEnd;
    uint32_t flags;
    uintptr_t fileOffset;
    const char* name;
} OotPcExternalAsset;

extern const OotPcExternalAsset gOotPcExternalAssets[];
extern const size_t gOotPcExternalAssetCount;
#endif

/* Progress/error reporting for the first-launch conversion (permille 0..1000). */
typedef void (*OotPcAssetProgressFn)(uint32_t permille, const char* status, int isError);

/* Builds the packed file if it is missing or has the wrong size, then loads it.
 * baseDir is the directory holding data/ (normally the executable's). */
int OotPc_AssetInit(const char* baseDir, OotPcAssetProgressFn progress);
size_t OotPc_PackedAssetSize(void);
/* Direct pointer into the in-memory image, or NULL if out of range. */
const void* OotPc_AssetPointer(uintptr_t vrom, size_t size);
const OotPcExternalAsset* OotPc_FindAsset(uintptr_t vrom);
/* The game calls the shared port API (OotPsp_AssetRead, OotPsp_NormalizeVrom,
 * ...: src/port/psp/oot_psp_asset_loader.h), which oot_pc_asset_loader.c
 * implements over the in-memory image. */

/* --- First-launch builder (oot_pc_asset_builder.c) --- */

/* Supplies the decompressed ROM segment for an asset; return NULL on failure.
 * The builder frees the result with free(). */
typedef uint8_t* (*OotPcSegmentSourceFn)(void* ctx, const OotPcExternalAsset* asset, size_t size);

/* Converts every asset into packed (OotPc_PackedSize() bytes, zero-filled by the caller).
 * Pass NULL and zero for stage2 and stage2Size to keep the 32-bit asset layout. */
int OotPcAssetBuilder_Convert(OotPcSegmentSourceFn source, void* ctx, uint8_t* packed, size_t packedSize,
                              const uint8_t* stage1, size_t stage1Size, const uint8_t* stage2, size_t stage2Size,
                              OotPcAssetProgressFn progress);
/* Validates romPath (NTSC 1.0 z64), converts it and writes outputPath atomically. */
int OotPcAssetBuilder_BuildFromRom(const char* romPath, const char* outputPath, OotPcAssetProgressFn progress);
size_t OotPc_PackedSize(void);

#endif
