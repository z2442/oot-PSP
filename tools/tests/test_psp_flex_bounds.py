#!/usr/bin/env python3
"""Check the ME skeleton rejection test and its bounds against extracted objects."""

import math
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
objects = ROOT / "extracted/ntsc-1.0/assets/objects"
models = [
    ("Ge1", "ge1"), ("Ge2", "gla"), ("Ma1", "ma1"), ("Dog", "dog"),
    ("Niw_Girl", "gr"), ("Mu", "mu"), ("Tg", "mu"),
]
models.extend(("Hy", obj) for obj in "aob ahg bob boj bba bji cne cob".split())
for actor, obj in models:
    actor_file = ROOT / f"src/overlays/actors/ovl_En_{actor}/z_en_{actor.lower()}.c"
    path = objects / f"object_{obj}"
    actor_text = actor_file.read_text()
    data = "\n".join(f.read_text() for f in path.glob("*.inc.c"))
    if actor == "Ge2":
        radius, slot, extended = map(int, re.search(
            r"SKEL_BOUNDS_EXTENDED\((\d+), (\d+), (\d+)\)", actor_text).groups())
        # Verify the DFS slot actually used by SkelAnime_DrawFlexLimbOpa.
        limbs = re.findall(r"&(\w+),", (path / "gGerudoPurpleLimbs.inc.c").read_text())
        draws = []

        def visit(index):
            if index == 255:
                return
            limb = (path / (limbs[index] + ".inc.c")).read_text()
            dl = re.search(r"(\w+), // dList", limb)[1]
            if dl != "NULL":
                draws.append(dl)
            for link in re.findall(r"/\* (\d+) \*/ .*?// (?:child|sibling)", limb):
                visit(int(link))

        visit(0)
        assert draws[slot] == "gGerudoPurpleGlaiveDL"
        weapon = (path / "gGerudoPurpleGlaiveVtx.inc.c").read_text()
        weapon_dl = (path / "gGerudoPurpleGlaiveDL.inc.c").read_text()
        assert "gsSPMatrix" not in weapon_dl
        assert "gGerudoPurpleGlaiveVtx" not in data.replace(weapon_dl, "")
        points = re.findall(r"VTX\(\s*(-?\d+),\s*(-?\d+),\s*(-?\d+)", weapon)
        assert len(points) == weapon.count("VTX(")
        assert max(math.hypot(*map(int, v)) for v in points) <= extended
        data = data.replace(weapon, "")
    else:
        radius = int(re.search(r"SkelAnime_DrawFlexOpaBounded\([^;]*?,\s*(\d+)\);", actor_text)[1])
    vertices = re.findall(r"VTX\(\s*(-?\d+),\s*(-?\d+),\s*(-?\d+)", data)
    assert vertices, f"Extract object_{obj} before checking bounds"
    assert len(vertices) == data.count("VTX(")
    assert max(math.hypot(*map(int, v)) for v in vertices) <= radius
    assert not re.search(r"gsSP(BranchList|ModifyVertex|PopMatrix)", data)
    # These models use segment calls to select clothing colors.
    for call in re.findall(r"gsSPDisplayList\(([^)]+)\)", data):
        assert actor in ("Hy", "Mu", "Tg") and re.fullmatch(r"0x0[89ABC]000000", call)
    for matrix in re.findall(r"gsSPMatrix\(([^)]+)\)", data):
        assert re.fullmatch(r"0x0D[0-9A-Fa-f]{6}, G_MTX_NOPUSH \| G_MTX_LOAD \| G_MTX_MODELVIEW", matrix)
    print(f"object_{obj} fits radius {radius} across {len(vertices)} vertices")

source = (ROOT / "src/port/psp/gfx/gfx_fast3d.c").read_text()
start = source.index("static GFX_DL_HANDLER bool gfx_flex_outside(")
body = source[start:source.index("\n}", start) + 2]
program = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define GFX_DL_HANDLER
typedef float Mtx[4][4];
static Mtx poses[4], sClipProjection;
static struct { void* segments[16]; } rsp;
static bool gfx_native_range_contains(uintptr_t value, size_t bytes) {
    return value == (uintptr_t)poses && bytes <= sizeof(poses);
}
static void gfx_read_matrix(const int32_t* src, Mtx m) { memcpy(m, src, sizeof(Mtx)); }
""" + body + r"""
static float random_float(void) { return 2.0f * rand()/RAND_MAX - 1.0f; }
int main(void) {
    const unsigned params = (1u << 8) | 12;
    assert(!gfx_flex_outside(4, params));
    rsp.segments[13] = poses;
    for (int i=0; i<4; i++) {
        sClipProjection[i][i] = 1;
        for (int j=0; j<4; j++) poses[j][i][i] = 1;
    }
    for (int i=0; i<4; i++) poses[i][3][0] = 160;
    assert(gfx_flex_outside(4, params));
    assert(!gfx_flex_outside(4, params | (2u<<16) | (2u<<24)));
    poses[1][3][0] = 300;
    assert(gfx_flex_outside(4, params | (2u<<16) | (2u<<24)));
    poses[1][3][0] = 129;
    assert(!gfx_flex_outside(4, params));
    poses[1][3][0] = -160;
    assert(!gfx_flex_outside(4, params));
    poses[1][3][0] = 160;
    poses[1][1][3] = 0.1f;
    assert(!gfx_flex_outside(4, params));
    unsigned rejected = 0;
    for (int t=0; t<10000; t++) {
        for (int i=0;i<4;i++) for (int j=0;j<4;j++) {
            sClipProjection[i][j] = random_float();
            float center = random_float()*1000;
            for (int k=0;k<4;k++) poses[k][i][j] = j==3 ? (i==3) :
                (i==3 ? center + random_float()*100 : random_float());
        }
        if (!gfx_flex_outside(4, params)) continue;
        rejected++;
        unsigned common = 15;
        for (int k=0;k<4;k++) for (int v=0;v<32;v++) {
            float x[3], a[4], p[4];
            do {
                for (int i=0;i<3;i++) x[i] = random_float()*128;
            } while (x[0]*x[0]+x[1]*x[1]+x[2]*x[2] > 16384);
            for (int i=0;i<4;i++) a[i] = x[0]*poses[k][0][i] + x[1]*poses[k][1][i] +
                                         x[2]*poses[k][2][i] + poses[k][3][i];
            for (int i=0;i<4;i++) p[i] = a[0]*sClipProjection[0][i] + a[1]*sClipProjection[1][i] +
                                         a[2]*sClipProjection[2][i] + a[3]*sClipProjection[3][i];
            common &= (p[0] < -p[3]) | ((p[0] > p[3])<<1) | ((p[1] < -p[3])<<2) | ((p[1] > p[3])<<3);
        }
        assert(common);
    }
    assert(rejected > 100);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "bounds"
    subprocess.run(["cc", "-std=c11", "-O2", "-x", "c", "-", "-o", exe], input=program, text=True, check=True)
    subprocess.run([exe], check=True)
print("Flex culling passed boundary, mixed-plane and 10000 randomized pose checks")
