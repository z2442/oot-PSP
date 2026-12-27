/* Native Vita submission. Only the render queue consumer touches GXM. */
#include "gxm.h"
#include <psp2/display.h>
#include <psp2/kernel/sysmem.h>
#include <vitashark.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "game_shaders.h"
#include "overlay_shaders.h"

#define W GXM_WIDTH
#define H GXM_HEIGHT
#define FRAME_BYTES (W * H * 4)
#define STREAM_BYTES (8 * 1024 * 1024)
#define MAX_VERTICES 63999
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static bool check(int result, const char* operation) {
    if (result < 0) fprintf(stderr, "GXM %s failed (%08x)\n", operation, result);
    return result >= 0;
}
#define CHECK(call) do { if (!check((call), #call)) return false; } while (0)

enum Mapping { DATA, VIDEO, VERTEX_CODE, FRAGMENT_CODE };
typedef struct {
    SceUID uid;
    void* base;
    enum Mapping kind;
} Block;
static Block blocks[24];
static unsigned blockCount;

static void* allocate(size_t size, enum Mapping kind, unsigned* offset) {
    unsigned mask = kind == VIDEO ? 0x3ffff : 4095;
    size = (size + mask) & ~mask;
    if (blockCount == COUNT(blocks)) return NULL;
    SceUID uid = sceKernelAllocMemBlock("oot-gxm", kind == VIDEO ? SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW :
                                        SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, size, NULL);
    if (!check(uid, "allocation")) return NULL;
    void* base;
    if (sceKernelGetMemBlockBase(uid, &base) < 0) {
        sceKernelFreeMemBlock(uid);
        return NULL;
    }
    int result = kind == VERTEX_CODE ? sceGxmMapVertexUsseMemory(base, size, offset) :
                 kind == FRAGMENT_CODE ? sceGxmMapFragmentUsseMemory(base, size, offset) :
                 sceGxmMapMemory(base, size, SCE_GXM_MEMORY_ATTRIB_RW);
    if (!check(result, "mapping")) {
        sceKernelFreeMemBlock(uid);
        return NULL;
    }
    blocks[blockCount++] = (Block){uid, base, kind};
    return base;
}

typedef struct {
    SceGxmProgram* code;
    SceGxmShaderPatcherId id;
} Shader;
enum { GAME_VS, GENERAL, MODULATE, UI_VS, UI_FS, SHADER_COUNT };
static Shader shaders[SHADER_COUNT];
static SceGxmVertexProgram* vertex[2];
static SceGxmShaderPatcher* patcher;
static SceGxmContext* ctx;
static void* host;
static SceGxmRenderTarget* target;
static SceGxmDepthStencilSurface depth;
static float* depthPixels;
static SceGxmColorSurface color[3]; /* Persistent game surface and two display buffers. */
static uint32_t* pixels[3];
static SceGxmSyncObject* sync[3];
static int back = 1, scene = -1;
static bool initialized, compiler;
static uint16_t* indices;
static uint8_t *stream, *cache;
static size_t streamUsed, cacheUsed;
static SceGxmTexture textures[GXM_TEXTURE_SLOTS + 1], frame, font, background;
static uint32_t *fontPixels, *bgPixels, *pausePixels;
static bool paused;

static void display(const void* data) {
    SceDisplayFrameBuf fb = { .size = sizeof(fb), .base = *(void* const*)data, .pitch = W,
        .pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8, .width = W, .height = H };
    sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();
}

static void* patchAlloc(void* user, unsigned size) { return malloc(size); }
static void patchFree(void* user, void* ptr) { free(ptr); }

static bool createContext(void) {
    SceGxmInitializeParams init = { .displayQueueMaxPendingCount = 1, .displayQueueCallback = display,
        .displayQueueCallbackDataSize = sizeof(void*), .parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE };
    CHECK(sceGxmInitialize(&init));
    initialized = true;
    SceGxmContextParams c = { .hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE,
        .vdmRingBufferMemSize = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE,
        .vertexRingBufferMemSize = SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE,
        .fragmentRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE,
        .fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE };
    c.hostMem = host = malloc(c.hostMemSize);
    c.vdmRingBufferMem = allocate(c.vdmRingBufferMemSize, DATA, NULL);
    c.vertexRingBufferMem = allocate(c.vertexRingBufferMemSize, DATA, NULL);
    c.fragmentRingBufferMem = allocate(c.fragmentRingBufferMemSize, DATA, NULL);
    c.fragmentUsseRingBufferMem = allocate(c.fragmentUsseRingBufferMemSize, FRAGMENT_CODE,
                                           &c.fragmentUsseRingBufferOffset);
    if (!host || !c.vdmRingBufferMem || !c.vertexRingBufferMem || !c.fragmentRingBufferMem ||
        !c.fragmentUsseRingBufferMem) return false;
    CHECK(sceGxmCreateContext(&c, &ctx));
    SceGxmRenderTargetParams rt = { .width = W, .height = H, .scenesPerFrame = 1, .driverMemBlock = -1 };
    CHECK(sceGxmCreateRenderTarget(&rt, &target));
    for (int i = 0; i < 3; ++i) {
        pixels[i] = allocate(FRAME_BYTES, VIDEO, NULL);
        if (!pixels[i]) return false;
        memset(pixels[i], 0, FRAME_BYTES);
        CHECK(sceGxmColorSurfaceInit(&color[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
            SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, W, H, W, pixels[i]));
        CHECK(sceGxmSyncObjectCreate(&sync[i]));
    }
    depthPixels = allocate(FRAME_BYTES, VIDEO, NULL);
    if (!depthPixels) return false;
    memset(depthPixels, 0, FRAME_BYTES);
    CHECK(sceGxmDepthStencilSurfaceInit(&depth, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32,
                                       SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR, W, depthPixels, NULL));
    sceGxmDepthStencilSurfaceSetForceLoadMode(&depth, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
    sceGxmDepthStencilSurfaceSetForceStoreMode(&depth, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
    return true;
}

/* Reflection happens once. The patcher references the compiled binaries until unregister. */
#define PARAMS(X) X(uThrough) X(uModel) X(uProj) X(uViewport) X(uZ) X(uOffset) X(uTarget) X(uTexTransform) \
    X(uLighting) X(uAmbient) X(uMatEmissive) X(uMatAmbient) X(uMatDiffuse) X(uColorMaterial) X(uLightEnabled) \
    X(uLightDir) X(uLightDiffuse) X(uLightAmbient) X(uTexEnabled) X(uTcc) X(uTfx) X(uEnvColor) X(uAlphaCutoff) \
    X(uScreen) X(uMode) X(uBounds)
#define FIELD(name) const SceGxmProgramParameter* name;
typedef struct { PARAMS(FIELD) } Params;
static Params params[SHADER_COUNT];

static bool compile(int index, const char* source, bool vs) {
    Shader* shader = &shaders[index];
    uint32_t size;
    const SceGxmProgram* code = shark_compile_shader_extended(source, &size,
        vs ? SHARK_VERTEX_SHADER : SHARK_FRAGMENT_SHADER, SHARK_OPT_DEFAULT, 0, 0, 0);
    if (!code) {
        shark_clear_output();
        fprintf(stderr, "GXM shader %d failed to compile\n", index);
        return false;
    }
    shader->code = malloc(size);
    if (shader->code) memcpy(shader->code, code, size);
    shark_clear_output();
    if (!shader->code) return false;
    CHECK(sceGxmProgramCheck(shader->code));
    CHECK(sceGxmShaderPatcherRegisterProgram(patcher, shader->code, &shader->id));
#define LOOKUP(name) params[index].name = sceGxmProgramFindParameterByName(shader->code, #name);
    PARAMS(LOOKUP)
    return true;
}

static bool createVertex(bool ui) {
    Shader* shader = &shaders[ui ? UI_VS : GAME_VS];
    const char* names[] = {"aPos", "aUv", "aColor", "aNormal"};
    SceGxmVertexAttribute attrs[] = {
        {0, ui ? 0 : offsetof(PcGuVertex, x), SCE_GXM_ATTRIBUTE_FORMAT_F32, ui ? 2 : 3},
        {0, ui ? offsetof(OverlayVertex, u) : 0, SCE_GXM_ATTRIBUTE_FORMAT_F32, 2},
        {0, ui ? offsetof(OverlayVertex, color) : offsetof(PcGuVertex, color), SCE_GXM_ATTRIBUTE_FORMAT_U8N, 4},
        {0, offsetof(PcGuVertex, nx), SCE_GXM_ATTRIBUTE_FORMAT_F32, 3}
    };
    int count = ui ? 3 : 4;
    for (int i = 0; i < count; i++) {
        const SceGxmProgramParameter* p = sceGxmProgramFindParameterByName(shader->code, names[i]);
        if (!p) return false;
        attrs[i].regIndex = sceGxmProgramParameterGetResourceIndex(p);
    }
    SceGxmVertexStream layout = {ui ? sizeof(OverlayVertex) : sizeof(PcGuVertex), SCE_GXM_INDEX_SOURCE_INDEX_16BIT};
    CHECK(sceGxmShaderPatcherCreateVertexProgram(patcher, shader->id, attrs, count, &layout, 1, &vertex[ui]));
    return true;
}

static void shaderLog(const char* message, shark_log_level level, int line) {
    if (level == SHARK_LOG_ERROR) fprintf(stderr, "GXM shader line %d: %s\n", line, message);
}

static bool createShaders(void) {
    SceGxmShaderPatcherParams p = { .hostAllocCallback = patchAlloc, .hostFreeCallback = patchFree,
        .bufferMemSize = 512 * 1024, .vertexUsseMemSize = 128 * 1024, .fragmentUsseMemSize = 512 * 1024 };
    p.bufferMem = allocate(p.bufferMemSize, DATA, NULL);
    p.vertexUsseMem = allocate(p.vertexUsseMemSize, VERTEX_CODE, &p.vertexUsseOffset);
    p.fragmentUsseMem = allocate(p.fragmentUsseMemSize, FRAGMENT_CODE, &p.fragmentUsseOffset);
    if (!p.bufferMem || !p.vertexUsseMem || !p.fragmentUsseMem) return false;
    CHECK(sceGxmShaderPatcherCreate(&p, &patcher));
    CHECK(shark_init(NULL));
    compiler = true;
    shark_install_log_cb(shaderLog);
    return compile(GAME_VS, sVertexShader, true) && compile(GENERAL, sFragmentShader, false) &&
           compile(MODULATE, sModulateShader, false) && compile(UI_VS, sOverlayVertexShader, true) &&
           compile(UI_FS, sOverlayFragmentShader, false) && createVertex(false) && createVertex(true);
}

/* GXM bakes blending and channel masks into the fragment program. */
typedef struct {
    int shader;
    SceGxmBlendInfo blend;
    SceGxmFragmentProgram* program;
} Variant;
static Variant variants[128];
static unsigned variantCount;

static SceGxmFragmentProgram* fragment(int shader, SceGxmBlendInfo blend) {
    for (unsigned i = 0; i < variantCount; ++i) {
        Variant* v = &variants[i];
        if (v->shader == shader && !memcmp(&v->blend, &blend, sizeof(blend))) return v->program;
    }
    if (variantCount == COUNT(variants)) return NULL;
    Variant* v = &variants[variantCount];
    v->shader = shader;
    v->blend = blend;
    if (!check(sceGxmShaderPatcherCreateFragmentProgram(patcher, shaders[shader].id,
        SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, SCE_GXM_MULTISAMPLE_NONE, &blend,
        shaders[shader == UI_FS ? UI_VS : GAME_VS].code, &v->program), "fragment patch")) return NULL;
    ++variantCount;
    return v->program;
}

static void endScene(void) {
    if (scene < 0) return;
    check(sceGxmEndScene(ctx, NULL, NULL), "end scene");
    scene = -1;
}

/* CPU reads, arena reuse and render-to-texture transitions require completed writes. */
static void finish(void) {
    endScene();
    sceGxmFinish(ctx);
    streamUsed = 0;
}

static bool begin(int surface, const void* data, size_t bytes) {
    if (scene != surface || streamUsed + bytes > STREAM_BYTES) finish();
    if (scene < 0) {
        CHECK(sceGxmBeginScene(ctx, 0, target, NULL, NULL, sync[surface], &color[surface],
                               surface == 0 ? &depth : NULL));
        scene = surface;
        sceGxmSetViewport(ctx, W/2, W/2, H/2, -H/2, 0.5f, 0.5f);
    }
    void* dst = memcpy(stream + streamUsed, data, bytes);
    streamUsed += (bytes + 15) & ~15U;
    CHECK(sceGxmSetVertexStream(ctx, 0, dst));
    return true;
}

static bool texture(SceGxmTexture* tex, const void* data, int width, int height, bool linear) {
    CHECK(sceGxmTextureInitLinear(tex, data, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8, width, height, 1));
    sceGxmTextureSetUAddrMode(tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetMinFilter(tex, linear ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT);
    sceGxmTextureSetMagFilter(tex, linear ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT);
    return true;
}

static bool resources(void) {
    indices = allocate(MAX_VERTICES * sizeof(*indices), DATA, NULL);
    stream = allocate(STREAM_BYTES, DATA, NULL);
    cache = allocate(GXM_CACHE_BYTES, VIDEO, NULL);
    fontPixels = allocate(160 * 60 * 4, DATA, NULL);
    bgPixels = allocate(FRAME_BYTES / 16, DATA, NULL);
    pausePixels = allocate(FRAME_BYTES, DATA, NULL);
    if (!indices || !stream || !cache || !fontPixels || !bgPixels || !pausePixels) return false;
    for (unsigned i = 0; i < MAX_VERTICES; i++) indices[i] = i;
    memset(fontPixels, 255, 160 * 60 * 4);
    return texture(&font, fontPixels, 160, 60, false) && texture(&background, bgPixels, W/4, H/4, true) &&
           texture(&frame, pixels[0], W, H, false);
}

bool Gxm_Init(void) {
    if (createContext() && createShaders() && resources()) {
        SceGxmBlendInfo opaque = { .colorMask = SCE_GXM_COLOR_MASK_ALL };
        if (fragment(UI_FS, opaque) && fragment(GENERAL, opaque) && fragment(MODULATE, opaque)) return true;
    }
    return false;
}

void Gxm_Shutdown(void) {
    if (ctx) finish();
    if (initialized) sceGxmDisplayQueueFinish();
    while (variantCount) sceGxmShaderPatcherReleaseFragmentProgram(patcher, variants[--variantCount].program);
    for (int i = 0; i < 2; i++) {
        if (vertex[i]) sceGxmShaderPatcherReleaseVertexProgram(patcher, vertex[i]);
        vertex[i] = NULL;
    }
    for (int i = 0; i < SHADER_COUNT; i++) {
        if (shaders[i].id) sceGxmShaderPatcherUnregisterProgram(patcher, shaders[i].id);
        free(shaders[i].code);
        shaders[i] = (Shader){0};
    }
    if (compiler) shark_end();
    if (patcher) sceGxmShaderPatcherDestroy(patcher);
    for (int i = 0; i < 3; i++) {
        if (sync[i]) sceGxmSyncObjectDestroy(sync[i]);
        sync[i] = NULL;
    }
    if (target) sceGxmDestroyRenderTarget(target);
    if (ctx) sceGxmDestroyContext(ctx);
    free(host);
    while (blockCount) {
        Block b = blocks[--blockCount];
        if (b.kind == VERTEX_CODE) sceGxmUnmapVertexUsseMemory(b.base);
        else if (b.kind == FRAGMENT_CODE) sceGxmUnmapFragmentUsseMemory(b.base);
        else sceGxmUnmapMemory(b.base);
        sceKernelFreeMemBlock(b.uid);
    }
    if (initialized) sceGxmTerminate();
    initialized = compiler = paused = false;
    target = NULL;
    ctx = NULL;
    patcher = NULL;
    host = NULL;
    cacheUsed = 0;
    back = 1;
    memset(textures, 0, sizeof(textures));
}

void Gxm_ResetTextures(void* unused) {
    if (cacheUsed) finish();
    cacheUsed = 0;
    memset(textures, 0, sizeof(textures));
}

void Gxm_Upload(unsigned name, int width, int height, const void* data) {
    if (!name || name > GXM_TEXTURE_SLOTS || width <= 0 || height <= 0 || width > 4096 || height > 4096) return;
    size_t stride = (width + 7) & ~7;
    size_t bytes = stride * height * 4;
    if (cacheUsed + bytes > GXM_CACHE_BYTES) {
        fprintf(stderr, "GXM texture cache exhausted\n");
        return;
    }
    uint32_t* dst = (uint32_t*)(cache + cacheUsed);
    for (int y = 0; y < height; ++y)
        memcpy(dst + y * stride, (const uint32_t*)data + y * width, width * 4);
    if (texture(&textures[name], dst, width, height, false)) cacheUsed += bytes;
}

static SceGxmBlendFactor factor(int f, bool src, unsigned fix) {
    switch (f) {
        case GU_OTHER_COLOR: return src ? SCE_GXM_BLEND_FACTOR_DST_COLOR : SCE_GXM_BLEND_FACTOR_SRC_COLOR;
        case GU_ONE_MINUS_OTHER_COLOR:
            return src ? SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR : SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case GU_SRC_ALPHA: return SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
        case GU_ONE_MINUS_SRC_ALPHA: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case GU_DST_ALPHA: return SCE_GXM_BLEND_FACTOR_DST_ALPHA;
        case GU_ONE_MINUS_DST_ALPHA: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case GU_FIX:
            if (!(fix & 0xffffff)) return SCE_GXM_BLEND_FACTOR_ZERO;
            if ((fix & 0xffffff) != 0xffffff) return SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
            break;
    }
    return SCE_GXM_BLEND_FACTOR_ONE;
}

static SceGxmBlendInfo gameBlend(const PcGuState* s) {
    static const uint8_t channels[] = { SCE_GXM_COLOR_MASK_R, SCE_GXM_COLOR_MASK_G,
                                        SCE_GXM_COLOR_MASK_B, SCE_GXM_COLOR_MASK_A };
    SceGxmBlendInfo b = {0};
    for (int i = 0; i < 4; i++)
        if (((s->pixelMask >> (i * 8)) & 255) != 255) b.colorMask |= channels[i];
    if (s->enabled[GU_BLEND]) {
        static const uint8_t ops[] = { SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FUNC_SUBTRACT,
            SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT, SCE_GXM_BLEND_FUNC_MIN, SCE_GXM_BLEND_FUNC_MAX };
        b.colorFunc = ops[(unsigned)s->blendOp < COUNT(ops) ? s->blendOp : 0];
        b.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
        b.colorSrc = factor(s->blendSrc, true, s->blendSrcFix);
        b.colorDst = factor(s->blendDst, false, s->blendDstFix);
        b.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
    }
    return b;
}

static void unpack(void* buffer, const SceGxmProgramParameter* param, unsigned color) {
    float rgba[4];
    for (int i = 0; i < 4; i++) rgba[i] = ((color >> (i * 8)) & 255) / 255.0f;
    sceGxmSetUniformDataF(buffer, param, 0, 4, rgba);
}

#define SET(buf, param, ...) do { \
    const float values[] = {__VA_ARGS__}; \
    sceGxmSetUniformDataF(buf, param, 0, COUNT(values), values); \
} while (0)

static void lights(void* buffer, const Params* p, const PcGuState* s) {
    unpack(buffer, p->uAmbient, s->ambient);
    unpack(buffer, p->uMatAmbient, s->materialAmbient);
    unpack(buffer, p->uMatDiffuse, s->materialDiffuse);
    unpack(buffer, p->uMatEmissive, s->materialEmissive);
    SET(buffer, p->uColorMaterial, s->colorMaterial);
    float enabled[4], dirs[12], diffuse[16] = {0}, ambient[16] = {0};
    for (int i = 0; i < 4; ++i) {
        const PcGuLight* l = &s->lights[i];
        enabled[i] = s->enabled[GU_LIGHT0 + i];
        memcpy(dirs + 3*i, l->position, sizeof(l->position));
        if (l->components & GU_DIFFUSE) memcpy(diffuse + 4*i, l->diffuse, sizeof(l->diffuse));
        if (l->components & GU_AMBIENT) memcpy(ambient + 4*i, l->ambient, sizeof(l->ambient));
    }
    sceGxmSetUniformDataF(buffer, p->uLightEnabled, 0, 4, enabled);
    sceGxmSetUniformDataF(buffer, p->uLightDir, 0, 12, dirs);
    sceGxmSetUniformDataF(buffer, p->uLightDiffuse, 0, 16, diffuse);
    sceGxmSetUniformDataF(buffer, p->uLightAmbient, 0, 16, ambient);
}

static bool bindPrograms(int shader, SceGxmBlendInfo blend, void** vs, void** fs) {
    SceGxmFragmentProgram* fp = fragment(shader, blend);
    if (!fp) return false;
    sceGxmSetVertexProgram(ctx, vertex[shader == UI_FS]);
    sceGxmSetFragmentProgram(ctx, fp);
    CHECK(sceGxmReserveVertexDefaultUniformBuffer(ctx, vs));
    CHECK(sceGxmReserveFragmentDefaultUniformBuffer(ctx, fs));
    return true;
}

static void triangles(size_t count) {
    check(sceGxmDraw(ctx, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, indices, count), "draw");
}

void Gxm_Draw(const PcGuState* s, const PcGuVertex* vertices, size_t count, bool through) {
    static const SceGxmDepthFunc compare[] = {
        SCE_GXM_DEPTH_FUNC_NEVER, SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_FUNC_EQUAL,
        SCE_GXM_DEPTH_FUNC_NOT_EQUAL, SCE_GXM_DEPTH_FUNC_LESS, SCE_GXM_DEPTH_FUNC_LESS_EQUAL,
        SCE_GXM_DEPTH_FUNC_GREATER, SCE_GXM_DEPTH_FUNC_GREATER_EQUAL
    };
    static const int full[] = {0, 0, W, H};
    const int* bounds = s->enabled[GU_SCISSOR_TEST] ? s->scissor : full;
    if (bounds[0] >= bounds[2] || bounds[1] >= bounds[3]) return;
    while (count > MAX_VERTICES) {
        Gxm_Draw(s, vertices, MAX_VERTICES, through);
        vertices += MAX_VERTICES;
        count -= MAX_VERTICES;
    }
    if (!count || !begin(0, vertices, count * sizeof(*vertices))) return;
    bool depthTest = s->enabled[GU_DEPTH_TEST];
    sceGxmSetFrontDepthFunc(ctx, depthTest ? compare[s->depthFunc & 7] : SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(ctx, depthTest && !s->depthWriteMasked ?
                                   SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetCullMode(ctx, through || !s->enabled[GU_CULL_FACE] ? SCE_GXM_CULL_NONE :
                      s->frontFace == GU_CCW ? SCE_GXM_CULL_CCW : SCE_GXM_CULL_CW);

    bool textured = s->enabled[GU_TEXTURE_2D] && s->texture && s->texture <= GXM_TEXTURE_SLOTS &&
                    sceGxmTextureGetData(&textures[s->texture]);
    SceGxmTexture tex = textured ? textures[s->texture] : font;
    if (textured) {
        sceGxmTextureSetMinFilter(&tex, s->texMin & 1 ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetMagFilter(&tex, s->texMag & 1 ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT);
        sceGxmTextureSetUAddrMode(&tex, s->texWrapU == GU_REPEAT ? SCE_GXM_TEXTURE_ADDR_REPEAT : SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&tex, s->texWrapV == GU_REPEAT ? SCE_GXM_TEXTURE_ADDR_REPEAT : SCE_GXM_TEXTURE_ADDR_CLAMP);
    }
    sceGxmSetFragmentTexture(ctx, 0, &tex);
    bool simple = !s->enabled[GU_ALPHA_TEST] && (!textured || s->texFunc == GU_TFX_MODULATE) &&
                  !memcmp(bounds, full, sizeof(full));
    int shader = simple ? MODULATE : GENERAL;
    void *vs, *fs;
    if (!bindPrograms(shader, gameBlend(s), &vs, &fs)) return;
    const Params *v = &params[GAME_VS], *f = &params[shader];
    SET(vs, v->uThrough, through);
    SET(vs, v->uTarget, W, H);
    if (!through) {
        sceGxmSetUniformDataF(vs, v->uModel, 0, 16, s->model);
        sceGxmSetUniformDataF(vs, v->uProj, 0, 16, s->projection);
        SET(vs, v->uViewport, s->viewportScale[0], s->viewportScale[1], s->viewportCenter[0], s->viewportCenter[1]);
        SET(vs, v->uZ, s->zScale / 65535.0f, s->zCenter / 65535.0f);
        SET(vs, v->uOffset, s->offset[0], s->offset[1]);
        SET(vs, v->uTexTransform, s->texScale[0], s->texScale[1], s->texOffset[0], s->texOffset[1]);
        SET(vs, v->uLighting, s->enabled[GU_LIGHTING]);
        if (s->enabled[GU_LIGHTING]) lights(vs, v, s);
    }
    SET(fs, f->uTexEnabled, textured);
    SET(fs, f->uTcc, s->texComponents);
    if (!simple) {
        SET(fs, f->uBounds, bounds[0], bounds[1], bounds[2], bounds[3]);
        SET(fs, f->uAlphaCutoff, s->enabled[GU_ALPHA_TEST] ? (s->alphaRef + 0.5f) / 255.0f : -1.0f);
        SET(fs, f->uTfx, s->texFunc);
        unpack(fs, f->uEnvColor, s->texEnvColor);
    }
    triangles(count);
}

/* Clear with through vertices so color and depth can be cleared independently. */
void Gxm_Clear(const PcGuState* state, int flags) {
    if (!(flags & (GU_DEPTH_BUFFER_BIT | GU_COLOR_BUFFER_BIT))) return;
    PcGuState s = { .depthFunc = GU_ALWAYS, .pixelMask = flags & GU_COLOR_BUFFER_BIT ? 0 : ~0U };
    s.enabled[GU_DEPTH_TEST] = (flags & GU_DEPTH_BUFFER_BIT) != 0;
    const int* r = state->enabled[GU_SCISSOR_TEST] ? state->scissor : (const int[]){0, 0, W, H};
    PcGuVertex quad[6] = {0};
    for (int i = 0; i < 6; ++i) {
        quad[i].x = r[i == 1 || i == 3 || i == 4 ? 2 : 0];
        quad[i].y = r[i == 2 || i == 4 || i == 5 ? 3 : 1];
        quad[i].z = state->clearDepth;
        memcpy(quad[i].color, &state->clearColor, 4);
    }
    Gxm_Draw(&s, quad, 6, true);
}

static void overlay(const OverlayVertex* vertices, size_t count, int mode, const SceGxmTexture* tex, bool blend) {
    if (!count || count > MAX_VERTICES || !begin(back, vertices, count * sizeof(*vertices))) return;
    sceGxmSetCullMode(ctx, SCE_GXM_CULL_NONE);
    sceGxmSetFrontDepthFunc(ctx, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(ctx, SCE_GXM_DEPTH_WRITE_DISABLED);
    SceGxmBlendInfo b = { .colorMask = SCE_GXM_COLOR_MASK_ALL };
    if (blend) {
        b.colorFunc = b.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
        b.colorSrc = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
        b.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
        b.alphaDst = b.colorDst = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    }
    void *vs, *fs;
    if (!bindPrograms(UI_FS, b, &vs, &fs)) return;
    SET(vs, params[UI_VS].uScreen, W, H);
    SET(fs, params[UI_FS].uMode, mode);
    sceGxmSetFragmentTexture(ctx, 0, tex);
    triangles(count);
}

static void fullscreen(bool game) {
    uint32_t tint = game ? 0xffffffff : 0xff000000;
    OverlayVertex quad[] = {
        {0,0,0,0,tint}, {W,0,1,0,tint}, {0,H,0,1,tint},
        {W,0,1,0,tint}, {W,H,1,1,tint}, {0,H,0,1,tint}
    };
    overlay(quad, 6, game ? 2 : 0, game ? &frame : &font, false);
}

void PcGu_PresentToWindow(int width, int height, bool linear) { fullscreen(true); }
void Gxm_BeginOverlay(void) { fullscreen(false); }

void Gxm_Overlay(const OverlayVertex* vertices, size_t count, int mode) {
    overlay(vertices, count, mode, mode == 2 ? &background : &font, true);
}

void Gxm_Present(void) {
    endScene();
    check(sceGxmPadHeartbeat(&color[back], sync[back]), "heartbeat");
    check(sceGxmDisplayQueueAddEntry(sync[3 - back], sync[back], &pixels[back]), "display queue");
    back = 3 - back;
}

unsigned Gxm_Font(const void* data) {
    memcpy(fontPixels, data, 160 * 60 * 4);
    return 1;
}

static void readSurface(int index, uint32_t* dst, int stride) {
    finish();
    for (int y = 0; y < H; ++y) memcpy(dst + y * stride, pixels[index] + y * W, W * 4);
}

void Gxm_ReadDisplay(uint32_t* dst, int stride) { readSurface(back, dst, stride); }
void PcGu_ReadColor(uint32_t* dst, int stride) { readSurface(0, dst, stride); }

void PcGu_WriteColor(const uint32_t* src, int stride) {
    finish();
    for (int y = 0; y < H; ++y) memcpy(pixels[0] + y * W, src + y * stride, W * 4);
}

bool PcGu_ReadDepth(int x, int y, uint16_t* value) {
    if ((unsigned)x >= W || (unsigned)y >= H) return false;
    finish();
    float z = depthPixels[y * W + x];
    *value = z >= 1 ? 65535 : z > 0 ? (uint16_t)(z * 65535.0f + 0.5f) : 0;
    return true;
}

bool PcGu_CopyPauseBackground(bool capture) {
    if (capture) {
        PcGu_ReadColor(pausePixels, W);
        paused = true;
    } else if (paused) {
        PcGu_WriteColor(pausePixels, W);
    }
    return paused;
}

bool Gxm_Background(void) {
    finish();
    /* Average each 4x4 block, equivalent to two bilinear half-size copies. */
    for (int y = 0; y < H; y += 4) {
        for (int x = 0; x < W; x += 4) {
            uint32_t rb = 0, ga = 0;
            for (int i = 0; i < 16; i++) {
                uint32_t c = pixels[0][(y + i/4) * W + x + i%4];
                rb += c & 0xff00ff;
                ga += (c >> 8) & 0xff00ff;
            }
            bgPixels[(y/4) * (W/4) + x/4] = ((rb >> 4) & 0xff00ff) | (((ga >> 4) & 0xff00ff) << 8);
        }
    }
    return true;
}
