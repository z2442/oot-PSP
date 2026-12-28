#!/usr/bin/env python3
"""Exercise actual command submission, cached uploads and fence/restart helpers."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
GFX = ROOT/'src/port/psp/gfx'
backend = (GFX/'gfx_scegu.c').read_text()

def function(name):
    match = re.search(r'^(?:static )?[^\n]*\b'+name+r'\([^;]*?\)\s*\{', backend, re.M)
    start = match.start()
    return backend[start:backend.index('\n}', backend.index('{', start))+2]+'\n'

stubs = r'''
#include <assert.h>
#define OOT_PSP_ZONE(zone) ((void)0) /* Release builds compile zones out. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "oot_psp_me_render.h"
static int onMe;
#define OotPspMeRender_OnMe() onMe
#include "gfx_psp_submit.c"
// Media Engine texture jobs: a queued job holds the stall at its gate until
// it completes; full publications drain; list restarts reset the queue.
static void* texGate;
static unsigned texDrains,texResets;
void* gfx_psp_me_tex_stall_limit(void* cursor) { return texGate ? texGate : cursor; }
void gfx_psp_me_tex_drain(void) { texGate=NULL; texDrains++; }
void gfx_psp_me_tex_list_reset(void) { assert(!texGate); texResets++; }
static unsigned int list[GFX_PSP_COMMAND_LIST_BYTES/sizeof(unsigned int)] __attribute__((aligned(64)));
static GfxPspGuDisplayList sdkList;
GfxPspGuDisplayList* gu_list=&sdkList;
int gu_curr_context=GU_DIRECT,gu_object_stack_depth,ge_list_executed[2]={7,8};
static unsigned updates,finishes,syncs,starts,fallbackDraws,fallbackAllocations,writebacks;
static void* published;
static unsigned publishedWords;
static int gpuNeedsSync;
static void* uploads[32];
static size_t uploadSizes[32];
static unsigned uploadHashes[32],uploadCount;
static unsigned hash(const void* data,size_t bytes) {
    unsigned h=2166136261U; const unsigned char* p=data;
    while (bytes--) h=(h^*p++)*16777619U;
    return h;
}
void sceKernelDcacheWritebackRange(const void* data,unsigned int bytes) {
    assert(((uintptr_t)data&63)==0 && (bytes&63)==0 && bytes>0);
    assert(uploadCount<32);
    uploads[uploadCount]=(void*)data;uploadSizes[uploadCount]=bytes;
    uploadHashes[uploadCount++]=hash(data,bytes);
    writebacks++; gpuNeedsSync=1;
}
int sceGeListUpdateStallAddr(int id,void* end) {
    assert(id==7 && end>=((void*)list) && end<=(void*)(list+sizeof(list)/sizeof(list[0])));
    // Every arena upload must reach RAM before the GE may execute its draw.
    // Only an open (not yet drawable) batch may remain unpublished.
    if (sReserveOpen) assert(sVertexArenaPublished==sReserveStart);
    else assert(sVertexArenaPublished==sVertexArenaUsed);
    published=end; publishedWords=(unsigned int*)end-list; updates++; return 0;
}
void sceGuDrawArray(int prim,int format,int count,const void* indices,const void* vertices) {
    (void)prim;(void)format;(void)count;(void)indices;(void)vertices;fallbackDraws++;
}
void* sceGuGetMemory(int bytes) { assert(bytes>0);fallbackAllocations++;return list; }
static void* sDrawBuffer=(void*)0x40044000;
static void* boundDrawBuffer;
static int sColorPixelFormat=3;
#define BUF_WIDTH 512
#define GU_LIST_COMMAND_RESERVE 4096
static int sceGuCheckList(void) { return (gu_list->current-gu_list->start)*sizeof(unsigned); }
int sceGuFinish(void) {
    *gu_list->current++=0x0f000000;*gu_list->current++=0x0c000000;
    sceGeListUpdateStallAddr(7,gu_list->current); finishes++; return 0;
}
// Mirror gfx_scegu.c: every backend finish publishes pending arena uploads.
#define sceGuFinish gfx_psp_submit_finish
static void sceGuSync(int mode,int what) {
    (void)mode;(void)what;
    // Delayed GPU reads must see the original immutable uploads at every fence.
    for (unsigned i=0;i<uploadCount;i++) assert(hash(uploads[i],uploadSizes[i])==uploadHashes[i]);
    uploadCount=0;gpuNeedsSync=0;syncs++;
}
static void sceGuStart(int mode,void* commands) {
    assert(!gpuNeedsSync && mode==GU_DIRECT && commands==list);
    gu_list->start=gu_list->current=list;
    boundDrawBuffer=(void*)0x40000000; // SDK restores its saved primary target.
    starts++;
}
static void sceGuDrawBufferList(int format,void* target,int width) {
    assert(format==sColorPixelFormat && width==512);boundDrawBuffer=target;
}
static void OotPsp_MemcpyVfpu(void* dst,const void* src,size_t bytes) { memcpy(dst,src,bytes); }
static void gfx_scegu_start_list(void);
void gfx_scegu_sync_texture_cache(void);
// Host builds are never the Media Engine: service calls run in place.
void OotPspMeRender_CallMain(void (*fn)(void*),void* data,size_t size) { (void)size;fn(data); }
// GE transfers queued by gfx_psp_submit_emit_copy.
static unsigned copyRows,copyBytes,texSyncs,texFlushes;
void sceGuTexSync(void) { texSyncs++; }
void sceGuTexFlush(void) { texFlushes++; }
void sceGuCopyImage(int psm,int sx,int sy,int w,int h,int srcw,void* src,int dx,int dy,int dstw,void* dst) {
    assert(psm==GU_PSM_4444 && !sx && !sy && !dx && !dy && w==srcw && w==dstw && w>=8 && w<=512 && (w&7)==0);
    assert(h>=1 && h<=512);
    memcpy(dst,src,(size_t)w*h*2); copyRows+=h; copyBytes+=(unsigned)w*h*2;
}
'''
helpers = ''.join(function(name) for name in ('gfx_scegu_reserve_list_memory',
    'gfx_scegu_sync_texture_cache_service', 'gfx_scegu_sync_texture_cache', 'gfx_scegu_start_list',
    'gfx_scegu_upload_vertices'))
helpers += backend[backend.index('typedef struct VertexColor {'):backend.index('} VertexColor;')+len('} VertexColor;')]
helpers += r'''
#define UNUSED __attribute__((unused))
#define GU_TEXTURE_16BIT 2
#define GU_COLOR_8888 28
#define GU_VERTEX_16BIT 256
#define GU_TRANSFORM_2D (1<<23)
#define sceGuDrawArray gfx_psp_submit_draw_array
#define SCR_WIDTH 480
#define SCR_HEIGHT 272
static struct { int width,height; } gfx_current_dimensions={362,272};
static void gfx_scegu_set_lighting(void* lighting) { assert(!lighting); }
#define is_shader_enabled(id) 1
#define gfx_scegu_apply_shader(shader) ((void)0)
'''
helpers += function('gfx_scegu_draw_triangles_2d')
tests = r'''
static void reset(void) {
    sceGuSync(0,0);gfx_scegu_start_list();updates=0;published=NULL;publishedWords=0;
}
static void draw(unsigned vertices) {
    gfx_psp_submit_draw_array(GU_TRIANGLES,0x123,vertices,NULL,(void*)0x08812000);
}
int main(void) {
    reset();
    for (int i=0;i<11;i++) draw(3);
    assert(updates==0); draw(3); assert(updates==1 && published==gu_list->current);
    assert(publishedWords==12*4); // VTYPE, BASE, VADDR, PRIM
    for (int i=0;i<12;i++) {
        unsigned* p=list+4*i;
        assert(p[0]==0x12000123 && p[1]==0x10080000 && p[2]==0x01812000 && p[3]==0x04030003);
    }
    reset();
    for (int i=0;i<9;i++) draw(66); // 9*22 triangles is below the triangle threshold.
    assert(updates==0); draw(66); assert(updates==1);
    reset();draw(663);assert(updates==1); // One large draw publishes immediately.
    reset();
    for (int i=0;i<11;i++) gfx_psp_submit_draw_array(GU_SPRITES,0,20,NULL,NULL);
    assert(updates==1 && publishedWords==11); // Sprite quads count as two triangles.
    reset();onMe=1;
    draw(3);assert(!updates);
    texGate=gu_list->current;
    gfx_psp_submit_draw_array(GU_SPRITES,0,2,NULL,NULL);
    assert(updates==1 && published==texGate && sPendingDraws==2);
    texGate=NULL;gu_object_stack_depth=1;
    gfx_psp_submit_draw_array(GU_SPRITES,0,2,NULL,NULL);
    assert(updates==1);
    gu_object_stack_depth=0;
    gfx_psp_submit_draw_array(GU_SPRITES,0,2,NULL,NULL);
    assert(updates==2 && published==gu_list->current && sPendingDraws==0);
    onMe=0;
    reset();
    gfx_psp_submit_draw_array(GU_TRIANGLES,0x987654,6,(void*)0x09876540,(void*)0x089abc00);
    const unsigned expected[]={0x12987654,0x10090000,0x02876540,0x10080000,0x019abc00,0x04030006};
    assert(memcmp(list,expected,sizeof(expected))==0);
    unsigned* cursor=gu_list->current;
    gfx_psp_submit_draw_array(GU_TRIANGLES,0,0,NULL,NULL);assert(cursor==gu_list->current);
    sceGuFinish();assert(updates==1 && publishedWords==8); // Below-threshold tail is not lost.
    reset();
    for (int mode=GU_TRIANGLE_STRIP;mode<=GU_TRIANGLE_FAN;mode++) {
        reset();gfx_psp_submit_draw_array(mode,0,222,NULL,NULL);assert(updates==1);
    }
    reset();gu_object_stack_depth=1;
    for (int i=0;i<20;i++) draw(3);
    assert(updates==0);gu_object_stack_depth=0;draw(3);assert(updates==1);
    reset();gu_curr_context=GU_CALL;draw(3);
    assert(fallbackDraws==1 && updates==0 && gu_list->current==list);
    assert(gfx_psp_submit_get_memory(4)==list && fallbackAllocations==1);gu_curr_context=GU_DIRECT;
    reset();
    unsigned* memory=gfx_psp_submit_get_memory(5);
    assert(memory==list+2 && gu_list->current==list+4 && updates==0);
    assert(list[0]==(0x10000000U|(((uintptr_t)(list+4)>>8)&0xf0000U)));
    assert(list[1]==(0x08000000U|((uintptr_t)(list+4)&0xffffffU)));
    assert(gfx_psp_submit_get_memory(0)==NULL && gfx_psp_submit_get_memory(-1)==NULL);
    draw(3);sceGuFinish();assert(updates==1);
    // Uploads are line aligned, immutable and distinct across material passes.
    // They are written back together, once, before the GE can see them.
    reset();writebacks=0;unsigned char source[128];memset(source,0x5a,sizeof(source));
    void* base=gfx_scegu_upload_vertices(source,65);
    assert(((uintptr_t)base&63)==0 && writebacks==0);
    memset(source,0xa5,sizeof(source));void* overlay=gfx_scegu_upload_vertices(source,65);
    assert((unsigned char*)overlay-(unsigned char*)base==128);
    assert(*(unsigned char*)base==0x5a && *(unsigned char*)overlay==0xa5 && writebacks==0);
    gfx_psp_submit_publish_vertices();
    assert(writebacks==1 && uploads[uploadCount-1]==base && uploadSizes[uploadCount-1]==256);
    gfx_psp_submit_publish_vertices();assert(writebacks==1); // Nothing new to publish.
    assert(gfx_psp_submit_alloc_vertices(0)==NULL);
    assert(gfx_psp_submit_alloc_vertices(GFX_PSP_VERTEX_ARENA_BYTES+1)==NULL);
    // Exhaustion cannot recycle an in-flight upload. The backend fences first.
    assert(gfx_psp_submit_alloc_vertices(GFX_PSP_VERTEX_ARENA_BYTES-256)!=NULL);
    assert(gfx_psp_submit_alloc_vertices(1)==NULL);
    unsigned previousSyncs=syncs;
    void* next=gfx_scegu_upload_vertices(source,sizeof(source));
    assert(syncs==previousSyncs+1 && next==base && boundDrawBuffer==sDrawBuffer);
    // Command-list rollover also fences the arena and restores the active target.
    gu_list->current=list+sizeof(list)/sizeof(list[0])-16;
    previousSyncs=syncs;sDrawBuffer=(void*)0x40088000;
    next=gfx_scegu_upload_vertices(source,64);
    assert(syncs==previousSyncs+1 && next==base && boundDrawBuffer==sDrawBuffer);
    gfx_scegu_sync_texture_cache();assert(boundDrawBuffer==sDrawBuffer);
    // A synthetic 120-draw, one-triangle workload: 240 old allocation/draw
    // updates become 120 writebacks + 10 draw publications (+ frame finish).
    reset();for (int i=0;i<120;i++) draw(3);
    assert(updates==10);sceGuFinish();assert(updates==11);
    sceGuSync(0,0);
    // With an upload per draw, writebacks follow publications, not draws:
    // 120 kernel writebacks become 10 (plus nothing left for the finish).
    reset();writebacks=0;
    for (int i=0;i<120;i++) {
        void* v=gfx_scegu_upload_vertices(source,108);
        gfx_psp_submit_draw_array(GU_TRIANGLES,0x123,3,NULL,v);
        if (uploadCount==32) sceGuSync(0,0); // Keep the stub's record bounded.
    }
    assert(updates==10 && writebacks==10);
    void* tail=gfx_scegu_upload_vertices(source,108);
    gfx_psp_submit_draw_array(GU_TRIANGLES,0x123,3,NULL,tail);
    assert(writebacks==10);sceGuFinish();assert(writebacks==11 && updates==11);
    sceGuSync(0,0);
    // In-place batches: reserve, write, commit, draw.
    reset();writebacks=0;
    unsigned char* before=gfx_psp_submit_alloc_vertices(100); // Unrelated earlier upload.
    unsigned char* batch=gfx_psp_submit_reserve_vertices(4096);
    assert(batch==before+128 && sReserveOpen && sVertexArenaUsed==128+4096);
    memset(batch,0x11,96);
    // Publishing while the batch is open writes back what precedes it, never
    // the batch itself, and does not mark the batch published.
    gfx_psp_submit_publish_vertices();
    assert(writebacks==1 && uploads[uploadCount-1]==before && uploadSizes[uploadCount-1]==128);
    assert(sVertexArenaPublished==128);
    memset(batch+96,0x22,96); // Still writing after that publication.
    gfx_psp_submit_commit_vertices(192);
    assert(!sReserveOpen && sVertexArenaUsed==128+192); // Tail returned to the arena.
    draw(3);for (int i=0;i<11;i++) draw(3); // Threshold publication after commit.
    assert(writebacks==2 && uploads[uploadCount-1]==batch && uploadSizes[uploadCount-1]==192);
    assert(batch[0]==0x11 && batch[191]==0x22);
    sceGuFinish();sceGuSync(0,0);
    // An allocation made while a batch is open lands after its maximum
    // extent; commit then keeps the tail rather than freeing live memory.
    reset();writebacks=0;
    batch=gfx_psp_submit_reserve_vertices(1024);
    unsigned char* during=gfx_psp_submit_alloc_vertices(64);
    assert(during==batch+1024);
    gfx_psp_submit_publish_vertices(); // Allocation after the batch is written back...
    assert(writebacks==1 && uploads[uploadCount-1]==during && sVertexArenaPublished==0);
    gfx_psp_submit_commit_vertices(64);
    assert(sVertexArenaUsed==1024+64); // ...and nothing is trimmed from under it.
    gfx_psp_submit_publish_vertices();
    assert(writebacks==2 && uploads[uploadCount-1]==batch && uploadSizes[uploadCount-1]==1024+64);
    sceGuFinish();sceGuSync(0,0);
    // A command-list rollover with a batch open keeps the batch's storage.
    reset();
    gfx_psp_submit_alloc_vertices(256);
    batch=gfx_psp_submit_reserve_vertices(512);
    assert(batch==sVertexArena+256);
    gu_list->current=list+sizeof(list)/sizeof(list[0])-16;
    gfx_scegu_reserve_list_memory(0); // Finish, sync, restart, reset.
    assert(sReserveOpen && sVertexArenaUsed==256+512 && sVertexArenaPublished==256);
    unsigned char* after=gfx_psp_submit_alloc_vertices(64);
    assert(after==batch+512); // Cannot overlap the open batch.
    gfx_psp_submit_commit_vertices(128);
    assert(sVertexArenaUsed==256+512+64);
    // A second reservation releases an abandoned one first.
    reset();
    batch=gfx_psp_submit_reserve_vertices(512);
    unsigned char* again=gfx_psp_submit_reserve_vertices(512);
    assert(again==batch && sReserveOpen && sVertexArenaUsed==512);
    gfx_psp_submit_commit_vertices(0);assert(sVertexArenaUsed==0);
    assert(gfx_psp_submit_reserve_vertices(GFX_PSP_VERTEX_ARENA_BYTES+1)==NULL && !sReserveOpen);
    sceGuFinish();sceGuSync(0,0);
    // A pending ME texture job: the batch threshold publishes only up to the
    // job's transfer, keeps retrying on later draws, and catches up once the
    // job is done. The finish drains the queue before the stall reaches it.
    reset();
    for (int i=0;i<5;i++) draw(3);
    texGate=gu_list->current;unsigned gateWords=(unsigned*)texGate-list;
    for (int i=0;i<7;i++) draw(3);
    assert(updates==1 && publishedWords==gateWords && sPendingDraws==12);
    draw(3);assert(updates==1); // Still held: no redundant stall update.
    texGate=NULL;draw(3);
    assert(updates==2 && published==gu_list->current && sPendingDraws==0);
    texGate=gu_list->current;draw(3);
    unsigned drains=texDrains;sceGuFinish();
    assert(texDrains==drains+1 && !texGate && published==gu_list->current);
    sceGuSync(0,0);
    unsigned resets=texResets;reset();assert(texResets==resets+1);
    // Two passes share the input rectangle. The published sprites must each
    // get the LCD origin once and retain their own texture coordinates.
    reset();onMe=1;
    VertexColor corners[2]={{0,0,0xffffffff,0,8,0},{32,32,0xffffffff,362,264,0}};
    for (unsigned pass=0;pass<2;pass++) {
        corners[0].a=pass*8;
        gfx_scegu_draw_triangles_2d((float*)corners,0,1);
        assert(corners[0].x==0 && corners[1].x==362);
        assert(uploadCount==pass+1 && published==gu_list->current);
        VertexColor out[2];
        memcpy(out,uploads[pass],sizeof(out));
        assert(out[0].x==59 && out[1].x==421 && out[0].y==8 && out[1].y==264);
        assert(out[0].a==pass*8 && out[1].b==32 && out[1].color==0xffffffff);
        assert(gu_list->current[-2]==(0x01000000U|((uintptr_t)uploads[pass]&0xffffffU)));
    }
    onMe=0;reset();
    // GE copies into texture storage: 16-bit rows of up to 1024 bytes, then a
    // texture sync and flush, for every storage size the texture manager uses.
    static unsigned char from[262144],to[262144+64];
    for (size_t size=16;size<=sizeof(from);size*=2) {
        for (size_t i=0;i<size;i++) from[i]=(unsigned char)(i*7+size);
        memset(to,0,size+16);copyBytes=0;texSyncs=texFlushes=0;
        gfx_psp_submit_emit_copy(from,to,size);
        assert(copyBytes==size && memcmp(from,to,size)==0 && to[size]==0 && texSyncs==2 && texFlushes==1);
    }
    copyBytes=copyRows=0;gfx_psp_submit_emit_copy(from,to,16*3);
    assert(copyBytes==16*3 && copyRows==3); // not a power of two: 8-pixel rows
    printf("GE submit: GE texture copies, ME texture gating, command parity, 12 draws/220 triangles, batched writeback, in-place batches, arena lifetime, multipass uploads and rollover passed\n");
}
'''
with tempfile.TemporaryDirectory(prefix='oot-ge-submit-') as directory:
    path=Path(directory)
    (path/'pspgu.h').write_text('''#pragma once
int sceGuFinish(void);
#define GU_DIRECT 0
#define GU_CALL 1
#define GU_POINTS 0
#define GU_TRIANGLES 3
#define GU_TRIANGLE_STRIP 4
#define GU_TRIANGLE_FAN 5
#define GU_SPRITES 6
#define GU_SYNC_FINISH 0
#define GU_SYNC_WHAT_DONE 0
#define GU_PSM_4444 2
void sceGuDrawArray(int,int,int,const void*,const void*);
void sceGuTexSync(void);
void sceGuTexFlush(void);
void sceGuCopyImage(int,int,int,int,int,int,void*,int,int,int,void*);
void* sceGuGetMemory(int);
''')
    (path/'pspge.h').write_text('int sceGeListUpdateStallAddr(int,void*);\n')
    (path/'pspkernel.h').write_text('void sceKernelDcacheWritebackRange(const void*,unsigned int);\n')
    (path/'test.c').write_text(stubs+helpers+tests)
    subprocess.run([os.environ.get('CC','cc'),'-std=c11','-O2','-Wall','-Wextra','-Werror',
                    '-I'+str(path),'-I'+str(GFX),'-I'+str(ROOT/'src/port/psp'),str(path/'test.c'),
                    '-o',str(path/'test')],check=True)
    subprocess.run([str(path/'test')],check=True)
