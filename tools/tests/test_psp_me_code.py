#!/usr/bin/env python3
"""Exercise the actual ME code copier with synthetic MIPS instructions."""

from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
text = (root / "src/port/psp/oot_psp_me_render.c").read_text()
start = text.index("void OotPspMeRender_LoadCode(")
body = text[start:text.index("\n}", start) + 2]
# Model the virtual addresses independently of the host process's pointers.
body = body.replace("(uintptr_t)__oot_render_code", "0x08804000U")
body = body.replace("(uintptr_t)__oot_render_end", "0x08804010U")
body = body.replace("(uintptr_t)gfx_run_body", "0x08804004U")
body = body.replace("(uintptr_t)destination", "target")
source = r"""
#include <assert.h>
#include <stdint.h>
static uintptr_t target;
static int phase;
static void gfx_run_body(void *p) {}
static void meLibDcacheWritebackInvalidateAll(void) { assert(phase++ == 0); }
static void meLibIcacheInvalidateAll(void) { assert(phase++ == 1); }
#define OOT_PSP_ME_RENDER_SYNC() ((void)0)
static struct { void (*renderBody)(void*); } gOotPspMeRenderMeState;
static const uint32_t __oot_render_code[] = {
    0x08000000 | (0x08804000 >> 2), 0x0c000000 | (0x0880400c >> 2),
    0x0c000000 | (0x08804010 >> 2), 0x1000fffc,
};
""" + body + r"""
int main(void) {
    uint32_t dest[4] = {0};
    target = 0x80100000;
    OotPspMeRender_LoadCode(dest, 12);
    assert(gOotPspMeRenderMeState.renderBody == gfx_run_body && !dest[0] && !phase);
    target = 0x08100000;
    OotPspMeRender_LoadCode(dest, 16);
    assert(gOotPspMeRenderMeState.renderBody == gfx_run_body && !dest[0] && !phase);
    target = 0x80100000;
    OotPspMeRender_LoadCode(dest, 16);
    assert((uintptr_t)gOotPspMeRenderMeState.renderBody == target + 4 && phase == 2);
    assert(dest[0] == 0x08040000 && dest[1] == 0x0c040003);
    assert(dest[2] == __oot_render_code[2] && dest[3] == __oot_render_code[3]);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "me-code"
    subprocess.run(["cc", "-std=c11", "-x", "c", "-", "-o", exe], input=source, text=True, check=True)
    subprocess.run([exe], check=True)
print("ME code relocation, cache ordering and fallback passed")
