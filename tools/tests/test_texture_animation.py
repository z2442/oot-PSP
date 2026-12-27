"""Replay 60 Hz effects on PC, Vita and both PSP renderer paths."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
pc = root / "src/port/pc"
psp = root / "src/port/psp"
sched = (pc / "sched_pc.c").read_text()
gfx = """
#include <stdint.h>
#define G_DL 0xde
#define G_DL_NOPUSH 1
#define G_SETPRIMCOLOR 0xfa
#define G_SETENVCOLOR 0xfb
typedef struct { struct { uint32_t w0; WORD w1; } words; } Gfx;
typedef struct { struct { uint8_t pad[12], cn[4]; } v; } Vtx;
"""
test = r"""
#include <assert.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include "oot_texture_animation.h"
#include "oot_psp_frame_interpolation.h"
typedef uint32_t u32;
static uint64_t clockUsec;
static uint64_t OotPc_GetMicroseconds(void) { return clockUsec; }
static void OotPc_SleepMicroseconds(uint64_t duration) { clockUsec += duration; }
"""
test += sched[sched.index("#define OOT_PC_VI_RATE_HZ"):sched.index("static u32 OotPcSched_GetUpdateRate")]
test += sched[sched.index("static int OotPcSched_Pace"):sched.index("static void OotPcSched_ProcessGfxTask")]
test += r"""
static int state, actor;
static Gfx scroll, color;
static Vtx vertices[40];
static uint8_t tile[9][4096], mask[9][2048], fire[1024];

static void submit(void) {
    unsigned c, p;
    int valid;
    OotPspFrameInterpolation_End();
    OotPspFrameInterpolation_CaptureRender(&c, &p, &valid);
    OotPspFrameInterpolation_BindRender(c, p, valid);
}
static void record(int room, int y, int alpha) {
    OotPspFrameInterpolation_Begin(&state, 1, room, 3, 1);
    OotPspFrameInterpolation_SetWorldScope(1);
    static Gfx other;
    if (alpha == 210) OotTexture_RecordScroll(&other,2048);
    OotPspFrameInterpolation_SetIdentity(&actor);
    scroll.words.w0 = 0xf2000000u | y;
    scroll.words.w1 = 0x0107c000u | (y + 124);
    OotTexture_RecordScroll(&scroll, 2048);
    color.words.w0 = 0xfa000080;
    color.words.w1 = 0xaabbcc00u | alpha;
    OotTexture_RecordEffectColors(&color, &color+1);
    vertices[39].v.cn[3] = alpha;
    OotTexture_RecordVertexAlpha(vertices, 40);
    submit();
}
static void check(int y, int alpha) {
    assert(scroll.words.w0 == (0xf2000000u | y));
    assert(scroll.words.w1 == (0x0107c000u | (y+124)));
    assert(color.words.w1 == (0xaabbcc00u | alpha));
#ifdef TARGET_PSP
    const uint8_t* batch = OotTexture_GetVertexAlpha(vertices + 32, 8);
    assert(batch && batch[7] == alpha);
    assert(!OotTexture_GetVertexAlpha(vertices + 32, 9));
#else
    assert(vertices[39].v.cn[3] == alpha);
#endif
}
int main(void) {
    record(1, 2045, 240);
    OotTexture_AnimateTextures(3,3);
    record(1, 3, 210);
    OotTexture_AnimateTextures(1,3); check(2047, 230);
    OotTexture_AnimateTextures(2,3); check(1, 220);
    OotTexture_AnimateTextures(3,3); check(3, 210);
    record(1, 2045, 240);
    OotTexture_AnimateTextures(2,3); check(2047, 230);
    OotTexture_AnimateTextures(3,3); check(2045, 240);
#if OOT_PSP_ME_RENDER
    /* The driver is still rendering the bound pair when recording resumes. */
    record(1, 3, 210);
    OotPspFrameInterpolation_Begin(&state, 1, 1, 3, 1);
    vertices[39].v.cn[3] = 17;
    OotTexture_RecordVertexAlpha(vertices, 40);
    OotTexture_AnimateTextures(1,3); check(2047,230);
    OotTexture_AnimateTextures(3,3); check(3,210);
    assert(vertices[39].v.cn[3] == 17);
    submit();
#endif
    record(2, 10, 90);
    OotTexture_AnimateTextures(1,3); check(10,90);
    OotTexture_AnimateTextures(3,3); check(10,90);
    OotPspFrameInterpolation_ForgetIdentity(&actor);
    record(2, 12, 60);
    OotTexture_AnimateTextures(1,3); check(12,60);
    OotTexture_AnimateTextures(3,3); check(12,60);
    for (int k=0;k<1024;k++) fire[k] = k*13 + (k/32)*7;
    for (int t=0;t<9;t++) memset(mask[t],255-3*t,sizeof(mask[t]));
    for (int phase=0;phase<128;phase+=2) {
        OotPspFrameInterpolation_Begin(&state, 1, 1, 1, 1);
        for (int t=0;t<9;t++) assert(OotTexture_RecordTitleFire(tile[t],mask[t],fire,phase));
        submit();
        assert(OotPspFrameInterpolation_HasSample());
#if OOT_PSP_ME_RENDER
        OotPspFrameInterpolation_Begin(&state, 1, 1, 1, 1);
#endif
        uint8_t last[4096];
        for (int pass=1;pass<=3;pass++) {
            OotTexture_AnimateTextures(pass,3);
            if (pass>1) assert(memcmp(last,tile[0],4096));
            memcpy(last,tile[0],4096);
        }
        for (int t=0;t<9;t++) for (int i=0;i<4096;i++) {
            int pos = phase + 2*(i/64);
            int offset = (pos/4%32)*32 + (i%64)/2;
            int f = pos%4;
            int v = (fire[offset]*(4-f)+fire[(offset+32)%1024]*f+2)/4;
            int m = i%2 ? mask[t][i/2]&15 : mask[t][i/2]>>4;
            assert(tile[t][i] == (v*m+7)/15);
        }
    }
    OotPspFrameInterpolation_Begin(&state,1,1,1,0);
    assert(!OotTexture_RecordTitleFire(tile[0],mask[0],fire,0));
    assert(OotPcSched_Pace(3,0,3));
    clockUsec = 35000;
    assert(!OotPcSched_Pace(3,1,3));
    assert(OotPcSched_Pace(3,2,3));
    assert(OotPcSched_Pace(3,0,3) && clockUsec==49998);
    clockUsec += 500000;
    assert(!OotPcSched_Pace(3,1,3));
    assert(OotPcSched_Pace(3,2,3));
    puts("Fire, scroll wrap, warp and song fades, context changes and late passes passed");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    (path / "gfx.h").write_text(gfx)
    (path / "test.c").write_text(test)
    for target, word, me in (("PC", "uint32_t", 0), ("PC", "uint64_t", 0),
                             ("PSP", "uint32_t", 0), ("PSP", "uint32_t", 1)):
        subprocess.run(["cc", "-std=c11", "-O2", f"-DTARGET_{target}", f"-DOOT_PSP_ME_RENDER={me}", f"-DWORD={word}", f"-I{tmp}",
                        f"-I{pc}", f"-I{psp}", path / "test.c", psp / "oot_psp_frame_interpolation.c",
                        "-o", path / "test"], check=True)
        subprocess.run([path / "test"], check=True, cwd=tmp)
