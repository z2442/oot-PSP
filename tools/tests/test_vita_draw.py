"""Exercise Vita vertex decoding and native GXM submission with host memory."""
from pathlib import Path
import subprocess
import tempfile

gfx = Path(__file__).resolve().parents[2] / "src/port/pc/gfx"
source = (gfx / "gfx_pc_gu.c").read_text()


def section(start, end):
    pos = source.index(start)
    return source[pos:source.index(end, pos)]


test = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gfx_pc_gu_constants.h"
#define TARGET_VITA
#include "gfx_pc_gu_state.h"
static PcGuState sState;
"""
test += section("static size_t PcGu_Align(", "static void PcGu_Draw(")
test += section("static void PcGu_ExpandFog(", "#endif")
source = (gfx.parent.parent / "vita/gxm.c").read_text()
test += r"""
#define W 960
#define H 544
#define GXM_CACHE_BYTES 512
#define GXM_TEXTURE_SLOTS 2
static uint8_t cache[GXM_CACHE_BYTES];
static size_t cacheUsed;
static void *textures[3];
static int waits;
static void finish(void) { waits++; }
static bool texture(void** tex, void* data, int w, int h, bool linear) {
    *tex = data;
    return true;
}
static PcGuVertex recorded[6];
static void Gxm_Draw(const PcGuState* state, const PcGuVertex* vertices, size_t count, bool through) {
    assert(count == 6 && through);
    sState = *state;
    memcpy(recorded, vertices, sizeof(recorded));
}
"""
test += section("void Gxm_ResetTextures(", "static SceGxmBlendFactor factor(")
test += section("void Gxm_Clear(", "static void overlay(")
test += r"""
int main(void) {
    uint8_t input[24 * 1024];
    PcGuVertex output[1024], expected;
    for (size_t i = 0; i < sizeof(input); i++) input[i] = rand();
    for (int textured = 0; textured <= 1; textured++) {
        PcGuVertexLayout layout;
        PcGu_ComputeLayout(GU_COLOR_8888 | GU_VERTEX_32BITF | (textured ? GU_TEXTURE_32BITF : 0), &layout);
        PcGu_ExpandFog(output, input, 1024, textured);
        for (int i = 0; i < 1024; i++) {
            PcGu_DecodeVertex(input + i * layout.stride, &layout, false, &expected);
            assert(!memcmp(&expected, output + i, sizeof(expected)));
        }
    }

    uint32_t pixels[20];
    for (int i = 0; i < 20; i++) pixels[i] = i + 1;
    Gxm_Upload(1, 5, 4, pixels);
    assert(cacheUsed == 128 && textures[1] == cache);
    for (int y = 0; y < 4; ++y)
        assert(!memcmp(cache + 32*y, pixels + 5*y, 20));
    Gxm_Upload(2, 10, 2, pixels);
    assert(cacheUsed == 256 && textures[2] == cache + 128 && !waits);
    Gxm_ResetTextures(NULL);
    assert(!cacheUsed && !textures[1] && !textures[2] && waits == 1);

    PcGuState clear = { .clearDepth = 1234, .clearColor = 0x11223344, .scissor = {5, 6, 9, 12} };
    Gxm_Clear(&clear, GU_DEPTH_BUFFER_BIT);
    assert(sState.enabled[GU_DEPTH_TEST] && sState.pixelMask == ~0U);
    assert(recorded[0].x == 0 && recorded[4].x == W && recorded[4].y == H);
    assert(recorded[0].z == 1234 && sState.depthFunc == GU_ALWAYS);
    clear.enabled[GU_SCISSOR_TEST] = true;
    Gxm_Clear(&clear, GU_COLOR_BUFFER_BIT);
    assert(!sState.enabled[GU_DEPTH_TEST] && !sState.pixelMask);
    assert(recorded[0].x == 5 && recorded[0].y == 6 && recorded[4].x == 9 && recorded[4].y == 12);
    assert(!memcmp(recorded[0].color, &clear.clearColor, 4));
    puts("Vita fog vertices, GXM texture stride, cache reuse and masked clears passed.");
}
"""
with tempfile.TemporaryDirectory() as temp:
    exe = Path(temp) / "draw"
    subprocess.run(["cc", "-std=c11", "-O2", f"-I{gfx}", "-x", "c", "-", "-o", exe],
                   input=test, text=True, check=True)
    subprocess.run([exe], check=True)
