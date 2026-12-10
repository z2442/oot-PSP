#!/usr/bin/env python3
"""Run the PC first-launch asset builder (C) on the host against the extracted
ROM segments and compare its image with the Python reference chain.

Needs extracted/<version>/baserom and the checked-in assets/pc/<version> metadata.
"""
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

from tools import pc_port_assets as pca  # noqa: E402

VERSION = "ntsc-1.0"
META = ROOT / "assets/pc" / VERSION
BASEROM = ROOT / "extracted" / VERSION / "baserom"
PORT = ROOT / "src/port/pc"

HARNESS = r"""
#include "oot_pc_asset_loader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const uint8_t gOotPcAssetTransform[1], gOotPcAssetTransformEnd[1], gOotPcAssetWiden[1], gOotPcAssetWidenEnd[1];
static const char* sBaserom;

static uint8_t* ReadFile(const char* path, size_t* size) {
    FILE* f = fopen(path, "rb");
    uint8_t* data;
    long n;
    if (f == NULL) return NULL;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    data = malloc(n ? n : 1);
    if (fread(data, 1, n, f) != (size_t)n) { fclose(f); free(data); return NULL; }
    fclose(f);
    *size = n;
    return data;
}

static uint8_t* Segment(void* ctx, const OotPcExternalAsset* asset, size_t size) {
    char path[1024];
    size_t got = 0;
    uint8_t* data;
    snprintf(path, sizeof(path), "%s/%s", sBaserom, asset->name);
    data = ReadFile(path, &got);
    if (data != NULL && got != size) { free(data); return NULL; }
    return data;
}

static void Progress(uint32_t permille, const char* status, int isError) {
    if (isError) fprintf(stderr, "error: %s\n", status);
}

int main(int argc, char** argv) {
    size_t s1, s2, packedSize = OotPc_PackedSize();
    uint8_t* stage1 = ReadFile(argv[2], &s1);
    uint8_t* stage2 = ReadFile(argv[3], &s2);
    uint8_t* packed = calloc(1, packedSize);
    FILE* out;
    sBaserom = argv[1];
    int ok = OotPcAssetBuilder_Convert(Segment, NULL, packed, packedSize, stage1, s1, stage2, s2, Progress);
    if (ok) {
        out = fopen(argv[4], "wb");
        fwrite(packed, 1, packedSize, out);
        fclose(out);
    }
    free(packed);
    free(stage1);
    free(stage2);
    return ok ? 0 : 1;
}
"""


def expected_image(table_c: str) -> bytes:
    entries = [
        (int(start, 16), int(end, 16), int(flags, 16), int(offset, 16), name)
        for start, end, _os, _oe, flags, offset, name in pca.pss.ASSET_ENTRY_RE.findall(table_c)
    ]
    rom = {i: (BASEROM / name).read_bytes() for i, (_s, _e, _f, _o, name) in enumerate(entries)}
    native = {i: rom[i] for i, (_s, _e, flags, _o, _n) in enumerate(entries) if flags & 1}
    d32 = pca.apply_opz4((META / "asset_transform.z").read_bytes(), native)
    d64 = pca.apply_widen((META / "asset_widen.z").read_bytes(), d32, native)
    last_start, last_end, _f, last_offset, _n = entries[-1]
    image = bytearray(last_offset + (last_end - last_start))
    for i, (start, end, flags, offset, _name) in enumerate(entries):
        data = d64[i] if flags & 1 else rom[i]
        assert len(data) == end - start, entries[i]
        image[offset : offset + len(data)] = data
    return bytes(image)


def main() -> None:
    if not BASEROM.is_dir():
        print("skipped: extracted ROM segments not found")
        return
    with tempfile.TemporaryDirectory() as tmp_name:
        tmp = Path(tmp_name)
        with zipfile.ZipFile(META / "generated.zip") as archive:
            table_c = archive.read("oot_pc_asset_tables.c").decode()
        (tmp / "tables.c").write_text(table_c)
        (tmp / "harness.c").write_text(HARNESS)
        exe = tmp / "builder"
        subprocess.run(
            ["cc", "-O2", "-g", "-Wall", "-fsanitize=address,undefined", f"-I{PORT}", "-o", str(exe),
             str(tmp / "harness.c"), str(tmp / "tables.c"), str(PORT / "oot_pc_asset_builder.c"), "-lz"],
            check=True,
        )
        image_path = tmp / "image.bin"
        subprocess.run(
            [str(exe), str(BASEROM), str(META / "asset_transform.z"), str(META / "asset_widen.z"), str(image_path)],
            check=True,
        )
        produced = image_path.read_bytes()
        expected = expected_image(table_c)
        assert len(produced) == len(expected), (len(produced), len(expected))
        if produced != expected:
            first = next(i for i in range(len(expected)) if produced[i] != expected[i])
            raise AssertionError(f"C builder differs from the reference chain at 0x{first:X}")
    print(f"ok: C builder image matches the reference chain ({len(expected)} bytes)")


if __name__ == "__main__":
    main()
