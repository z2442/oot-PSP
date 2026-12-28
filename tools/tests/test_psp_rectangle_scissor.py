#!/usr/bin/env python3
"""Check letterbox clipping and shared HUD/minimap rectangle scaling."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
interpreter = (ROOT / "src/port/psp/gfx/gfx_fast3d.c").read_text()
backend = (ROOT / "src/port/psp/gfx/gfx_scegu.c").read_text()
minimap = (ROOT / "src/code/z_map_exp.c").read_text().split("void Minimap_Draw(PlayState* play) {", 1)[1]
assert minimap.index("gOotPspSetHudAnchor(OVERLAY_DISP++, OOT_PSP_HUD_ANCHOR_RIGHT)") < minimap.index("if (play->pauseCtx.state")


def section(source, start, end):
    offset = source.index(start)
    return source[offset:source.index(end, offset)]


preamble = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#define G_MDSFT_CYCLETYPE 20
#define G_MDSFT_TEXTFILT 12
#define G_CYC_COPY (2U<<20)
#define G_TF_POINT 0
#define Z_CMP 16
#define Z_UPD 32
#define G_ZBUFFER 1
#define HALF_SCREEN_WIDTH 160
#define HALF_SCREEN_HEIGHT 120
#define SCREEN_WIDTH 320
#define SCREEN_HEIGHT 240
#define RATIO_X (gfx_current_dimensions.width / 320.0f)
#define RATIO_Y (gfx_current_dimensions.height / 240.0f)
#define _UNUSED(x) ((void)(x))
static int SCR_WIDTH, SCR_HEIGHT;
struct XYWidthHeight { uint16_t x,y,width,height; };
struct VertexColor { uint16_t x,y; };
static struct { unsigned width,height; } gfx_current_dimensions={480,272};
static struct {
    uint32_t other_mode_h,other_mode_l;
    struct XYWidthHeight viewport,scissor;
    bool viewport_or_scissor_changed;
} rdp;
static struct { uint32_t geometry_mode; struct VertexColor loaded_vertices_2D[2]; } rsp;
static struct XYWidthHeight drawn_scissor,drawn_viewport;
static int scissor_calls;
static int sScissorBounds[4];
static bool sFullDisplay;
static float sClipProjection[4][4];
static float hudOffset,aspectScale=1;
static struct VertexColor rectangle[2];
static void sceGuViewport(int x,int y,int w,int h) { (void)x;(void)y;(void)w;(void)h; }
static void sceGuScissor(int x,int y,int r,int b) { (void)x;(void)y;(void)r;(void)b;scissor_calls++; }
static void gfx_mark_tri_pipeline_dirty(void) {}
static float gfx_hud_anchor_offset_pixels(void) { return hudOffset; }
static float gfx_adjust_x_for_aspect_ratio(float x) { return x*aspectScale; }
static void gfx_sp_tri1_2d(int a,int b,int c) {
    (void)a;(void)b;(void)c;
    drawn_scissor=rdp.scissor;
    drawn_viewport=rdp.viewport;
    memcpy(rectangle,rsp.loaded_vertices_2D,sizeof(rectangle));
}
'''
tests = r'''
#define TARGET_PSP 1
#define Z_POS 2
#define Z_NEG 1
#define CLIP_TEST_FLAGS 63
struct Corner { float _x,_y,_w; };
static bool needs_side_clip(struct Corner* v1,struct Corner* v2,struct Corner* v3) {
    const uint32_t clip_flags=16; // X_NEG
''' + section(interpreter, "        bool needsClip =", "        const uint32_t cull_mode =") + r'''
    return needsClip;
}
static void check_guard_band(void) {
    // The game calls both of these full viewports. Only one fills the LCD.
    SCR_WIDTH=480; SCR_HEIGHT=272;
    sClipProjection[2][3]=-1;
    rsp.geometry_mode=G_ZBUFFER;
    struct XYWidthHeight room={0,0,320,240},lcd={0,0,480,272},bars={0,36,480,200};
    gfx_current_dimensions.width=320;gfx_current_dimensions.height=240;
    sFullDisplay=gfx_scegu_uses_full_display();
    assert(!gfx_can_use_guard_band(&room,&room));
    gfx_current_dimensions.width=480;gfx_current_dimensions.height=272;
    sFullDisplay=gfx_scegu_uses_full_display();
    assert(gfx_can_use_guard_band(&lcd,&lcd));
    assert(!gfx_can_use_guard_band(&lcd,&bars));
    assert(!gfx_can_use_guard_band(&room,&lcd));
    // Two adjacent triangles share an edge crossing the right plane. Only
    // one has a third corner beyond the guard band. Skybox SETUPDL_40
    // disables depth and must clip that shared edge identically on both.
    rdp.viewport=rdp.scissor=lcd;
    struct Corner a={0.8f,0,1},b={1.3f,0.5f,1},c={0.6f,0.8f,1},d={2.2f,-0.5f,1};
    assert(!needs_side_clip(&a,&b,&c));
    assert(needs_side_clip(&b,&a,&d));
    rsp.geometry_mode=0;
    assert(needs_side_clip(&a,&b,&c));
    assert(needs_side_clip(&b,&a,&d));
    rsp.geometry_mode=G_ZBUFFER;
    sClipProjection[2][3]=0;
    assert(!gfx_can_use_guard_band(&lcd,&lcd));
}

static void check_letterbox(unsigned width, unsigned height) {
    struct XYWidthHeight viewport={10,20,300,200};
    struct XYWidthHeight full={0,0,width,height};
    rdp.viewport=viewport;
    rsp.geometry_mode=0x1234;
    for (unsigned bar=0;bar<=32;bar++) {
        unsigned pixels=(bar*height+120)/240;
        struct XYWidthHeight letterbox={0,pixels,width,height-2*pixels};
        gfx_dp_set_scissor(0,0,bar*4,320*4,(240-bar)*4);
        assert(memcmp(&rdp.scissor,&letterbox,sizeof(letterbox))==0);
        /* Environment_DrawSkyboxFilters fills the screen in one-cycle mode,
         * with the scene's letterbox scissor still active. */
        gfx_draw_rectangle(0,0,319*4,239*4,true,true);
        assert(memcmp(&drawn_scissor,&letterbox,sizeof(letterbox))==0);
        assert(memcmp(&drawn_viewport,&full,sizeof(full))==0);
        assert(memcmp(&rdp.viewport,&viewport,sizeof(viewport))==0);
        assert(memcmp(&rdp.scissor,&letterbox,sizeof(letterbox))==0);
        assert(rsp.geometry_mode==0x1234);
        gfx_scegu_set_scissor(letterbox.x,letterbox.y,letterbox.width,letterbox.height);
        int calls=scissor_calls;
        gfx_scegu_set_viewport(0,0,width,height);
        assert(scissor_calls==calls);
        /* Gfx_SetupFrame explicitly selects a full scissor for OVERLAY_DISP,
         * so the black fill rectangles must be able to cover both bars. */
        gfx_dp_set_scissor(0,0,0,320*4,240*4);
        gfx_draw_rectangle(0,0,320*4,bar*4,false,true);
        assert(memcmp(&drawn_scissor,&full,sizeof(full))==0);
        assert(rectangle[0].y==0 && rectangle[1].y==sScissorBounds[1]);
        gfx_draw_rectangle(0,(240-bar)*4,320*4,240*4,false,true);
        assert(memcmp(&drawn_scissor,&full,sizeof(full))==0);
        assert(rectangle[0].y==sScissorBounds[3] && rectangle[1].y==height);
    }
}

int main(void) {
    check_guard_band();
    // The gameplay minimap and its markers share the same right-anchored
    // scale as HUD buttons across LCD/TV and both aspect settings.
    const unsigned widths[]={362,480,640,720,320},heights[]={272,272,480,480,240};
    for (unsigned mode=0;mode<5;mode++) {
        gfx_current_dimensions.width=widths[mode];gfx_current_dimensions.height=heights[mode];
        SCR_WIDTH=mode<2 ? 480 : mode<4 ? 720 : 320;
        SCR_HEIGHT=heights[mode];
        check_letterbox(widths[mode],heights[mode]);
        float scale=heights[mode]/240.0f;
        aspectScale=(heights[mode]*(4.0f/3))/widths[mode];
        hudOffset=fmaxf(0,(widths[mode]-320*scale)*0.5f);
        float shift=widths[mode]*0.5f-160*scale+hudOffset;
        gfx_draw_rectangle(240*4,150*4,304*4,220*4,false,false);
        assert(fabsf(rectangle[0].x-(240*scale+shift))<1.01f);
        assert(fabsf(rectangle[1].x-rectangle[0].x-64*scale)<1.01f);
        assert(fabsf(rectangle[1].y-rectangle[0].y-70*scale)<1.01f);
        gfx_draw_rectangle(260*4,180*4,268*4,188*4,false,false);
        assert(fabsf(rectangle[0].x-(260*scale+shift))<1.01f);
        assert(fabsf(rectangle[0].y-180*scale)<1.01f);
        // Orthographic compass arrows use centered coordinates; their GU
        // projection must land on the same point as the rectangle marker.
        float arrowX=((260-160)/160.0f*aspectScale+2*hudOffset/widths[mode]+1)*widths[mode]*0.5f;
        assert(fabsf(arrowX-rectangle[0].x)<1.01f);
    }
    puts("Rectangle scissoring and minimap/HUD scaling, markers and compass alignment passed for LCD/TV 4:3 and widescreen");
}
'''

with tempfile.TemporaryDirectory(prefix="oot-rectangle-scissor-") as directory:
    path = Path(directory)
    (path / "test.c").write_text(
        preamble
        + section(interpreter, "static int gfx_screen_edge_y(", "static void gfx_dp_set_texture_image(")
        + section(interpreter, "static void gfx_draw_rectangle(", "#if GFX_PSP_GE\ntypedef struct GfxRectAxisSegment")
        + section(interpreter, "static inline bool gfx_can_use_guard_band(", "#endif")
        + section(backend, "bool gfx_scegu_uses_full_display(", "static void gfx_scegu_set_use_alpha(")
        + tests
    )
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(path / "test.c"), "-lm", "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
