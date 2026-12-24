"""Exercise the Vita draw optimizations with a recording GL stub."""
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
typedef int GLint;
typedef unsigned GLuint;
static int uploads, lights;
#define glUseProgram(id) ((void)0)
#define glUniform1i(...) (++uploads)
#define glUniform1f(...) (++uploads)
#define glUniform2f(...) (++uploads)
#define glUniform4f(...) (++uploads)
#define glUniform4fv(...) (++uploads)
#define PcGu_ApplyLighting(s) (++lights)
"""
test += section("typedef struct PcGuVertex {", "static GLuint sFramebuffer")
test += section("typedef struct PcGuProgram {", "/* Last GL state")
test += section("static void PcGu_ColorToFloats(", "static void PcGu_Identity(")
test += section("#ifdef TARGET_VITA\nstatic inline bool PcGu_UniformChanged", "static void PcGu_Draw(")
test += section("static void PcGu_ExpandFog(", "#endif")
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

    sGeneral.id = 1;
    sModulate.id = 2;
    sTargetWidth = 960;
    sTargetHeight = 544;
    PcGu_ApplyUniforms(&sState, false, true, false);
    assert(sActive == &sModulate && uploads == 11);
    uploads = 0;
    for (int i = 0; i < 100; i++) PcGu_ApplyUniforms(&sState, false, true, false);
    assert(uploads == 0);
    sState.enabled[GU_TEXTURE_2D] = true;
    sState.texture = 4;
    PcGu_ApplyUniforms(&sState, true, false, false);
    assert(uploads == 2);
    sState.projection[15] = 1;
    PcGu_ApplyUniforms(&sState, true, true, false);
    assert(uploads == 3);
    sState.enabled[GU_ALPHA_TEST] = true;
    sState.alphaRef = 123;
    PcGu_ApplyUniforms(&sState, true, true, true);
    assert(uploads == 17 && sActive == &sGeneral && sGeneral.cutoff == 123 && lights == 0);
    sState.enabled[GU_LIGHTING] = true;
    PcGu_ApplyUniforms(&sState, true, true, false);
    assert(uploads == 18 && lights == 1);
    sState.enabled[GU_ALPHA_TEST] = false;
    sState.texScale[0] = 0.5f;
    PcGu_ApplyUniforms(&sState, true, true, false);
    assert(sActive == &sModulate && uploads == 20 && lights == 2);
    assert(sModulate.texTransform[0] == 0.5f && sGeneral.texTransform[0] == 0);
    puts("2048 fog vertices matched. Shader switches, lighting and redundant upload checks passed.");
}
"""
with tempfile.TemporaryDirectory() as temp:
    exe = Path(temp) / "draw"
    subprocess.run(["cc", "-std=c11", "-O2", f"-I{gfx}", "-x", "c", "-", "-o", exe],
                   input=test, text=True, check=True)
    subprocess.run([exe], check=True)
