/*
 * PC rendering backend for the shared Fast3D interpreter (gfx_fast3d.c).
 *
 * This mirrors gfx_scegu.c, the PSP backend: the interpreter emits the same
 * GE draws and state on both platforms, and gfx_pc_gu.c reproduces the GE
 * with OpenGL. PSP-only concerns (VRAM layout, display modes, the video
 * thread, Media Engine hand-offs) are absent; framebuffer CPU access goes
 * through explicit read/write calls instead of uncached VRAM pointers.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL2/SDL.h>

#include "ultra64.h"
#include "gfx_pc_gu.h"
#ifdef TARGET_VITA
#include "port/vita/render_queue.h"
#endif
#include "gfx_pc_gl_loader.h"
#include "gfx_cc.h"
#include "gfx_fast3d.h"
#include "gfx_psp_lighting.h"
#include "gfx_rendering_api.h"
#include "gfx_window_manager_api.h"
#include "oot_psp_shadow.h"
#include "oot_pc_platform.h"
#include "oot_pc_renderer.h"

#define UNUSED_PARAM(x) (void)(x)

float identity_matrix[4][4] __attribute__((aligned(16))) = {
    { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 }
};

static int sScreenWidth = 960;
static int sScreenHeight = 720;
#define SCR_WIDTH (sScreenWidth)
#define SCR_HEIGHT (sScreenHeight)

/* ------------------------------------------------------------------------ */
/* Texture manager (PC equivalent of psp_texture_manager.c) */

#define TEXMAN_MAX_TEXTURES 513
/* Matches the PSP's slot limit; storage is GPU memory, so the byte budget is
 * far larger than EDRAM and cache flushes are correspondingly rarer. */
#ifdef TARGET_VITA
#define TEXMAN_PC_BUDGET_BYTES (12U * 1024U * 1024U)
#else
#define TEXMAN_PC_BUDGET_BYTES (256U * 1024U * 1024U)
#endif

typedef struct PcTexture {
    GLuint name;
    int width;
    int height;
    unsigned int bytes;
} PcTexture;

static PcTexture sTextures[TEXMAN_MAX_TEXTURES];
static unsigned int sTextureCount;
static unsigned int sTextureBound;
static size_t sTextureBytesUsed;
static uint32_t* sTextureConvert;
static size_t sTextureConvertCapacity;

static unsigned int texman_size_bytes(int width, int height, unsigned int type) {
#ifdef TARGET_VITA
    /* Indexed and reversed packed formats expand to RGBA on this backend. */
    return (unsigned int)(width * height * 4);
#else
    switch (type) {
        case GU_PSM_T8:
            return (unsigned int)(width * height);
        case GU_PSM_5551:
        case GU_PSM_4444:
        case GU_PSM_5650:
            return (unsigned int)(width * height * 2);
        default:
            return (unsigned int)(width * height * 4);
    }
#endif
}

void texman_clear(void) {
    sTextureCount = 0;
    sTextureBound = 0;
    sTextureBytesUsed = 0;
}

int gfx_vram_space_available(void) {
    return sTextureBytesUsed + 32 * 1024 < TEXMAN_PC_BUDGET_BYTES;
}

int texman_vram_space_available(unsigned int size) {
    return size != 0 && sTextureBytesUsed + size <= TEXMAN_PC_BUDGET_BYTES;
}

int texman_texture_slot_available(void) {
    return sTextureCount < (TEXMAN_MAX_TEXTURES - 1);
}

#ifdef TARGET_VITA
/* Amortize the round trip to the GL thread during scene loads. */
static void PcGl_CreateTextures(void* data) {
    unsigned int first = *(unsigned int*)data;
    GLuint names[16];
    unsigned int count = TEXMAN_MAX_TEXTURES - first;

    if (count > 16) {
        count = 16;
    }
    glGenTextures(count, names);
    for (unsigned int i = 0; i < count; i++) {
        sTextures[first + i].name = names[i];
    }
}

typedef struct {
    GLuint name;
    int width, height;
    const void* pixels;
} PcGlUpload;

static void PcGl_Upload(void* data) {
    const PcGlUpload* upload = data;
    glBindTexture(GL_TEXTURE_2D, upload->name);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, upload->width, upload->height, 0, GL_RGBA, GL_UNSIGNED_BYTE, upload->pixels);
    PcGu_InvalidateTextureBinding();
}
#endif

unsigned int texman_create(void) {
    if (!texman_texture_slot_available()) {
        sTextureBound = 0;
        return 0;
    }
    sTextureCount++;
    if (sTextures[sTextureCount].name == 0) {
#ifdef TARGET_VITA
        OotVitaRender_Call(PcGl_CreateTextures, &sTextureCount);
#else
        glGenTextures(1, &sTextures[sTextureCount].name);
#endif
    }
    sTextures[sTextureCount].width = 0;
    sTextures[sTextureCount].height = 0;
    sTextures[sTextureCount].bytes = 0;
    sTextureBound = sTextureCount;
    return sTextureCount;
}

void texman_bind_tex(unsigned int num) {
    if (num == 0 || num > sTextureCount) {
        return;
    }
    PcGu_BindTexture(sTextures[num].name, sTextures[num].width, sTextures[num].height);
    sTextureBound = num;
}

void texman_invalidate_binding(void) {
    PcGu_InvalidateTextureBinding();
}

static void texman_upload_pc(int width, int height, unsigned int type, const void* buffer) {
    PcTexture* texture;
    GLenum format = GL_RGBA;
    GLenum dataType = GL_UNSIGNED_BYTE;
    const void* pixels = buffer;

    if (sTextureBound == 0 || width <= 0 || height <= 0 || buffer == NULL) {
        return;
    }
    texture = &sTextures[sTextureBound];

    switch (type) {
#ifndef TARGET_VITA
        case GU_PSM_5551:
            dataType = GL_UNSIGNED_SHORT_1_5_5_5_REV;
            break;
        case GU_PSM_4444:
            dataType = GL_UNSIGNED_SHORT_4_4_4_4_REV;
            break;
        case GU_PSM_5650:
            format = GL_RGB;
            dataType = GL_UNSIGNED_SHORT_5_6_5_REV;
            break;
#else
        case GU_PSM_5551:
        case GU_PSM_4444:
        case GU_PSM_5650:
#endif
        case GU_PSM_T8: {
            /* The PSP binds T8 textures with an intensity CLUT (I -> IIII). */
            const size_t count = (size_t)width * height;
            const uint8_t* src = buffer;

            if (sTextureConvertCapacity < count) {
                free(sTextureConvert);
                sTextureConvert = malloc(count * sizeof(uint32_t));
                sTextureConvertCapacity = sTextureConvert != NULL ? count : 0;
                if (sTextureConvert == NULL) {
                    return;
                }
            }
            for (size_t i = 0; i < count; i++) {
#ifdef TARGET_VITA
                if (type != GU_PSM_T8) {
                    uint16_t p;
                    memcpy(&p, src + 2 * i, sizeof(p));
                    if (type == GU_PSM_5551) {
                        /* Fast3D already moved the one-bit alpha to bit 15.
                         * Expand it separately from the five-bit color channels. */
                        uint32_t rgb = (p & 31U) | ((p & 0x3E0U) << 3) | ((p & 0x7C00U) << 6);
                        sTextureConvert[i] = (rgb << 3) | ((rgb >> 2) & 0x070707U) |
                                             ((p & 0x8000U) ? 0xFF000000U : 0);
                    } else if (type == GU_PSM_4444) {
                        sTextureConvert[i] = ((p & 15) | ((p & 240) << 4) | ((p & 3840) << 8) |
                                              ((uint32_t)(p & 61440) << 12)) * 17U;
                    } else {
                        sTextureConvert[i] = 0xff000000U | (p & 31) * 255 / 31 |
                            (((p >> 5) & 63) * 255 / 63 << 8) | ((p >> 11) * 255 / 31 << 16);
                    }
                    continue;
                }
#endif
                sTextureConvert[i] = src[i] * 0x01010101U;
            }
            pixels = sTextureConvert;
            break;
        }
        default:
            break;
    }

#ifdef TARGET_VITA
    /* Vita converts every input to tightly packed RGBA before upload. */
    size_t bytes = (size_t)width * height * 4;
    PcGlUpload* upload = OotVitaRender_Reserve(PcGl_Upload, sizeof(*upload) + bytes);
    if (upload) {
        *upload = (PcGlUpload){ texture->name, width, height, memcpy(upload + 1, pixels, bytes) };
    } else {
        PcGlUpload local = { texture->name, width, height, pixels };
        OotVitaRender_Call(PcGl_Upload, &local);
    }
#else
    glBindTexture(GL_TEXTURE_2D, texture->name);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, format, dataType, pixels);
    /* Uploads bind directly, bypassing the draw cache. The next draw must
     * rebind its own texture and restore its sampling parameters. */
    PcGu_InvalidateTextureBinding();
#endif
    texture->width = width;
    texture->height = height;
    /* Re-uploads (shadow masks, dynamic textures) replace their storage. */
    sTextureBytesUsed -= texture->bytes;
    texture->bytes = texman_size_bytes(width, height, type);
    sTextureBytesUsed += texture->bytes;
    texman_bind_tex(sTextureBound);
}

void texman_upload(int width, int height, unsigned int type, const void* buffer) {
    texman_upload_pc(width, height, type, buffer);
}

void texman_upload_swizzle(int width, int height, unsigned int type, const void* buffer) {
    texman_upload_pc(width, height, type, buffer);
}

/* ------------------------------------------------------------------------ */
/* Shaders: the combiner-to-GE texture function mapping of gfx_scegu.c */

enum MixType {
    SH_MT_NONE,
    SH_MT_TEXTURE,
    SH_MT_COLOR,
    SH_MT_TEXTURE_TEXTURE,
    SH_MT_TEXTURE_COLOR,
    SH_MT_COLOR_COLOR,
};

struct ShaderProgram {
    bool enabled;
    bool cache_valid;
    uint32_t shader_id;
    struct CCFeatures cc;
    enum MixType mix;
    bool texture_used[2];
    int num_inputs;
};

struct SamplerState {
    int min_filter;
    int mag_filter;
    int wrap_s;
    int wrap_t;
    uint32_t tex;
};

typedef struct Vertex {
    float u, v;
    unsigned int color;
    float normal[3];
    float x, y, z;
} Vertex;
typedef char Vertex_size_check[(sizeof(Vertex) == 36) ? 1 : -1];

typedef struct FogVertex {
    float u, v;
    unsigned int color;
    float x, y, z;
} FogVertex;

typedef struct VertexColor {
    unsigned short a, b;
    uint32_t color;
    unsigned short x, y, z;
} VertexColor;
typedef char VertexColor_size_check[(sizeof(VertexColor) == 16) ? 1 : -1];

#define SHADER_PROGRAM_CACHE_CAPACITY 256
#define SHADER_PROGRAM_CACHE_MASK (SHADER_PROGRAM_CACHE_CAPACITY - 1)

static struct ShaderProgram shader_program_cache[SHADER_PROGRAM_CACHE_CAPACITY];
static uint16_t shader_program_cache_count;
static struct ShaderProgram* cur_shader;
static struct ShaderProgram* sAppliedShader;
static struct SamplerState tmu_state[2];
static int active_texture_tile = -1;
static bool gl_blend;
static bool sDepthTestEnabled = true;
static bool sDepthWriteEnabled = true;
static unsigned int sAppliedDepthBias = ~0U;
static unsigned int sTextureEnvColor = 0xffffffff;
static int sScissorBounds[4];

static struct ShaderProgram* gfx_pc_probe_shader_cache(uint32_t shader_id, bool* found) {
    size_t cacheIndex = (shader_id * 0x9E3779B1U) >> 24;

    for (size_t probe = 0; probe < SHADER_PROGRAM_CACHE_CAPACITY; probe++) {
        struct ShaderProgram* prg = &shader_program_cache[cacheIndex];

        if (!prg->cache_valid) {
            *found = false;
            return prg;
        }
        if (prg->shader_id == shader_id) {
            *found = true;
            return prg;
        }
        cacheIndex = (cacheIndex + 1) & SHADER_PROGRAM_CACHE_MASK;
    }
    *found = false;
    return NULL;
}

static struct ShaderProgram* gfx_pc_lookup_shader(uint32_t shader_id) {
    bool found;
    struct ShaderProgram* prg = gfx_pc_probe_shader_cache(shader_id, &found);

    return found ? prg : NULL;
}

static inline uint32_t get_shader_remap(uint32_t id) {
    switch (id) {
        case 153092165:
        case 153092608:
        case 153093005:
        case 153094656:
            return 69;
        default:
            return id;
    }
}

static inline bool is_shader_enabled(uint32_t id) {
    switch (id) {
        case 153092165:
        case 153092608:
        case 153093005:
        case 153094656:
            return false;
        default:
            return true;
    }
}

static bool gfx_pc_z_is_from_0_to_1(void) {
    return true;
}

static int texenv_set_texture_color(struct ShaderProgram* prg) {
    if (prg->cc.opt_texture_add) {
        return GU_TFX_ADD;
    }
    if (prg->cc.opt_texture_blend) {
        return GU_TFX_BLEND;
    }
    switch (prg->shader_id) {
        case 0x0000038D:
        case 0x01045A00:
        case 0x01200A00:
            return GU_TFX_DECAL;
        case 0x00000551:
            return GU_TFX_BLEND;
        default:
            return GU_TFX_MODULATE;
    }
}

static bool gfx_pc_shader_uses_texture_alpha(const struct ShaderProgram* prg) {
    if (!prg->cc.opt_alpha) {
        return false;
    }
    for (int i = 0; i < 4; i++) {
        switch (prg->cc.c[1][i]) {
            case SHADER_TEXEL0:
            case SHADER_TEXEL0A:
            case SHADER_TEXEL1:
                return true;
        }
    }
    return false;
}

static void gfx_pc_apply_shader(struct ShaderProgram* prg) {
    int mode;
    bool use_texture;

    if (prg == NULL) {
        return;
    }
    if (sAppliedShader == prg) {
        prg->enabled = true;
        return;
    }
    use_texture = prg->texture_used[0] || prg->texture_used[1];

    /* Depth-only RDP passes (the Lens of Truth mask) preserve color. */
    sceGuPixelMask((prg->shader_id & SHADER_OPT_DEPTH_ONLY) ? 0xffffffffU : 0);

    if (use_texture) {
        sceGuEnable(GU_TEXTURE_2D);
        sceGuTexOffset(0.0f, 0.0f);
        sceGuTexScale(1.0f, 1.0f);
    } else {
        sceGuDisable(GU_TEXTURE_2D);
    }

    if (prg->shader_id & SHADER_OPT_TEXTURE_EDGE) {
        sceGuEnable(GU_ALPHA_TEST);
        sceGuAlphaFunc(GU_GREATER, 0x55, 0xff);
    } else if (prg->shader_id & SHADER_OPT_ALPHA_THRESHOLD) {
        sceGuEnable(GU_ALPHA_TEST);
        sceGuAlphaFunc(GU_GREATER, 0, 0xff);
    } else {
        sceGuDisable(GU_ALPHA_TEST);
    }

    if (use_texture) {
        switch (prg->mix) {
            case SH_MT_TEXTURE_TEXTURE:
                mode = GU_TFX_DECAL;
                break;
            case SH_MT_TEXTURE_COLOR:
                mode = texenv_set_texture_color(prg);
                break;
            default:
                mode = GU_TFX_MODULATE;
                break;
        }
        if (prg->shader_id == 0x01A00045) {
            mode = GU_TFX_REPLACE;
        }
        sceGuTexFunc(mode, gfx_pc_shader_uses_texture_alpha(prg) ? GU_TCC_RGBA : GU_TCC_RGB);
    }

    prg->enabled = true;
    sAppliedShader = prg;
}

static void gfx_pc_unload_shader(struct ShaderProgram* old_prg) {
    if (cur_shader && (cur_shader == old_prg || !old_prg)) {
        cur_shader->enabled = false;
        cur_shader = NULL;
        sAppliedShader = NULL;
    }
}

static void gfx_pc_load_shader(struct ShaderProgram* new_prg) {
    cur_shader = new_prg;
    gfx_pc_apply_shader(cur_shader);
}

static struct ShaderProgram* gfx_pc_create_and_load_new_shader(uint32_t shader_id) {
    struct CCFeatures ccf;
    bool found;
    struct ShaderProgram* prg = gfx_pc_probe_shader_cache(shader_id, &found);

    if (found) {
        gfx_pc_load_shader(prg);
        return prg;
    }
    if (prg == NULL || shader_program_cache_count >= SHADER_PROGRAM_CACHE_CAPACITY) {
        fprintf(stderr, "oot-pc shader program cache exhausted\n");
        abort();
    }

    gfx_cc_get_features(shader_id, &ccf);
    prg->shader_id = shader_id;
    prg->cc = ccf;
    prg->num_inputs = ccf.num_inputs;
    prg->texture_used[0] = ccf.used_textures[0] || ccf.used_textures[1];
    prg->texture_used[1] = false;
    prg->mix = SH_MT_NONE;
    if (prg->texture_used[0] && ccf.num_inputs) {
        prg->mix = SH_MT_TEXTURE_COLOR;
    } else if (prg->texture_used[0]) {
        prg->mix = SH_MT_TEXTURE;
    } else if (ccf.num_inputs > 1) {
        prg->mix = SH_MT_COLOR_COLOR;
    } else if (ccf.num_inputs) {
        prg->mix = SH_MT_COLOR;
    }
    prg->enabled = false;
    prg->cache_valid = true;
    shader_program_cache_count++;
    gfx_pc_load_shader(prg);
    return prg;
}

static void gfx_pc_shader_get_info(struct ShaderProgram* prg, uint8_t* num_inputs, bool used_textures[2]) {
    *num_inputs = prg->num_inputs;
    used_textures[0] = prg->texture_used[0];
    used_textures[1] = prg->texture_used[1];
}

static void gfx_pc_ensure_shader_enabled(void) {
    if (cur_shader != NULL && !is_shader_enabled(cur_shader->shader_id)) {
        gfx_pc_apply_shader(gfx_pc_lookup_shader(get_shader_remap(cur_shader->shader_id)));
    }
}

/* ------------------------------------------------------------------------ */
/* Textures and samplers */

static uint32_t gfx_pc_new_texture(void) {
    return texman_create();
}

static uint32_t gfx_cm_to_gu(uint32_t val, uint32_t mask) {
    if ((val & G_TX_CLAMP) || mask == G_TX_NOMASK) {
        return GU_CLAMP;
    }
    return GU_REPEAT;
}

static inline int ispow2(uint32_t x) {
    return (x & (x - 1)) == 0;
}

static inline int nextpow2(int v) {
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    v++;
    return v;
}

static void gfx_pc_apply_tmu_state(int tile) {
    const struct SamplerState* desired = &tmu_state[tile];

    sceGuTexFilter(desired->min_filter, desired->mag_filter);
    sceGuTexWrap(desired->wrap_s, desired->wrap_t);
}

static void gfx_pc_set_sampler_parameters(int tile, bool linear_filter, uint32_t cms, uint32_t cmt, uint32_t masks,
                                          uint32_t maskt) {
    const int filter = linear_filter ? GU_LINEAR : GU_NEAREST;

    tmu_state[tile].min_filter = filter;
    tmu_state[tile].mag_filter = filter;
    tmu_state[tile].wrap_s = gfx_cm_to_gu(cms, masks);
    tmu_state[tile].wrap_t = gfx_cm_to_gu(cmt, maskt);
    if (active_texture_tile == tile) {
        gfx_pc_apply_tmu_state(tile);
    }
}

static void gfx_pc_set_texture_env_color(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    uint32_t color = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);

    sTextureEnvColor = color;
    sceGuTexEnvColor(color);
}

static void gfx_pc_select_texture(int tile, uint32_t texture_id) {
    tmu_state[tile].tex = texture_id;
    texman_bind_tex(texture_id);
    active_texture_tile = tile;
    gfx_pc_apply_tmu_state(tile);
}

/* Non-power-of-two textures are resampled exactly as the PSP backend does,
 * so texel-space rectangle coordinates address the same image. */
static unsigned int sScaled[256 * 256];

static void gfx_pc_resample_32bit(const unsigned int* in, int inwidth, int inheight, unsigned int* out, int outwidth,
                                  int outheight) {
    const unsigned int xfrac = (unsigned int)((inwidth << 16) / outwidth);
    const unsigned int yfrac = (unsigned int)((inheight << 16) / outheight);
    unsigned int frac = yfrac >> 1;

    for (int i = 0; i < outheight; i++, out += outwidth) {
        const unsigned int* inrow = in + inwidth * (frac >> 16);
        unsigned int fracx = xfrac >> 2;

        for (int j = 0; j < outwidth; j++) {
            out[j] = inrow[fracx >> 16];
            fracx += xfrac;
        }
        frac += yfrac;
    }
}

static void gfx_pc_resample_16bit(const unsigned short* in, int inwidth, int inheight, unsigned short* out,
                                  int outwidth, int outheight) {
    const unsigned int xfrac = (unsigned int)((inwidth << 16) / outwidth);
    const unsigned int yfrac = (unsigned int)((inheight << 16) / outheight);
    unsigned int frac = yfrac >> 1;

    for (int i = 0; i < outheight; i++, out += outwidth) {
        const unsigned short* inrow = in + inwidth * (frac >> 16);
        unsigned int fracx = xfrac >> 2;

        for (int j = 0; j < outwidth; j++) {
            out[j] = inrow[fracx >> 16];
            fracx += xfrac;
        }
        frac += yfrac;
    }
}

static void gfx_pc_resample_8bit(const unsigned char* in, int inwidth, int inheight, unsigned char* out,
                                 int outwidth, int outheight) {
    const unsigned int xfrac = (unsigned int)((inwidth << 16) / outwidth);
    const unsigned int yfrac = (unsigned int)((inheight << 16) / outheight);
    unsigned int frac = yfrac >> 1;

    for (int i = 0; i < outheight; i++, out += outwidth) {
        const unsigned char* inrow = in + inwidth * (frac >> 16);
        unsigned int fracx = xfrac >> 2;

        for (int j = 0; j < outwidth; j++) {
            out[j] = inrow[fracx >> 16];
            fracx += xfrac;
        }
        frac += yfrac;
    }
}

static void gfx_pc_upload_texture(const uint8_t* buf, int width, int height, unsigned int type) {
    int scaledWidth;
    int scaledHeight;

    if (ispow2((uint32_t)width) && ispow2((uint32_t)height)) {
        texman_upload_swizzle(width, height, type, buf);
        return;
    }
    scaledWidth = nextpow2(width);
    scaledHeight = nextpow2(height);
    if ((size_t)scaledWidth * scaledHeight > sizeof(sScaled) / sizeof(sScaled[0])) {
        texman_upload(width, height, type, buf);
        return;
    }
    if (type == GU_PSM_8888) {
        gfx_pc_resample_32bit((const unsigned int*)buf, width, height, sScaled, scaledWidth, scaledHeight);
    } else if (type == GU_PSM_5551 || type == GU_PSM_4444) {
        gfx_pc_resample_16bit((const unsigned short*)buf, width, height, (unsigned short*)sScaled, scaledWidth,
                              scaledHeight);
    } else {
        gfx_pc_resample_8bit(buf, width, height, (unsigned char*)sScaled, scaledWidth, scaledHeight);
    }
    texman_upload_swizzle(scaledWidth, scaledHeight, type, sScaled);
}

/* ------------------------------------------------------------------------ */
/* Depth, viewport and blending */

static void gfx_pc_set_depth_test(bool depth_test) {
    sDepthTestEnabled = depth_test;
    sceGuDepthFunc(GU_GEQUAL);
    if (depth_test) {
        sceGuEnable(GU_DEPTH_TEST);
    } else {
        sceGuDisable(GU_DEPTH_TEST);
    }
}

static void gfx_pc_set_depth_mask(bool z_upd) {
    sDepthWriteEnabled = z_upd;
    sceGuDepthMask(z_upd ? GU_FALSE : GU_TRUE);
}

static void gfx_pc_set_depth_bias(unsigned int bias) {
    if (sAppliedDepthBias != bias) {
        sceGuSendCommandf(PC_GU_CMD_VIEWPORT_Z_CENTER, (float)bias);
        sAppliedDepthBias = bias;
    }
}

static void gfx_pc_set_viewport(int x, int y, int width, int height) {
    int originX = (SCR_WIDTH - (int)gfx_current_dimensions.width) / 2;
    int originY = (SCR_HEIGHT - (int)gfx_current_dimensions.height) / 2;

    sceGuViewport(2048 - (SCR_WIDTH / 2) + originX + x + (width / 2),
                  2048 + (SCR_HEIGHT / 2) - originY - y - (height / 2), width, height);
}

static void gfx_pc_set_scissor(int x, int y, int width, int height) {
    int originX = (SCR_WIDTH - (int)gfx_current_dimensions.width) / 2;
    int originY = (SCR_HEIGHT - (int)gfx_current_dimensions.height) / 2;

    sScissorBounds[0] = originX + x;
    sScissorBounds[1] = SCR_HEIGHT - originY - y - height;
    sScissorBounds[2] = originX + x + width;
    sScissorBounds[3] = SCR_HEIGHT - originY - y;
    sceGuScissor(sScissorBounds[0], sScissorBounds[1], sScissorBounds[2], sScissorBounds[3]);
}

static void gfx_pc_set_use_alpha(bool use_alpha) {
    gl_blend = use_alpha;
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    if (use_alpha) {
        sceGuEnable(GU_BLEND);
    } else {
        sceGuDisable(GU_BLEND);
    }
}

/* ------------------------------------------------------------------------ */
/* Lighting */

static struct GfxPspLighting sAppliedLighting;
static bool sAppliedLightingValid;
static int sAppliedLightingEnabled = -1;

static void gfx_pc_invalidate_lighting(void) {
    sAppliedLightingValid = false;
    sAppliedLightingEnabled = -1;
}

void gfx_scegu_set_lighting(const struct GfxPspLighting* lighting) {
    if (lighting == NULL) {
        if (sAppliedLightingEnabled != 0) {
            sceGuDisable(GU_LIGHTING);
            sAppliedLightingEnabled = 0;
        }
        return;
    }
    if (sAppliedLightingEnabled != 1) {
        sceGuEnable(GU_LIGHTING);
        sAppliedLightingEnabled = 1;
    }
    if (!sAppliedLightingValid) {
        sceGuLightMode(GU_SINGLE_COLOR);
        sceGuColorMaterial(GU_AMBIENT | GU_DIFFUSE);
        sceGuModelColor(0, 0xffffffffU, 0xffffffffU, 0);
    }
    if (!sAppliedLightingValid || sAppliedLighting.ambient != lighting->ambient) {
        sceGuAmbient(lighting->ambient | 0xff000000U);
    }
    for (uint32_t i = 0; i < GFX_PSP_MAX_LIGHTS; i++) {
        if (i < lighting->count) {
            const struct GfxPspDirectionalLight* light = &lighting->lights[i];
            const struct GfxPspDirectionalLight* applied = &sAppliedLighting.lights[i];
            const bool newLight = !sAppliedLightingValid || i >= sAppliedLighting.count;

            if (newLight || memcmp(applied->direction, light->direction, sizeof(light->direction)) != 0) {
                const ScePspFVector3 direction = { light->direction[0], light->direction[1], light->direction[2] };
                sceGuLight(i, GU_DIRECTIONAL, GU_AMBIENT_AND_DIFFUSE, &direction);
            }
            if (newLight) {
                sceGuLightColor(i, GU_AMBIENT, 0);
                sceGuLightColor(i, GU_SPECULAR, 0);
            }
            if (newLight || applied->color != light->color) {
                sceGuLightColor(i, GU_DIFFUSE, light->color);
            }
            if (newLight) {
                sceGuEnable(GU_LIGHT0 + i);
            }
        } else if (!sAppliedLightingValid || i < sAppliedLighting.count) {
            sceGuDisable(GU_LIGHT0 + i);
        }
    }
    sAppliedLighting = *lighting;
    sAppliedLightingValid = true;
}

/* ------------------------------------------------------------------------ */
/* Draws */

#define GFX_PC_BATCH_ARENA_BYTES (8 * 1024 * 1024)
static uint8_t* sBatchArena;
static size_t sBatchArenaCursor;

static void* gfx_pc_arena_alloc(size_t bytes) {
    size_t aligned = (bytes + 63) & ~(size_t)63;
    void* result;

    if (sBatchArena == NULL) {
        sBatchArena = malloc(GFX_PC_BATCH_ARENA_BYTES);
        if (sBatchArena == NULL) {
            abort();
        }
    }
    if (aligned > GFX_PC_BATCH_ARENA_BYTES) {
        abort();
    }
    if (sBatchArenaCursor + aligned > GFX_PC_BATCH_ARENA_BYTES) {
        /* Draws are consumed synchronously, so storage can be reused. */
        sBatchArenaCursor = 0;
    }
    result = sBatchArena + sBatchArenaCursor;
    sBatchArenaCursor += aligned;
    return result;
}

void gfx_scegu_sync_texture_cache(void) {
    /* GL owns texture storage; there is no shared VRAM to fence. */
}

static void gfx_pc_draw_triangles(float buf_vbo[], size_t buf_vbo_len, size_t buf_vbo_num_tris) {
    UNUSED_PARAM(buf_vbo_len);
    gfx_pc_ensure_shader_enabled();
    sceGuDrawArray(GU_TRIANGLES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_NORMAL_32BITF | GU_VERTEX_32BITF |
                                     GU_TRANSFORM_3D,
                   (int)(3 * buf_vbo_num_tris), NULL, buf_vbo);
}

/* The interpreter writes a batch in place, then commits and draws it. */
static void* sOpenBatch;
static size_t sOpenBatchBytes;

void* gfx_scegu_reserve_batch_vertices(size_t maxBytes) {
    if (sOpenBatch == NULL || sOpenBatchBytes < maxBytes) {
        free(sOpenBatch);
        sOpenBatch = malloc(maxBytes);
        sOpenBatchBytes = sOpenBatch != NULL ? maxBytes : 0;
        if (sOpenBatch == NULL) {
            abort();
        }
    }
    return sOpenBatch;
}

static void gfx_pc_draw_arena_triangles(const void* vertices, size_t numTris) {
    gfx_pc_ensure_shader_enabled();
    sceGuDrawArray(GU_TRIANGLES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_NORMAL_32BITF | GU_VERTEX_32BITF |
                                     GU_TRANSFORM_3D,
                   (int)(3 * numTris), NULL, vertices);
}

void gfx_scegu_draw_batch_triangles(const void* vertices, size_t bytes, size_t numTris) {
    UNUSED_PARAM(bytes);
    gfx_pc_draw_arena_triangles(vertices, numTris);
}

void* gfx_scegu_copy_batch_vertices(const void* vertices, size_t bytes) {
    void* copy = gfx_pc_arena_alloc(bytes);

    memmove(copy, vertices, bytes);
    return copy;
}

void gfx_scegu_draw_copied_triangles(const void* vertices, size_t numTris) {
    gfx_pc_draw_arena_triangles(vertices, numTris);
}

void gfx_scegu_draw_native_mesh(const void* vertices, const uint16_t* indices, unsigned int count,
                                const float model[4][4], uint32_t cull) {
    gfx_pc_ensure_shader_enabled();
    gfx_scegu_set_lighting(NULL);
    if (cull) {
        sceGuFrontFace(cull == G_CULL_BACK ? GU_CCW : GU_CW);
        sceGuEnable(GU_CULL_FACE);
    }
    sceGuSetMatrix(GU_MODEL, (const ScePspFMatrix4*)model);
    sceGuDrawArray(GU_TRIANGLES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_NORMAL_32BITF | GU_VERTEX_32BITF |
                                     GU_INDEX_16BIT | GU_TRANSFORM_3D,
                   (int)count, indices, vertices);
    sceGuSetMatrix(GU_MODEL, (const ScePspFMatrix4*)identity_matrix);
    if (cull) {
        sceGuDisable(GU_CULL_FACE);
        sceGuFrontFace(GU_CCW);
    }
}

static void gfx_pc_draw_fog_triangles(float buf_vbo[], size_t buf_vbo_len, size_t buf_vbo_num_tris,
                                      bool useTextureAlpha, bool restoreShaderState) {
    struct ShaderProgram* restoreShader = sAppliedShader;
    const int vertexFormat =
        (useTextureAlpha ? GU_TEXTURE_32BITF : 0) | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D;

    UNUSED_PARAM(buf_vbo_len);
    gfx_scegu_set_lighting(NULL);

    /* N64 fog is an RDP blend after combining: redraw the geometry as fog RGB
     * with the computed shade alpha. */
    if (useTextureAlpha) {
        const unsigned int fogRgb = ((const FogVertex*)buf_vbo)->color & 0x00ffffff;

        sceGuEnable(GU_TEXTURE_2D);
        sceGuTexEnvColor(fogRgb | 0xff000000);
        sceGuTexFunc(GU_TFX_BLEND, GU_TCC_RGBA);
    } else {
        sceGuDisable(GU_TEXTURE_2D);
    }
    sceGuDisable(GU_ALPHA_TEST);
    sceGuDepthMask(GU_TRUE);
    if (sDepthTestEnabled && sDepthWriteEnabled) {
        sceGuDepthFunc(GU_EQUAL);
    }
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    sceGuDrawArray(GU_TRIANGLES, vertexFormat, (int)(3 * buf_vbo_num_tris), NULL, buf_vbo);

    if (!restoreShaderState) {
        return;
    }
    sceGuDepthFunc(GU_GEQUAL);
    sceGuDepthMask(sDepthWriteEnabled ? GU_FALSE : GU_TRUE);
    if (useTextureAlpha) {
        sceGuTexEnvColor(sTextureEnvColor);
    }
    if (restoreShader != NULL) {
        sAppliedShader = NULL;
        gfx_pc_apply_shader(restoreShader);
    }
    if (!gl_blend) {
        sceGuDisable(GU_BLEND);
    }
}

void gfx_scegu_draw_triangles_2d(float buf_vbo[], size_t buf_vbo_len, size_t buf_vbo_num_tris) {
    VertexColor quad[2];
    int originX;
    int originY;

    UNUSED_PARAM(buf_vbo_len);
    UNUSED_PARAM(buf_vbo_num_tris);
    gfx_scegu_set_lighting(NULL);
    gfx_pc_ensure_shader_enabled();

    memcpy(quad, buf_vbo, sizeof(quad));
    /* GU_TRANSFORM_2D bypasses the centered viewport: apply its origin. */
    originX = (SCR_WIDTH - (int)gfx_current_dimensions.width) / 2;
    originY = (SCR_HEIGHT - (int)gfx_current_dimensions.height) / 2;
    quad[0].x += originX;
    quad[0].y += originY;
    quad[1].x += originX;
    quad[1].y += originY;
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_COLOR_8888 | GU_VERTEX_16BIT | GU_TRANSFORM_2D, 2, NULL, quad);
}

/* ------------------------------------------------------------------------ */
/* Framebuffer effects */

static uint32_t* sFramebufferCopy;
static size_t sFramebufferCopyCapacity;

static uint32_t* gfx_pc_framebuffer_scratch(void) {
    const size_t needed = (size_t)SCR_WIDTH * SCR_HEIGHT;

    if (sFramebufferCopyCapacity < needed) {
        free(sFramebufferCopy);
        sFramebufferCopy = malloc(needed * sizeof(uint32_t));
        sFramebufferCopyCapacity = sFramebufferCopy != NULL ? needed : 0;
    }
    return sFramebufferCopy;
}

#ifdef TARGET_VITA
static void PcGl_ReadFrame(void* pixels) {
    PcGu_ReadColor(pixels, SCR_WIDTH);
}

static void PcGl_WriteFrame(void* pixels) {
    PcGu_WriteColor(pixels, SCR_WIDTH);
}
#endif

void gfx_scegu_apply_vismono(uint8_t primR, uint8_t primG, uint8_t primB, uint8_t alpha, uint8_t envR, uint8_t envG,
                             uint8_t envB) {
    uint32_t* pixels;

    if (alpha == 0) {
        return;
    }
    pixels = gfx_pc_framebuffer_scratch();
    if (pixels == NULL) {
        return;
    }
#ifdef TARGET_VITA
    OotVitaRender_Call(PcGl_ReadFrame, pixels);
#else
    PcGu_ReadColor(pixels, SCR_WIDTH);
#endif
    for (int i = 0; i < SCR_WIDTH * SCR_HEIGHT; i++) {
        const uint32_t pixel = pixels[i];
        const unsigned int r = pixel & 0xFF;
        const unsigned int g = (pixel >> 8) & 0xFF;
        const unsigned int b = (pixel >> 16) & 0xFF;
        const unsigned int intensity = ((r * 2) + (g * 4) + b + 3) / 7;
        const unsigned int tintR = envR + (((int)primR - envR) * (int)intensity + 127) / 255;
        const unsigned int tintG = envG + (((int)primG - envG) * (int)intensity + 127) / 255;
        const unsigned int tintB = envB + (((int)primB - envB) * (int)intensity + 127) / 255;
        const unsigned int outR = ((tintR * alpha) + (r * (255 - alpha)) + 127) / 255;
        const unsigned int outG = ((tintG * alpha) + (g * (255 - alpha)) + 127) / 255;
        const unsigned int outB = ((tintB * alpha) + (b * (255 - alpha)) + 127) / 255;

        pixels[i] = (pixel & 0xFF000000U) | (outB << 16) | (outG << 8) | outR;
    }
#ifdef TARGET_VITA
    OotVitaRender_Call(PcGl_WriteFrame, pixels);
#else
    PcGu_WriteColor(pixels, SCR_WIDTH);
#endif
}

/* Shadow masks: the PSP draws stamps with stencil-replaced alpha. The result
 * is a pure function of the stamp list, so build it on the CPU. */
static uint8_t sShadowStampAtlas[16 * 128];
static bool sShadowStampAtlasReady;

static void gfx_pc_init_shadow_atlas(void) {
    static const uint8_t heights[7] = { 7, 8, 12, 6, 14, 3, 3 };
    static const uint8_t topOffsets[7] = { 3, 4, 6, 2, 7, 1, 1 };
    static const uint8_t widths[7][14] = {
        { 2, 3, 4, 4, 4, 3, 2 },
        { 2, 3, 4, 4, 4, 4, 3, 2 },
        { 2, 4, 5, 5, 6, 6, 6, 6, 5, 5, 4, 2 },
        { 1, 2, 3, 3, 2, 1 },
        { 2, 4, 5, 6, 7, 8, 8, 8, 8, 7, 6, 5, 4, 2 },
        { 3, 3, 3 },
        { 1, 1, 1 },
    };

    if (sShadowStampAtlasReady) {
        return;
    }
    for (int type = 0; type < 7; type++) {
        for (int row = 0; row < heights[type]; row++) {
            const int width = widths[type][row];
            const int end = width + (type >= 5 ? 1 : (type == 0 || type == 3 ? -1 : 0));

            for (int x = -width; x < end; x++) {
                sShadowStampAtlas[(8 - topOffsets[type] + row) * 128 + type * 16 + 8 + x] = 1;
            }
        }
    }
    sShadowStampAtlasReady = true;
}

static void gfx_pc_shadow_fill(uint8_t mask[64 * 64], int x, int y, int width, int height, int u, int v,
                               bool fromAtlas) {
    for (int py = y < 0 ? 0 : y; py < y + height && py < 64; py++) {
        for (int px = x < 0 ? 0 : x; px < x + width && px < 64; px++) {
            if (!fromAtlas || sShadowStampAtlas[(v + py - y) * 128 + (u + px - x)]) {
                mask[py * 64 + px] = 1;
            }
        }
    }
}

void gfx_scegu_upload_shadow_mask(int tile, unsigned int textureId, const OotPspShadowMask* mask) {
    static uint8_t coverage[64 * 64];
    static uint32_t pixels[64 * 64];
    const unsigned int stampCount = mask->count < OOT_PSP_SHADOW_MAX_STAMPS ? mask->count : OOT_PSP_SHADOW_MAX_STAMPS;

    gfx_pc_init_shadow_atlas();
    memset(coverage, 0, sizeof(coverage));
    if (mask->flags & OOT_PSP_SHADOW_BORDER) {
        gfx_pc_shadow_fill(coverage, 0, 0, 64, 1, 0, 0, false);
        gfx_pc_shadow_fill(coverage, 0, 63, 64, 1, 0, 0, false);
        gfx_pc_shadow_fill(coverage, 0, 1, 1, 62, 0, 0, false);
        gfx_pc_shadow_fill(coverage, 63, 1, 1, 62, 0, 0, false);
    }
    for (unsigned int i = 0; i < stampCount; i++) {
        const OotPspShadowStamp* stamp = &mask->stamps[i];
        int x = stamp->x;
        int y = stamp->y;

        if (stamp->type >= 7) {
            continue;
        }
        if (mask->flags & OOT_PSP_SHADOW_WRAP_ROWS) {
            const int row = x >= 0 ? x / 64 : (x - 63) / 64;

            x -= row * 64;
            y += row;
            for (int offset = -1; offset <= 1; offset++) {
                gfx_pc_shadow_fill(coverage, x + offset * 64 - 8, y - offset - 8, 16, 16, stamp->type * 16, 0, true);
            }
        } else {
            gfx_pc_shadow_fill(coverage, x - 8, y - 8, 16, 16, stamp->type * 16, 0, true);
        }
    }
    for (int y = 0; y < 64; y++) {
        uint32_t value = 0xFFFFFFFFU;

        if (mask->flags & OOT_PSP_SHADOW_GRADIENT) {
            value = (uint8_t)(mask->gradientBase - y * mask->gradientStep) * 0x01010101U;
        }
        for (int x = 0; x < 64; x++) {
            pixels[y * 64 + x] = coverage[y * 64 + x] ? value : 0;
        }
    }

    sTextureBound = textureId;
    texman_upload(64, 64, GU_PSM_8888, pixels);
    gfx_pc_select_texture(tile, textureId);
}

/* Depth queries for lens flares and the sun (z_lights.c, z_kankyo.c). */
static bool gfx_pc_read_depth(int32_t x, int32_t y, uint16_t* depth) {
    const float scale = (float)gfx_current_dimensions.height / 240.0f;
    const int32_t screenX = (int32_t)(((float)SCR_WIDTH * 0.5f) + ((x - 160) * scale));
    const int32_t screenY = (int32_t)((((float)SCR_HEIGHT - gfx_current_dimensions.height) * 0.5f) + (y * scale));

    return PcGu_ReadDepth(screenX, screenY, depth);
}

bool gfx_scegu_depth_is_clear(int32_t x, int32_t y) {
    uint16_t depth;

    return gfx_pc_read_depth(x, y, &depth) && depth == 0;
}

bool gfx_scegu_depth_test(int32_t x, int32_t y, float projectedZ) {
    uint16_t depth;
    uint32_t projectedDepth;

    if (!gfx_pc_read_depth(x, y, &depth)) {
        return false;
    }
    if (projectedZ < 0.0f) {
        projectedZ = 0.0f;
    } else if (projectedZ > 1.0f) {
        projectedZ = 1.0f;
    }
    /* Depth is reversed: 0 is the far plane and 0xFFFF the near plane. */
    projectedDepth = (uint32_t)((1.0f - projectedZ) * 65535.0f);
    return projectedDepth >= depth;
}

/* Pause background: the frame before the pause menu is kept as a still. */
static bool sPauseBgActive;
static bool sPauseBgCaptureRequested;
static bool sPauseBgCaptured;
#ifndef TARGET_VITA
static uint32_t* sPauseBgBuffer;
static int sPauseBgWidth;
static int sPauseBgHeight;
#endif

void gfx_scegu_request_pause_background(void) {
    sPauseBgCaptureRequested = true;
}

void gfx_scegu_set_pause_background_active(bool active) {
    sPauseBgActive = active;
    if (!active) {
        sPauseBgCaptureRequested = false;
        sPauseBgCaptured = false;
    }
}

/* ------------------------------------------------------------------------ */
/* Frame */

static void gfx_pc_configure_gu(void) {
    sceGuOffset(2048 - (SCR_WIDTH / 2), 2048 - (SCR_HEIGHT / 2));
    sceGuViewport(2048, 2048, SCR_WIDTH, SCR_HEIGHT);
    sceGuDepthRange(0xffff, 0);
    sceGuSendCommandf(0x44, 65535.0f);
    sceGuSendCommandf(PC_GU_CMD_VIEWPORT_Z_CENTER, 0.0f);
    sceGuScissor(0, 0, SCR_WIDTH, SCR_HEIGHT);
    sScissorBounds[0] = sScissorBounds[1] = 0;
    sScissorBounds[2] = SCR_WIDTH;
    sScissorBounds[3] = SCR_HEIGHT;
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuEnable(GU_DEPTH_TEST);
    sceGuDepthFunc(GU_GEQUAL);
    sceGuShadeModel(GU_SMOOTH);
    sceGuEnable(GU_CLIP_PLANES);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0x55, 0xff);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    sceGuDisable(GU_LIGHTING);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_CULL_FACE);
    sceGuFrontFace(GU_CCW);
    sceGuDepthMask(GU_FALSE);
    sceGuTexEnvColor(0xffffffff);
    sceGuTexOffset(0.0f, 0.0f);
    sceGuTexWrap(GU_REPEAT, GU_REPEAT);
    sAppliedDepthBias = ~0U;
}

static void gfx_pc_init(void) {
    int width;
    int height;

    PcGu_GetRenderSize(&width, &height);
    sScreenWidth = width;
    sScreenHeight = height;
    sDepthTestEnabled = true;
    sDepthWriteEnabled = true;
    sTextureEnvColor = 0xffffffff;
    active_texture_tile = -1;
    sAppliedShader = NULL;
    memset(tmu_state, 0, sizeof(tmu_state));
    gfx_pc_configure_gu();
}

static void gfx_pc_on_resize(void) {
}

static void gfx_pc_start_frame(void) {
    int width;
    int height;
    bool hasPauseBackground;

    PcGu_GetRenderSize(&width, &height);
    if (width != sScreenWidth || height != sScreenHeight) {
        sScreenWidth = width;
        sScreenHeight = height;
        sPauseBgCaptured = false;
        gfx_pc_configure_gu();
    }
    PcGu_BeginFrame();
    gfx_pc_invalidate_lighting();
    active_texture_tile = -1;
    sAppliedShader = NULL;

#ifdef TARGET_VITA
    if (sPauseBgCaptureRequested) {
        /* The game target already contains the background on this frame. */
        sPauseBgCaptured = PcGu_CopyPauseBackground(true);
        sPauseBgCaptureRequested = false;
    } else if (sPauseBgActive && sPauseBgCaptured) {
        sPauseBgCaptured = PcGu_CopyPauseBackground(false);
    }
    hasPauseBackground = sPauseBgActive && sPauseBgCaptured;
#else
    if (sPauseBgCaptureRequested) {
        const size_t needed = (size_t)SCR_WIDTH * SCR_HEIGHT;

        if (sPauseBgBuffer == NULL || sPauseBgWidth * sPauseBgHeight < (int)needed) {
            free(sPauseBgBuffer);
            sPauseBgBuffer = malloc(needed * sizeof(uint32_t));
        }
        if (sPauseBgBuffer != NULL) {
            PcGu_ReadColor(sPauseBgBuffer, SCR_WIDTH);
            sPauseBgWidth = SCR_WIDTH;
            sPauseBgHeight = SCR_HEIGHT;
            sPauseBgCaptured = true;
        }
        sPauseBgCaptureRequested = false;
    }
    hasPauseBackground = sPauseBgActive && sPauseBgCaptured && sPauseBgWidth == SCR_WIDTH &&
                         sPauseBgHeight == SCR_HEIGHT;
    if (hasPauseBackground) {
        PcGu_WriteColor(sPauseBgBuffer, SCR_WIDTH);
    }
#endif

    sceGuDisable(GU_SCISSOR_TEST);
    sceGuDepthMask(GU_TRUE);
    sceGuClearDepth(0);
    if (hasPauseBackground) {
        sceGuClear(GU_DEPTH_BUFFER_BIT);
    } else {
        sceGuClearColor(0xFF000000);
        sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT);
    }
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDepthMask(GU_FALSE);
    sceGuSetMatrix(GU_VIEW, (const ScePspFMatrix4*)identity_matrix);
    sceGuSetMatrix(GU_MODEL, (const ScePspFMatrix4*)identity_matrix);
}

static void gfx_pc_end_frame(void) {
}

static void gfx_pc_finish_render(void) {
}

struct GfxRenderingAPI gfx_pc_gl_api = {
    gfx_pc_z_is_from_0_to_1,
    gfx_pc_unload_shader,
    gfx_pc_load_shader,
    gfx_pc_create_and_load_new_shader,
    gfx_pc_lookup_shader,
    gfx_pc_shader_get_info,
    gfx_pc_new_texture,
    gfx_pc_select_texture,
    gfx_pc_upload_texture,
    gfx_pc_set_sampler_parameters,
    gfx_pc_set_texture_env_color,
    gfx_pc_set_depth_test,
    gfx_pc_set_depth_mask,
    gfx_pc_set_depth_bias,
    gfx_pc_set_viewport,
    gfx_pc_set_scissor,
    gfx_pc_set_use_alpha,
    gfx_pc_draw_triangles,
    gfx_pc_draw_fog_triangles,
    gfx_pc_init,
    gfx_pc_on_resize,
    gfx_pc_start_frame,
    gfx_pc_end_frame,
    gfx_pc_finish_render,
};

/* ------------------------------------------------------------------------ */
/* Window manager API */

static void gfx_pc_wapi_init(const char* game_name, bool start_in_fullscreen) {
    UNUSED_PARAM(game_name);
    UNUSED_PARAM(start_in_fullscreen);
}

static void gfx_pc_wapi_set_keyboard_callbacks(bool (*on_key_down)(int scancode), bool (*on_key_up)(int scancode),
                                               void (*on_all_keys_up)(void)) {
    UNUSED_PARAM(on_key_down);
    UNUSED_PARAM(on_key_up);
    UNUSED_PARAM(on_all_keys_up);
}

static void gfx_pc_wapi_set_fullscreen_changed_callback(void (*on_fullscreen_changed)(bool is_now_fullscreen)) {
    UNUSED_PARAM(on_fullscreen_changed);
}

static void gfx_pc_wapi_set_fullscreen(bool enable) {
    UNUSED_PARAM(enable);
}

static void gfx_pc_wapi_main_loop(void (*run_one_game_iter)(void)) {
    UNUSED_PARAM(run_one_game_iter);
}

static void gfx_pc_wapi_get_dimensions(uint32_t* width, uint32_t* height) {
    OotPcRenderer_GetViewportSize(width, height);
}

static void gfx_pc_wapi_handle_events(void) {
}

static bool gfx_pc_wapi_start_frame(void) {
    return true;
}

static void gfx_pc_wapi_swap_buffers_begin(void) {
    OotPcRenderer_Present();
}

static void gfx_pc_wapi_swap_buffers_end(void) {
}

static double gfx_pc_wapi_get_time(void) {
    return (double)OotPc_GetMicroseconds() / 1000000.0;
}

struct GfxWindowManagerAPI gfx_pc_window_api = {
    gfx_pc_wapi_init,
    gfx_pc_wapi_set_keyboard_callbacks,
    gfx_pc_wapi_set_fullscreen_changed_callback,
    gfx_pc_wapi_set_fullscreen,
    gfx_pc_wapi_main_loop,
    gfx_pc_wapi_get_dimensions,
    gfx_pc_wapi_handle_events,
    gfx_pc_wapi_start_frame,
    gfx_pc_wapi_swap_buffers_begin,
    gfx_pc_wapi_swap_buffers_end,
    gfx_pc_wapi_get_time,
};
