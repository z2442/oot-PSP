#!/usr/bin/env python3
"""Exercise owned render history independently of the game and the PSP SDK."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PORT = ROOT / 'src/port/psp'
play = (ROOT / 'src/code/z_play.c').read_text()
late_view = play[play.index('    if (this->view.unk_124 != 0)'):play.index('    Camera_Finish(GET_ACTIVE_CAM(this));', play.index('Play_Draw_skip:'))]
TEST = r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "oot_psp_frame_interpolation.h"
static float arena[2100][4][4];
static int state, actorA, actorB, siteA, siteB;
static void matrix(float value[4][4], float x) {
    memset(value, 0, 16*sizeof(float));
    for (int i=0;i<4;i++) value[i][i]=1;
    value[3][0]=x;
}
static void begin(int scene, int room, int camera, int enabled) {
    OotPspFrameInterpolation_Begin(&state,scene,room,camera,enabled);
    OotPspFrameInterpolation_SetWorldScope(1);
}
static void record(int slot, void* owner, void* site, float x) {
    matrix(arena[slot],x);
    OotPspFrameInterpolation_SetIdentity(owner);
    OotPspFrameInterpolation_Record(arena[slot],arena[slot],site);
}
static void submit(void) {
    unsigned current, previous; int valid;
    OotPspFrameInterpolation_CaptureRender(&current,&previous,&valid);
    OotPspFrameInterpolation_BindRender(current,previous,valid);
}
static void expect(int slot, float x) {
    float value[4][4];
    memcpy(value,arena[slot],sizeof(value));
    OotPspFrameInterpolation_Resolve(arena[slot],value);
    assert(fabsf(value[3][0]-x)<0.001f);
}
#define PLATFORM_PSP 1
#define TRANS_MODE_OFF 0
#define SKYBOX_UNSET_1D 29
#define Camera_Update(camera) ((void)0)
static void record_view(float degrees) {
    float angle=degrees*0.01745329252f;
    matrix(arena[22],0);
    arena[22][0][0]=arena[22][2][2]=cosf(angle);
    arena[22][0][2]=sinf(angle); arena[22][2][0]=-sinf(angle);
    OotPspFrameInterpolation_Record(arena[22],arena[22],&siteA);
}
#define View_UpdateViewingMatrix(view) record_view(finalEye)
#define Skybox_UpdateMatrix(ctx,x,y,z) record(23,&state,&siteB,finalEye)
static void late_camera(float finalEye) {
    struct {
        struct { int unk_124; } view;
        struct { int state; } pauseCtx;
        struct { int skyboxDisabled; } envCtx;
        int skyboxId,transitionMode;
    } play={.view={1},.skyboxId=1}, *this=&play;
''' + late_view + r'''
}
static void check_camera(void) {
    OotPspFrameInterpolation_Reset();
    for (int tick=1;tick<=2;tick++) {
        begin(1,2,3,1);
        // The initial view still holds the last tick's eye until the player has drawn.
        record_view(30*(tick-1));
        record(23,&state,&siteB,30*(tick-1));
        OotPspFrameInterpolation_SetWorldScope(0);
        late_camera(30*tick);
        OotPspFrameInterpolation_End(); submit();
    }
    for (int pass=1;pass<=3;pass++) {
        OotPspFrameInterpolation_SetFraction(pass/3.0f);
        float view[4][4];
        memcpy(view,arena[22],sizeof(view));
        OotPspFrameInterpolation_Resolve(arena[22],view);
        float yaw=atan2f(view[0][2],view[0][0])*57.29578f;
        assert(fabsf(yaw-(30+10*pass))<0.2f);
        expect(23,30+10*pass);
    }
}
static void check_weapon_string(float rotation) {
    // Rest, draw, release, rebound, settle. The hand keeps moving even
    // when the string is flat and its local Y basis has zero length.
    const float stretch[]={0,0,1,0.5f,-0.4f,-0.07f,0.134f,0};
    OotPspFrameInterpolation_Reset();
    for (unsigned tick=0;tick<sizeof(stretch)/sizeof(*stretch);tick++) {
        begin(1,2,3,1);
        record(24,&actorA,&siteA,3*tick);
        for (int slot=25;slot<=26;slot++) {
            matrix(arena[slot],3*tick);
            float angle=rotation*stretch[tick];
            arena[slot][0][0]=cosf(angle);
            arena[slot][0][1]=stretch[tick]*sinf(angle);
            arena[slot][1][0]=-sinf(angle);
            arena[slot][1][1]=stretch[tick]*cosf(angle);
            OotPspFrameInterpolation_Record(arena[slot],arena[slot],&siteB);
        }
        // Mark only the weapon string. An ordinary limb must still snap.
        OotPspFrameInterpolation_MarkWeaponString(arena[25]);
        OotPspFrameInterpolation_End(); submit();
        if (!tick) continue;
        for (int pass=1;pass<=3;pass++) {
            float value[4][4], t=pass/3.0f;
            OotPspFrameInterpolation_SetFraction(t);
            expect(24,3*(tick-1)+pass);
            expect(25,3*(tick-1)+pass);
            memcpy(value,arena[25],sizeof(value));
            OotPspFrameInterpolation_Resolve(arena[25],value);
            float oldY=stretch[tick-1]*cosf(rotation*stretch[tick-1]);
            assert(fabsf(value[1][1]-(oldY*(1-t)+arena[25][1][1]*t))<0.00001f);
            if (stretch[tick]*stretch[tick-1]<=0) expect(26,3*tick);
        }
    }
}
int main(void) {
    check_weapon_string(0); // Bow
    check_weapon_string(-0.2f); // Slingshot
    check_camera();
    OotPspFrameInterpolation_Reset();
    assert(!OotPspFrameInterpolation_HasSample());
    begin(1,2,0,1);
    record(0,&actorA,&siteA,0); record(1,&actorA,&siteA,10);
    record(2,&actorB,&siteA,100);
    OotPspFrameInterpolation_End(); submit();
    OotPspFrameInterpolation_SetFraction(0.5f); expect(0,0); // first sample snaps
    // Reverse actor draw order and use a different graphics arena.
    begin(1,2,0,1);
    record(3,&actorB,&siteA,160);
    record(4,&actorA,&siteA,60); record(5,&actorA,&siteA,70);
    OotPspFrameInterpolation_End(); submit();
    memset(arena[0],0xff,3*sizeof(arena[0])); // old arena may already be reused
    for (int pass=1;pass<=3;pass++) {
        OotPspFrameInterpolation_SetFraction(pass/3.0f);
        expect(3,100+20*pass); expect(4,20*pass); expect(5,10+20*pass);
    }
    assert(arena[4][3][0]==60); // Resolve never patches the display-list matrix
    // An allocation reused by another actor must not inherit its pose.
    OotPspFrameInterpolation_ForgetIdentity(&actorB);
    begin(1,2,0,1);
    record(6,&actorA,&siteA,120); // topology changed: 2 limbs -> 1
    record(7,&actorB,&siteA,220);
    record(8,&actorA,&siteB,999); // new draw site
    OotPspFrameInterpolation_End(); submit();
    OotPspFrameInterpolation_SetFraction(0.5f);
    expect(6,120); expect(7,220); expect(8,999);
    // Context changes, including changes during Update, invalidate matching.
    begin(1,2,0,1);
    record(9,&actorA,&siteA,180);
    OotPspFrameInterpolation_SetContext(1,2,1);
    OotPspFrameInterpolation_End(); submit();
    OotPspFrameInterpolation_SetFraction(0.5f); expect(9,180);
    begin(1,3,1,1); record(10,&actorA,&siteA,240);
    OotPspFrameInterpolation_End(); submit(); OotPspFrameInterpolation_SetFraction(0.5f); expect(10,240);
    begin(2,3,1,1); record(11,&actorA,&siteA,300);
    OotPspFrameInterpolation_End(); submit(); OotPspFrameInterpolation_SetFraction(0.5f); expect(11,300);
    // Teleports and 180-degree flips snap rather than collapse the skeleton.
    begin(2,3,1,1); record(12,&actorA,&siteA,5000);
    OotPspFrameInterpolation_End(); submit(); OotPspFrameInterpolation_SetFraction(0.5f); expect(12,5000);
    begin(2,3,1,1); record(13,&actorA,&siteA,5060);
    arena[13][0][0]=-1; arena[13][2][2]=-1;
    OotPspFrameInterpolation_Record(arena[13],arena[13],&siteA);
    OotPspFrameInterpolation_End(); submit(); OotPspFrameInterpolation_SetFraction(0.5f); expect(13,5060);
    // Disabled scope excludes HUD and UI matrices; disabled capture severs history.
    begin(2,3,1,1); OotPspFrameInterpolation_SetWorldScope(0);
    record(14,&actorA,&siteA,5120); OotPspFrameInterpolation_End(); submit();
    assert(!OotPspFrameInterpolation_HasSample());
    begin(2,3,1,0); record(15,&actorA,&siteA,5180); OotPspFrameInterpolation_End(); submit();
    assert(!OotPspFrameInterpolation_HasSample());
    begin(2,3,1,1); record(16,&actorA,&siteA,5240); OotPspFrameInterpolation_End(); submit();
    OotPspFrameInterpolation_SetFraction(0.5f); expect(16,5240);
    // A later conversion at the same address updates one entry, not limb count.
    begin(2,3,1,1); record(17,&actorA,&siteA,5250); record(17,&actorA,&siteA,5300);
    OotPspFrameInterpolation_End(); submit(); OotPspFrameInterpolation_SetFraction(0.5f); expect(17,5270);
    OotPspFrameInterpolation_SetFraction(NAN); expect(17,5300);
    // Overflow is bounded and invalidates the sample instead of blending partial poses.
    begin(2,3,1,1);
    for (int i=0;i<2100;i++) record(i,&actorA,&siteA,i);
    OotPspFrameInterpolation_End(); submit(); assert(!OotPspFrameInterpolation_HasSample());
    begin(2,3,1,1); record(18,&actorA,&siteA,5360); OotPspFrameInterpolation_End(); submit();
    OotPspFrameInterpolation_SetFraction(0.5f); expect(18,5360);
    OotPspFrameInterpolation_Reset(); expect(18,5360);
#if OOT_PSP_ME_RENDER
    // The Media Engine renders a submitted sample while the game records the
    // next tick into a third history: the bound frame must not change.
    begin(2,3,1,1); record(19,&actorA,&siteA,6000); OotPspFrameInterpolation_End(); submit();
    begin(2,3,1,1); record(20,&actorA,&siteA,6060); OotPspFrameInterpolation_End(); submit();
    begin(2,3,1,1); record(21,&actorA,&siteA,9999); // next tick, still recording
    OotPspFrameInterpolation_SetFraction(0.5f); expect(20,6030);
    OotPspFrameInterpolation_End(); expect(20,6030); // not yet submitted
    submit(); expect(21,9999); // teleport snaps
    puts("Frame interpolation: bound sample survives the next tick (ME render)");
#endif
    puts("Frame interpolation: identity, arena reuse, poses, context, discontinuities, UI, overflow passed");
}
'''
with tempfile.TemporaryDirectory(prefix='oot-interpolation-') as directory:
    path = Path(directory)
    (path/'test.c').write_text(TEST)
    for me_render in ('0', '1'):
        subprocess.run([os.environ.get('CC','cc'), '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                        '-DOOT_PSP_ME_RENDER=' + me_render,
                        '-I'+str(PORT), str(path/'test.c'), str(PORT/'oot_psp_frame_interpolation.c'),
                        '-lm', '-o', str(path/'test')], check=True)
        subprocess.run([str(path/'test')], check=True)
