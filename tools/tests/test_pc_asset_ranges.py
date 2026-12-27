"""Compare the render worker's sorted texture lookup against FIFO invalidation."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
source = (root / "src/port/pc/oot_pc_asset_loader.c").read_text()
code = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "oot_pc_asset_loader.h"
typedef uint32_t u32;
typedef int SDL_SpinLock;
static void SDL_AtomicLock(int* lock) { assert(!*lock); *lock = 1; }
static void SDL_AtomicUnlock(int* lock) { assert(*lock); *lock = 0; }
static uint8_t* sAssetImage;
static size_t sAssetImageSize;
const OotPcExternalAsset gOotPcExternalAssets[1] = {0};
const OotPcExternalAsset* OotPc_FindAsset(uintptr_t vrom) { return NULL; }
"""
code += source[source.index("#define OOT_PC_LOADED_RANGE_COUNT"):source.index("s32 OotPsp_AssetRead(")]
code += r"""
static OotPcLoadedRange reference[OOT_PC_LOADED_RANGE_COUNT];

static void check(uintptr_t addr, size_t size) {
    u32 expected = 0;
    for (int i = 0; i < OOT_PC_LOADED_RANGE_COUNT; i++) {
        OotPcLoadedRange r = reference[i];
        if (r.serial && addr >= r.start && addr + size <= r.end) expected = r.serial;
    }
    assert(OotPsp_GetExternalAssetRangeSerial((void*)addr, size) == expected);
    assert(!sRangeLock);
}

int main(void) {
    for (unsigned i = 0; i < 12000; i++) {
        uintptr_t addr = 4096 + (i < 2048 ? i * 64 : rand() % 131072);
        size_t size = i < 2048 ? 64 : 1 + rand() % 512;
        OotPc_RegisterLoadedRange((void*)addr, size);
        for (int j = 0; j < OOT_PC_LOADED_RANGE_COUNT; j++) {
            if (reference[j].start < addr + size && addr < reference[j].end) reference[j].serial = 0;
        }
        reference[i % OOT_PC_LOADED_RANGE_COUNT] = (OotPcLoadedRange){addr, addr + size, i + 1};
        check(addr, size);
        check(addr - 1, 1);
        check(addr + size - 1, 1);
        check(addr + size, 1);
        check(addr, size + 1);
        check(4096 + rand() % 131072, 1 + rand() % 64);
    }
    puts("72000 range lookups matched across FIFO eviction, overlapping loads and boundaries");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "ranges"
    subprocess.run(["cc", "-std=c11", "-O2", "-I", root / "src/port/pc", "-x", "c", "-", "-o", exe],
                   input=code, text=True, check=True)
    subprocess.run([exe], check=True)
