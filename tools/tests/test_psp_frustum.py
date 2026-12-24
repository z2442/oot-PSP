#!/usr/bin/env python3
"""Check CPU/GU clip-volume agreement and roads crossing screen/near edges."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
source = (ROOT / "src/port/psp/gfx/gfx_fast3d.c").read_text()


def section(start, end):
    offset = source.index(start)
    return source[offset:source.index(end, offset)]


preamble = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <math.h>
#include <string.h>
struct RGBA { uint8_t r,g,b,a; };
struct LoadedVertex {
    float x,y,z,w,_x,_y,_z,_w,u,v; struct RGBA color;
    uint8_t clip_rej,fog_alpha; uint16_t padding; float normal[3]; uint32_t lighting;
};
static bool anchored,sHudViewportFullscreen,sStretchWorld;
static float sNdcAspectScale,sHudAnchorOffsetNdc,uploaded[4][4];
static float sUploadedProjection[4][4],sClipProjection[4][4];
static bool sUploadedProjectionValid;
typedef struct { float m[4][4]; } ScePspFMatrix4;
#define GU_PROJECTION 0
static unsigned uploads;
static void sceGuSetMatrix(unsigned mode,const ScePspFMatrix4* matrix) {
    assert(mode==GU_PROJECTION);uploads++;
    for (unsigned row=0;row<4;row++) for (unsigned col=0;col<4;col++) {
        uint32_t bits;memcpy(&bits,&matrix->m[row][col],sizeof(bits));
        bits &= 0xFFFFFF00U;memcpy(&uploaded[row][col],&bits,sizeof(bits));
    }
}
static struct { float P_matrix[4][4]; } rsp;
static bool gfx_hud_anchor_enabled(void) { return anchored; }
'''
projection = section("static inline void gfx_upload_projection_matrix(",
                     "static void gfx_apply_modelview_matrix(")
clip_x = section("static inline float gfx_transform_clip_x(", "static void gfx_update_screen_metrics(")
# Compile the production transform's projection selection alongside upload and clipping.
projection_name = re.search(r'const struct GfxVfpuTransformState transformState = \{\s*[^,]+,\s*(\w+(?:\.\w+)?),', source)[1]
projection += 'static const float (*cpu_projection(void))[4] { return ' + projection_name + '; }\n'
load_x = section("        float w = d->_w;", "        const float y = d->_y;")
classify = section("        uint32_t clipRej = 0;", "\n#if !defined(TARGET_PSP)\n        d->x = model_vec[0];")
clipping = section("// Bits for clipping", "static inline float vec3_dot(")
clipping += section("static inline float vec4_dot(", "static struct LoadedVertex temp_a[12];")
clipping += section("static struct LoadedVertex temp_a[12];", "static void gfx_flush(void) {")
wrappers = r'''
static float loaded_x(struct LoadedVertex* d) {
''' + load_x + r'''
    return x;
}
static void classify(struct LoadedVertex* d) {
    float x=d->_x,y=d->_y,z=d->_z,w=d->_w;
''' + classify + r'''
}
static void project(struct LoadedVertex* d) {
    const float (*cpu)[4]=cpu_projection();
    d->_x=d->x*cpu[0][0]+d->z*cpu[2][0]+cpu[3][0];
    d->_y=d->y*cpu[1][1];
    d->_z=d->z*cpu[2][2]+cpu[3][2];
    d->_w=d->z*cpu[2][3]+cpu[3][3];
    d->w=d->_w;classify(d);
}
static float area(const struct LoadedVertex* a,const struct LoadedVertex* b,const struct LoadedVertex* c) {
    float ax=a->_x/a->_w,ay=a->_y/a->_w,bx=b->_x/b->_w,by=b->_y/b->_w,cx=c->_x/c->_w,cy=c->_y/c->_w;
    return fabsf((bx-ax)*(cy-ay)-(by-ay)*(cx-ax))*0.5f;
}
static void inside(const struct LoadedVertex* v) {
    assert(v->_w>0);
    float epsilon=v->_w*0.00002f;
    assert(fabsf(v->_x)<=v->_w+epsilon && fabsf(v->_y)<=v->_w+epsilon && fabsf(v->_z)<=v->_w+epsilon);
}
'''
tests = r'''
int main(void) {
    // The actual load-time clip X must match the projection uploaded to GU
    // for world geometry, fullscreen anchored HUD and sub-viewport HUD.
    const float aspects[]={1,272.0f*(4.0f/3)/480,480.0f*(4.0f/3)/720};
    for (unsigned mode=0;mode<8;mode++) for (unsigned ratio=0;ratio<3;ratio++) {
        sStretchWorld=mode&4;
        anchored=mode&1;sHudViewportFullscreen=mode&2;sNdcAspectScale=aspects[ratio];sHudAnchorOffsetNdc=0.2f;
        memset(rsp.P_matrix,0,sizeof(rsp.P_matrix));
        for (unsigned i=0;i<4;i++) rsp.P_matrix[i][i]=1;
        gfx_apply_projection_matrix();
        // Stretch skips aspect correction for the world, keeping the HUD anchored.
        float expectedScale=((mode&2) && (!(mode&4) || (mode&1))) ? aspects[ratio] : 1.0f;
        float expectedOffset=((mode&2) && (mode&1)) ? 0.2f : 0.0f;
        assert(fabsf(uploaded[0][0]-expectedScale)<0.0001f);
        assert(fabsf(uploaded[3][0]-expectedOffset)<0.0001f);
        for (int step=-24;step<=24;step++) {
            float modelX=step/20.0f;
            const float (*cpu)[4]=cpu_projection();
            struct LoadedVertex d={._x=modelX*cpu[0][0]+cpu[3][0],._w=1};
            float gpuX=modelX*uploaded[0][0]+uploaded[3][0];
            assert(fabsf(loaded_x(&d)-gpuX)<0.000001f);
            assert(fabsf(gfx_transform_clip_x(modelX,1.0f)-gpuX)<0.00005f);
        }
    }
    sStretchWorld=false;
    // Matrix-command truncation matters when camera offsets cancel large
    // world coordinates. These positions come from Hyrule Field road meshes.
    // Keep full source precision for later matrix multiplication/cache keys.
    const float road[][3]={{-120,0,2220},{-371,0,3055},{-195,0,3218},
        {120,0,2220},{-1004,-100,3699},{-864,-106,3899}};
    anchored=false;
    const float camera[][4]={{1.234567f,0,0.145678f,-0.1234567f},
        {0,1.7654321f,-0.543210f,-0.54321f},
        {-0.234567f,0,-0.987654f,-0.987650f},
        {1023.9876f,0,2345.6789f,2356.9876f}};
    memcpy(rsp.P_matrix,camera,sizeof(camera));gfx_apply_projection_matrix();
    assert(memcmp(rsp.P_matrix,camera,sizeof(camera))==0);
    for (unsigned row=0;row<4;row++) for (unsigned col=0;col<4;col++) {
        float expected=col==2 ? uploaded[row][3]-2*uploaded[row][2] : uploaded[row][col];
        assert(cpu_projection()[row][col]==expected);
    }
    unsigned before=uploads;gfx_apply_projection_matrix();assert(uploads==before);
    float maxOldError=0;
    for (unsigned vertex=0;vertex<sizeof(road)/sizeof(road[0]);vertex++) {
        for (unsigned col=0;col<4;col++) {
            float original=camera[3][col],gpu=col==2 ? uploaded[3][3]-2*uploaded[3][2] : uploaded[3][col],cpu=cpu_projection()[3][col];
            for (unsigned row=0;row<3;row++) {
                original+=road[vertex][row]*camera[row][col];
                gpu+=road[vertex][row]*(col==2 ? uploaded[row][3]-2*uploaded[row][2] : uploaded[row][col]);
                cpu+=road[vertex][row]*cpu_projection()[row][col];
            }
            assert(cpu==gpu);
            if (fabsf(original-gpu)>maxOldError) maxOldError=fabsf(original-gpu);
        }
    }
    assert(maxOldError>0.01f);
    printf("Projection precision: GE float24 operands match CPU; old road-coordinate error %g\n",maxOldError);
    // Each individual rejection bit must select the plane which rejected it.
    const uint32_t bits[]={X_POS,X_NEG,Y_POS,Y_NEG,Z_POS,Z_NEG};
    for (unsigned plane=0;plane<6;plane++) {
        struct LoadedVertex input[3]={0},scratch[12],other[12],*out;
        for (unsigned i=0;i<3;i++) input[i]._w=1;
        float* coord=plane<2 ? &input[0]._x : (plane<4 ? &input[0]._y : &input[0]._z);
        *coord=(plane&1) ? 2 : -2;
        classify(&input[0]);assert(input[0].clip_rej==bits[plane]);
        memcpy(scratch,input,sizeof(input));
        unsigned count=clip_to_frustum(scratch,other,3,bits[plane],&out);
        assert(count==4);
        for (unsigned i=0;i<count;i++) inside(&out[i]);
    }
    anchored=false;sHudViewportFullscreen=true;sNdcAspectScale=aspects[1];
    memset(rsp.P_matrix,0,sizeof(rsp.P_matrix));
    rsp.P_matrix[0][0]=1.3f;rsp.P_matrix[1][1]=1.7f;
    rsp.P_matrix[2][2]=-(4000.0f+10)/(4000-10);
    rsp.P_matrix[3][2]=-2*4000.0f*10/(4000-10);rsp.P_matrix[2][3]=-1;
    gfx_apply_projection_matrix();
    unsigned sweeps=0;
    for (unsigned pose=0;pose<3;pose++) for (int pan=-1200;pan<=1200;pan+=10) {
        struct LoadedVertex quad[4]={
            {.x=-400+pan,.y=-80,.z=pose==0 ? -50 : (pose==1 ? -5 : 20)},
            {.x=400+pan,.y=-80,.z=pose==0 ? -50 : (pose==1 ? -5 : 20)},
            {.x=400+pan,.y=-80,.z=-1000}, {.x=-400+pan,.y=-80,.z=-1000}};
        for (unsigned i=0;i<4;i++) project(&quad[i]);
        // Clip the complete coplanar quad as a reference. The two original
        // path triangles must cover the same projected area without holes.
        struct LoadedVertex a[12],b[12],*polygon;memcpy(a,quad,sizeof(quad));
        unsigned n=clip_to_frustum(a,b,4,CLIP_TEST_FLAGS,&polygon);
        float expected=0,actual=0;
        for (unsigned i=0;i<n;i++) inside(&polygon[i]);
        for (unsigned i=1;i+1<n;i++) expected+=area(&polygon[0],&polygon[i],&polygon[i+1]);
        for (unsigned triangle=0;triangle<2;triangle++) {
            struct LoadedVertex* input[]={&quad[0],&quad[triangle+1],&quad[triangle+2]};
            unsigned flags=input[0]->clip_rej | input[1]->clip_rej | input[2]->clip_rej;
            struct LoadedVertex result[21];size_t count;
            gfx_clip_single_vert(result,&count,input,flags);
            for (unsigned i=0;i<count;i++) {
                inside(&result[i]);
                // Reproject the modelview positions actually submitted to GE.
                struct LoadedVertex repro=result[i];project(&repro);inside(&repro);
                float geZ=result[i].z*uploaded[2][2]+uploaded[3][2];
                float geW=result[i].z*uploaded[2][3]+uploaded[3][3];
                assert(geZ>=-geW*0.00002f && geZ<=geW*1.00002f);
                assert(fabsf(repro._x-result[i]._x)<0.002f);
            }
            for (unsigned i=0;i<count;i+=3) actual+=area(&result[i],&result[i+1],&result[i+2]);
        }
        assert(fabsf(actual-expected)<0.0001f);sweeps++;
    }
    printf("Frustum: CPU/GU agreement, all six planes and %u road edge/near-plane sweeps passed\n",sweeps);
}
'''
with tempfile.TemporaryDirectory(prefix="oot-frustum-") as directory:
    path = Path(directory)
    (path / "test.c").write_text(preamble + projection + clip_x + clipping + wrappers + tests)
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-function", "-Wno-unused-variable", str(path / "test.c"), "-lm",
                    "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], check=True)
