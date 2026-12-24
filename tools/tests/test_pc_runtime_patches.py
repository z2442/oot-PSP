"""Check manifest coverage and the native display-list pointer rules without a ROM."""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from pc_port_runtime_patches import generate, records

assets = ROOT / "assets/psp/ntsc-1.0"
snapshot = assets / "generated.zip"
manifest = assets / "runtime_patches.z"
port = ROOT / "src/port/pc"

with tempfile.TemporaryDirectory() as temp:
    work = Path(temp)
    include = work / "oot_pc_patches.inc"
    generate(snapshot, manifest, include)
    generated = include.read_text()
    menu = (ROOT / "src/overlays/gamestates/ovl_file_choose/z_file_nameset_data.c").read_text()
    entries = list(records(snapshot, manifest))
    assert len(entries) == 339
    for segment, symbol, offset, size in entries:
        if segment == "ovl_file_choose":
            assert f"({symbol}," in menu
        else:
            assert f"&{symbol}" in generated, (segment, symbol)

    # Compile the production converters in isolation for both command layouts.
    include.write_text("")
    (work / "gfx.h").write_text("""
#include <stdint.h>
#define G_VTX 1
#define G_SETTIMG 0xfd
typedef struct { struct { uint32_t w0; ADDRESS w1; } words; } Gfx;
""")
    (work / "test.c").write_text("""
#include "oot_pc_asset_loader.h"
#ifdef TEST_VITA
#define TARGET_VITA
#endif
#include "oot_pc_effects.c"
#include <assert.h>

int main(void) {
    const uint8_t raw[] = {
        1, 0, 0, 2, 0x80, 0, 0, 0,
        0xfd, 0, 0, 0, 4, 0, 0, 0,
        1, 0, 0, 4, 0x0c, 0, 1, 0,
        0xfd, 0, 0, 0, 8, 0, 0, 0,
        0xde, 0, 0, 0, 9, 0, 0, 0,
    };
    Gfx commands[5] = {0};
    commands[0].words.w1 = OOT_PC_LOW_ADDRESS_LIMIT + 16;
    commands[1].words.w1 = OOT_PC_LOW_ADDRESS_LIMIT + 32;
    OotPc_CopyCommands(commands, raw, sizeof(raw));
    assert(commands[0].words.w0 == 0x01000002);
    assert(commands[0].words.w1 == OOT_PC_LOW_ADDRESS_LIMIT + 16);
    assert(commands[1].words.w1 == OOT_PC_LOW_ADDRESS_LIMIT + 32);
    assert(commands[2].words.w1 == 0x0c000100);
    assert(commands[3].words.w1 == 0x08000000);
    assert(commands[4].words.w1 == 0x09000000);
    uint8_t vertex[16];
    OotPc_CopyVertices(vertex, raw, sizeof(vertex));
    for (int i = 0; i < 16; i++) {
        assert(vertex[i] == raw[i < 12 ? (i ^ 1) : i]);
    }
    return 0;
}
""")
    (work / "oot_pc_effects.c").write_text((port / "oot_pc_effects.c").read_text())
    for bits in (32, 64):
        flags = ["-DTEST_VITA"] if bits == 32 else []
        subprocess.run(["cc", "-I", str(port), "-ffunction-sections", "-Wl,--gc-sections",
                        f"-DADDRESS=uint{bits}_t", *flags, "test.c", "-o", "test"], cwd=work, check=True)
        subprocess.run(["./test"], cwd=work, check=True)

print("All 339 PSP patch records covered, 32-bit and 64-bit display lists and vertices passed")
