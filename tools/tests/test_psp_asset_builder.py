#!/usr/bin/env python3
"""Run the PSP first-boot converter with host file I/O and a user-supplied ROM."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
port = root / "src/port/psp"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("rom", type=Path)
parser.add_argument("--build", type=Path, default=root / "build/psp-port/ntsc-1.0")
args = parser.parse_args()
header = (port / "oot_psp_asset_loader.h").read_text()
tables = (args.build / "oot_psp_asset_segments.c").read_text()
builder = (port / "oot_psp_asset_builder.c").read_text()
transform = root / "assets/psp/ntsc-1.0/asset_transform.z"

source = r'''
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
typedef uint8_t u8;
typedef int32_t s32;
typedef uint32_t u32;
typedef int SceUID;
typedef off_t SceOff;
static u8 gOotPspSystemHeap[4 * 1024 * 1024];
#define PSP_SEEK_SET SEEK_SET
#define PSP_SEEK_END SEEK_END
#define PSP_O_RDONLY O_RDONLY
#define PSP_O_WRONLY O_WRONLY
#define PSP_O_CREAT O_CREAT
#define PSP_O_TRUNC O_TRUNC
#define sceIoOpen open
#define sceIoClose close
#define sceIoLseek32 lseek
#define sceIoWrite write
#define sceIoRemove unlink
#define sceIoRename rename
#define sceIoMkdir mkdir
#define sceKernelDelayThread(delay) ((void)0)
#define OotPsp_ResolveRootPath(path, buf, size) (path)
#define OotPspRenderer_RenderFirstBootProgress(progress, status, error) do { if (error) puts(status); } while (0)
static int sceIoRead(int fd, void* buffer, size_t size) {
    static int reads;
    if (++reads == 2) return 0; // transient zero read during validation
    return read(fd, buffer, size);
}
static void* limited_malloc(size_t size) {
    return size > 1024 * 1024 ? NULL : malloc(size);
}
#define malloc limited_malloc
'''
source += header[header.index("typedef struct OotPspExternalAsset {"):header.index("typedef struct OotPspExternalAssetTextureRange")]
source += tables[tables.index("const OotPspExternalAsset "):tables.index("const OotPspExternalAssetTextureRange ")]
source += builder[builder.index("#include <stdio.h>"):]
source += r'''
int main(void) {
    assert(OotPspAssetBuilder_Ensure());
    assert(unlink("data/baserom.z64") == 0);
    assert(OotPspAssetBuilder_Ensure());
}
'''
with tempfile.TemporaryDirectory(prefix="oot-psp-boot-") as temp:
    path = Path(temp)
    (path / "data").mkdir()
    (path / "data/baserom.z64").symlink_to(args.rom.resolve(strict=True))
    (path / "test.c").write_text(source)
    (path / "transform.S").write_text(f"""
.section .rodata
.global gOotPspAssetTransformCompressed, gOotPspAssetTransformCompressedEnd
gOotPspAssetTransformCompressed:
.incbin "{transform}"
gOotPspAssetTransformCompressedEnd:
.section .note.GNU-stack,"",@progbits
""")
    subprocess.run([os.environ.get("CC", "cc"), "-O2", "test.c", "transform.S", "-lz", "-o", "test"],
                   check=True, cwd=path)
    subprocess.run(["./test"], check=True, cwd=path)
    packed = Path("data/segments/oot_psp_assets.bin")
    print("PSP first boot and cached restart passed", (path / packed).stat().st_size, "bytes")
    if (args.build / packed).exists():
        subprocess.run(["cmp", path / packed, args.build / packed], check=True)
        print("Packed assets match the existing reference")
