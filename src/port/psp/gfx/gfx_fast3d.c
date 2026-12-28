#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <assert.h>
#ifdef TARGET_VITA
#include <arm_neon.h>
#endif

#ifndef _LANGUAGE_C
#define _LANGUAGE_C
#endif
#include "ultra64.h"
#include "ultra64/gs2dex.h"

#if defined(TARGET_PSP)
#ifdef GU_PI
#undef GU_PI
#endif
#include <pspfpu.h>
#include <pspgu.h>
#include <pspgum.h>
#include <pspkernel.h>
#include "pspmath.h"
#else
#include "gfx_pc_gu.h"
#include "oot_pc_platform.h"
#endif

/* The PC port renders through the PSP GE data path; gfx_pc_gu emulates the GE. */
#if defined(TARGET_PSP) || defined(TARGET_PC)
#define GFX_PSP_GE 1
#else
#define GFX_PSP_GE 0
#endif

/* gSegments holds K0-physical addresses on PSP; on PC OS_K0_TO_PHYSICAL is
 * the identity, so the table already holds host pointers. */
#if defined(TARGET_PC)
#define GFX_GSEGMENT_K0BASE 0
#else
#define GFX_GSEGMENT_K0BASE K0BASE
#endif

#include "gfx_fast3d.h"
#include "gfx_cc.h"
#include "gfx_window_manager_api.h"
#include "gfx_rendering_api.h"
#include "gfx_psp_lighting.h"
#include "gfx_screen_config.h"
#if GFX_PSP_GE
#include "buffers.h"
#include "oot_psp_frame_interpolation.h"
#ifdef TARGET_PSP
#include "oot_texture_animation.h"
#endif
#include "oot_psp_zone_profile.h"
#endif
#include "oot_port_macros.h"
#include "oot_psp_asset_loader.h"
#include "oot_psp_compat.h"
#include "oot_psp_gfx_ext.h"
#include "oot_psp_shadow.h"
#include "oot_psp_memory.h"
#if GFX_PSP_GE
#include "oot_psp_performance.h"
#include "oot_psp_video.h"
#include "oot_psp_video_thread.h"
#if defined(TARGET_PSP)
#include "gfx_psp_me_tex.h"
#endif
#endif
#include "segmented_address.h"
#include "sys_matrix.h"
#include "oot_psp_me_render.h"
#include "oot_psp_me_render_tu.h"

/* Segment table as it stood when the graphics task was submitted. With the
 * Media Engine renderer the game may already be updating gSegments for the
 * next tick; synchronous rendering captures the identical table. */
static uintptr_t sGfxTaskSegments[NUM_SEGMENTS];

void gfx_set_task_segments(const uintptr_t* segments) {
    memcpy(sGfxTaskSegments, segments, sizeof(sGfxTaskSegments));
}
#define gSegments sGfxTaskSegments

#define STRINGIFY(x) #x
#define TOSTRING(x) STRINGIFY(x)
#define INFO_MSG(x) printf("%s %s\n", __FILE__ ":" TOSTRING(__LINE__), x)
#define _UNUSED(x) (void)(x)

#define SUPPORT_CHECK(x) assert(x)

#if GFX_PSP_GE
/* Keep substantial display-list handlers out of gfx_run_dl().  That dispatch
 * loop is hot and needs to fit in the PSP's small instruction cache. */
#define GFX_DL_HANDLER __attribute__((noinline))
#else
#define GFX_DL_HANDLER
#endif

#ifndef OOT_PSP_GFX_DIAGNOSTICS
#define OOT_PSP_GFX_DIAGNOSTICS 0
#endif

// SCALE_M_N: upscale/downscale M-bit integer to N-bit
#define SCALE_5_8(VAL_) (((VAL_) * 0xFF) / 0x1F)
#define SCALE_8_5(VAL_) ((((VAL_) + 4) * 0x1F) / 0xFF)
#define SCALE_4_8(VAL_) ((VAL_) * 0x11)
#define SCALE_8_4(VAL_) ((VAL_) / 0x11)
#define SCALE_3_8(VAL_) ((VAL_) * 0x24)
#define SCALE_8_3(VAL_) ((VAL_) / 0x24)

#define SCREEN_WIDTH 320
#define SCREEN_HEIGHT 240
#define HALF_SCREEN_WIDTH (SCREEN_WIDTH / 2)
#define HALF_SCREEN_HEIGHT (SCREEN_HEIGHT / 2)

#define RATIO_X (gfx_current_dimensions.width / (2.0f * HALF_SCREEN_WIDTH))
#define RATIO_Y (gfx_current_dimensions.height / (2.0f * HALF_SCREEN_HEIGHT))

#define MAX_BUFFERED (1024)
#define MAX_LIGHTS 7
#define MAX_VERTICES 64
#define GFX_TLUT_SIZE_BYTES 512
#define GFX_CI4_TLUT_SIZE_BYTES 32
#define MODELVIEW_STACK_SIZE 11

#define PSP_NATIVE_ADDR_START 0x08800000U
#define PSP_NATIVE_ADDR_END 0x0C000000U
#define PSP_SEGMENTED_COLLISION_OFFSET_MAX 0x00010000U
#define PSP_ASSET_SYMBOL_GIDENTITYMTX 0x0E000001U

/* Pixel Formats */
#define GU_PSM_5650		(0) /* Display, Texture, Palette */
#define GU_PSM_5551		(1) /* Display, Texture, Palette */
#define GU_PSM_4444		(2) /* Display, Texture, Palette */
#define GU_PSM_8888		(3) /* Display, Texture, Palette */
#define GU_PSM_T4		(4) /* Texture */
#define GU_PSM_T8		(5) /* Texture */
#define GU_PSM_T16		(6) /* Texture */
#define GU_PSM_T32		(7) /* Texture */
extern void gfx_scegu_draw_triangles_2d(float buf_vbo[], size_t buf_vbo_len, size_t buf_vbo_num_tris);
extern float identity_matrix[4][4];
extern Mtx D_01000000;

#if GFX_PSP_GE
struct GfxCmdSnapshot {
    uintptr_t addr;
    uint32_t w0;
    uint32_t w1;
};
#endif

struct RGBA {
    uint8_t r, g, b, a;
} __attribute__((packed, aligned(4)));

struct XYWidthHeight {
    uint16_t x, y, width, height;
} __attribute__((packed, aligned(4)));

struct LoadedVertex {
    float x, y, z, w;
    float _x, _y, _z, _w;
    float u, v;
    struct RGBA color;
    uint8_t clip_rej;
    uint8_t fog_alpha;
    uint16_t decal_lifted; /* Load-time metadata; triangle setup reads original RSP slots. */
    float normal[3];
    uint32_t lighting;
} __attribute__((packed, aligned(16)));

#if GFX_PSP_GE
typedef char LoadedVertex_vfpu_size_check[(sizeof(struct LoadedVertex) == 64) ? 1 : -1];
typedef char LoadedVertex_normal_offset_check[(offsetof(struct LoadedVertex, normal) == 48) ? 1 : -1];
typedef char LoadedVertex_lighting_offset_check[(offsetof(struct LoadedVertex, lighting) == 60) ? 1 : -1];
typedef char Vtx_vfpu_size_check[(sizeof(Vtx) == 16) ? 1 : -1];
/* Keep the assembly entry point to four arguments so it does not depend on PSP EABI extension registers. */
struct GfxVfpuTransformState {
    const float (*model)[4];
    const float (*projection)[4];
    float fog_mul;
    float fog_offset;
    uint32_t fog_enabled;
    uint32_t lighting_enabled;
};
#if defined(TARGET_PSP)
typedef char GfxVfpuTransformState_size_check[(sizeof(struct GfxVfpuTransformState) == 24) ? 1 : -1];
#endif
extern uint32_t gfx_clip_to_hyperplane_vfpu(struct LoadedVertex *dest, const struct LoadedVertex *source,
                                            const float plane[4], uint32_t inCount);
extern void gfx_transform_vertices_vfpu(struct LoadedVertex* dest, const Vtx* source, uint32_t count,
                                        const struct GfxVfpuTransformState* state);

/* Scalar transcriptions of gfx_transform_vfpu.s and gfx_clip_vfpu.s for the
 * Media Engine, which has no VFPU. They write the same fields; reciprocals
 * are exact divisions (test_psp_vertex_pipeline.py compares them). */
static void gfx_transform_vertices_scalar(struct LoadedVertex* restrict dest, const Vtx* source, uint32_t count,
                                          const struct GfxVfpuTransformState* state) {
    const float (*m)[4] = state->model;
    const float (*p)[4] = state->projection;

#ifdef TARGET_VITA
    /* Compute all four coordinates together while preserving the order of the sums. */
    const float32x4_t m0 = vld1q_f32(m[0]), m1 = vld1q_f32(m[1]), m2 = vld1q_f32(m[2]), m3 = vld1q_f32(m[3]);
    const float32x4_t p0 = vld1q_f32(p[0]), p1 = vld1q_f32(p[1]), p2 = vld1q_f32(p[2]), p3 = vld1q_f32(p[3]);
#endif

    for (; count != 0; count--, dest++, source++) {
        const uint8_t* raw = (const uint8_t*)source;
        uint8_t fog = 0;
#ifdef TARGET_VITA
        /* Widen XYZ and the unused flag together. Keep the coefficients
         * in NEON lanes between the model and projection transforms. */
        int16x4_t packed = vreinterpret_s16_u8(vld1_u8(raw));
        float32x4_t xyz = vcvtq_f32_s32(vmovl_s16(packed));
        float32x4_t model = vmulq_lane_f32(m0, vget_low_f32(xyz), 0);
        model = vmlaq_lane_f32(model, m1, vget_low_f32(xyz), 1);
        model = vmlaq_lane_f32(model, m2, vget_high_f32(xyz), 0);
        model = vaddq_f32(model, m3);
        float32x4_t clip = vmulq_lane_f32(p0, vget_low_f32(model), 0);
        clip = vmlaq_lane_f32(clip, p1, vget_low_f32(model), 1);
        clip = vmlaq_lane_f32(clip, p2, vget_high_f32(model), 0);
        clip = vmlaq_lane_f32(clip, p3, vget_high_f32(model), 1);
        vst1q_u8((uint8_t*)dest, vreinterpretq_u8_f32(model));
        vst1q_u8((uint8_t*)dest + 16, vreinterpretq_u8_f32(clip));
#else
        const int16_t* ob = source->v.ob;
        float model[4];
        float clip[4];
        int i;

        for (i = 0; i < 4; i++) {
            model[i] = (float)ob[0] * m[0][i] + (float)ob[1] * m[1][i] + (float)ob[2] * m[2][i] + m[3][i];
        }
        for (i = 0; i < 4; i++) {
            clip[i] = model[0] * p[0][i] + model[1] * p[1][i] + model[2] * p[2][i] + model[3] * p[3][i];
        }
        dest->x = model[0];
        dest->y = model[1];
        dest->z = model[2];
        dest->w = model[3];
        dest->_x = clip[0];
        dest->_y = clip[1];
        dest->_z = clip[2];
        dest->_w = clip[3];
#endif
        dest->color.a = raw[15];
        if (state->fog_enabled && !(clip[3] <= 0.0f)) {
            float f = (clip[2] / clip[3]) * state->fog_mul + state->fog_offset;
            f = f < 0.0f ? 0.0f : (f > 255.0f ? 255.0f : f);
            fog = (uint8_t)(int32_t)f;
        }
        dest->fog_alpha = fog;
        if (state->lighting_enabled) {
#ifdef TARGET_VITA
            /* The high four bytes contain the signed normal and alpha. */
            int16x4_t n = vget_high_s16(vmovl_s8(vld1_s8((const int8_t*)raw + 8)));
            float32x4_t dir = vcvtq_f32_s32(vmovl_s16(n));
            float32x4_t normal = vmulq_lane_f32(m0, vget_low_f32(dir), 0);
            normal = vmlaq_lane_f32(normal, m1, vget_low_f32(dir), 1);
            normal = vmlaq_lane_f32(normal, m2, vget_high_f32(dir), 0);
            vst1_f32(dest->normal, vget_low_f32(normal));
            vst1q_lane_f32(&dest->normal[2], normal, 2);
#else
            const float nx = (float)(int8_t)raw[12];
            const float ny = (float)(int8_t)raw[13];
            const float nz = (float)(int8_t)raw[14];
            for (i = 0; i < 3; i++) {
                dest->normal[i] = nx * m[0][i] + ny * m[1][i] + nz * m[2][i];
            }
#endif
        } else {
            dest->normal[0] = dest->normal[1] = dest->normal[2] = 0.0f;
        }
        dest->lighting = 0; /* the VFPU stores a zero fourth normal lane here */
    }
}

static inline uint8_t gfx_clip_lerp_byte(uint32_t from, uint32_t to, float t) {
    return (uint8_t)(int32_t)((float)from + ((float)to - (float)from) * t);
}

static void gfx_clip_intersect_scalar(struct LoadedVertex* out, const struct LoadedVertex* b,
                                      const struct LoadedVertex* a, float t) {
    int i;

#ifdef TARGET_VITA
    /* The first two vectors are model and clip coordinates. UVs follow. */
    for (i = 0; i < 2; i++) {
        float32x4_t start = vreinterpretq_f32_u8(vld1q_u8((const uint8_t*)b + i * 16));
        float32x4_t end = vreinterpretq_f32_u8(vld1q_u8((const uint8_t*)a + i * 16));
        float32x4_t result = vmlaq_n_f32(start, vsubq_f32(end, start), t);
        vst1q_u8((uint8_t*)out + i * 16, vreinterpretq_u8_f32(result));
    }
#else
    out->x = b->x + (a->x - b->x) * t;
    out->y = b->y + (a->y - b->y) * t;
    out->z = b->z + (a->z - b->z) * t;
    out->w = b->w + (a->w - b->w) * t;
    out->_x = b->_x + (a->_x - b->_x) * t;
    out->_y = b->_y + (a->_y - b->_y) * t;
    out->_z = b->_z + (a->_z - b->_z) * t;
    out->_w = b->_w + (a->_w - b->_w) * t;
#endif
    out->u = b->u + (a->u - b->u) * t;
    out->v = b->v + (a->v - b->v) * t;
    for (i = 0; i < 3; i++) {
        out->normal[i] = b->normal[i] + (a->normal[i] - b->normal[i]) * t;
    }
    out->lighting = b->lighting;
    out->color.r = gfx_clip_lerp_byte(b->color.r, a->color.r, t);
    out->color.g = gfx_clip_lerp_byte(b->color.g, a->color.g, t);
    out->color.b = gfx_clip_lerp_byte(b->color.b, a->color.b, t);
    out->color.a = gfx_clip_lerp_byte(b->color.a, a->color.a, t);
    out->clip_rej = 0;
    out->fog_alpha = gfx_clip_lerp_byte(b->fog_alpha, a->fog_alpha, t);
}

static uint32_t gfx_clip_to_hyperplane_scalar(struct LoadedVertex* dest, const struct LoadedVertex* source,
                                              const float plane[4], uint32_t inCount) {
    const union { uint32_t bits; float value; } epsilon = { 0x322BCC77U };
    const struct LoadedVertex* b;
    float bDot;
    uint32_t outCount = 0;
    uint32_t i;

    if (inCount == 0) {
        return 0;
    }
    b = &source[0];
    bDot = b->_x * plane[0] + b->_y * plane[1] + b->_z * plane[2] + b->_w * plane[3];
    for (i = 1; i <= inCount; i++) {
        const struct LoadedVertex* a = &source[i == inCount ? 0 : i];
        const float aDot = a->_x * plane[0] + a->_y * plane[1] + a->_z * plane[2] + a->_w * plane[3];

        if (aDot > epsilon.value) {
            if (!(bDot > epsilon.value)) {
                gfx_clip_intersect_scalar(dest++, b, a, bDot / (bDot - aDot));
                outCount++;
            }
        } else {
            if (bDot > epsilon.value) {
                gfx_clip_intersect_scalar(dest++, b, a, bDot / (bDot - aDot));
                outCount++;
            }
            *dest++ = *a;
            outCount++;
        }
        b = a;
        bDot = aDot;
    }
    return outCount;
}

static inline void gfx_transform_vertices(struct LoadedVertex* dest, const Vtx* source, uint32_t count,
                                          const struct GfxVfpuTransformState* state) {
#if defined(TARGET_PSP)
    if (OotPspMeRender_OnMe()) {
        gfx_transform_vertices_scalar(dest, source, count, state);
        return;
    }
    gfx_transform_vertices_vfpu(dest, source, count, state);
#else
    gfx_transform_vertices_scalar(dest, source, count, state);
#endif
}
#endif

typedef struct VertexColor {
	/* Texture rectangles commonly use a negative dtdy (the sandstorm is one),
	 * so keep the coordinates signed while the CPU applies tile shifts and
	 * origins. Repeat coordinates are normalized before GU submission because
	 * its 16-bit sprite path otherwise interprets the negative bit pattern as a
	 * very large coordinate. */
	short u, v;
	struct RGBA color;
	unsigned short x, y, z;
} VertexColor __attribute__((aligned(16)));

/* Keep the hot cache keys naturally aligned on both MIPS processors. */
struct TextureHashmapNode {
    struct TextureHashmapNode* next;
    const uint8_t* texture_addr;
    uint32_t row_stride_bytes;
    uint32_t texture_id;
#if GFX_PSP_GE
    uint32_t source_key;
    const uint8_t* palette_addr;
    uint32_t palette_key;
    uint32_t last_used_frame;
    uint16_t upload_width, upload_height;
#endif
    uint16_t width, height;
    uint8_t fmt, siz;
    uint8_t source_nibble_offset;
    uint8_t cms, cmt;
    uint8_t masks, maskt;
#if GFX_PSP_GE
    uint8_t mirror_s, mirror_t;
    bool gpu_shadow;
#endif
    bool linear_filter;
};
static struct {
    struct TextureHashmapNode *hashmap[2 * GFX_TEXTURE_CACHE_CAPACITY];
    struct TextureHashmapNode pool[GFX_TEXTURE_CACHE_CAPACITY];
    uint32_t pool_pos;
} gfx_texture_cache;
#if GFX_PSP_GE
static uint32_t sTextureCacheFrameSerial;
#endif

struct ColorCombiner {
    uint32_t cc_id;
    struct ShaderProgram *prg;
    uint8_t used_textures[2];
    int8_t active_texture;
    uint8_t vertex_color_source[2];
    uint8_t texture_blend_color_source;
    bool texture_blend;
    bool uses_texture_alpha;
} __attribute__((packed, aligned(4)));

#define COLOR_COMBINER_CACHE_SET_COUNT 32
#define COLOR_COMBINER_CACHE_WAYS 4
typedef struct ColorCombinerCacheEntry {
    struct ColorCombiner combiner;
    bool valid;
} ColorCombinerCacheEntry;
static ColorCombinerCacheEntry color_combiner_cache[COLOR_COMBINER_CACHE_SET_COUNT][COLOR_COMBINER_CACHE_WAYS];
static uint8_t color_combiner_cache_next_way[COLOR_COMBINER_CACHE_SET_COUNT];

struct TriPipelineState {
    struct ColorCombiner *comb;
    bool use_alpha;
    bool use_fog;
    bool used_textures[2];
    bool use_texture;
    bool two_texture_blend;
    bool two_texture_blend_uses_prim_lod;
    bool two_texture_alpha_blend;
    bool arrow_glow;
    bool fog_uses_texture_alpha;
    bool flame_texture_atlas;
    bool texture_tint_colors_corrected;
    bool two_texture_uncompensated_alpha;
    struct RGBA texture_tint_env_color;
    bool color_mul_env;
    bool color_mul_prim;
    bool alpha_mul_env;
#if OOT_PSP_ME_RENDER
    bool simpleShade;
#endif
    float tex_u_scale[2], tex_v_scale[2];
    float tex_u_bias[2], tex_v_bias[2];
} __attribute__((aligned(4)));

typedef struct TextureTileState {
    uint8_t fmt;
    uint8_t siz;
    uint8_t cms, cmt;
    uint8_t masks, maskt;
    uint8_t shifts, shiftt;
    uint16_t uls, ult, lrs, lrt; // U10.2
    uint32_t line_size_bytes;
} TextureTileState;

static struct RSP {
    float modelview_matrix_stack[MODELVIEW_STACK_SIZE][4][4]__attribute__((aligned(16)));

    float P_matrix[4][4] __attribute__((aligned(16)));
    uint8_t modelview_matrix_stack_size;
    
    Light_t current_lights[MAX_LIGHTS + 1];
    float current_lookat_coeffs[2][3]; // lookat_x, lookat_y
    uint8_t current_num_lights; // includes ambient light
    bool lights_changed;
    
    uint32_t geometry_mode;
    uintptr_t rdp_half_1;
    int16_t fog_mul, fog_offset;
    
    struct {
        // U0.16
        uint16_t s, t;
    } texture_scaling_factor;

    void *segments[NUM_SEGMENTS];
#if GFX_PSP_GE
    struct GfxCmdSnapshot segment_cmd[NUM_SEGMENTS];
#endif
    
    struct VertexColor loaded_vertices_2D[4];
    struct LoadedVertex loaded_vertices[MAX_VERTICES];
} rsp  __attribute__((aligned(16)));

static struct RDP {
    const uint8_t *palette;
#if GFX_PSP_GE
    uint32_t palette_key;
#endif
    struct {
        const uint8_t *addr;
        const OotPspShadowMask* shadow;
        uint8_t fmt;
        uint8_t siz;
        uint32_t width;
        uint8_t tile_number;
#if GFX_PSP_GE
        struct GfxCmdSnapshot image_cmd;
#endif
    } texture_to_load;
    struct {
        const uint8_t *addr;
        const OotPspShadowMask* shadow;
        uint32_t size_bytes;
        uint32_t source_size_bytes;
        uint32_t row_stride_bytes;
        uint8_t source_nibble_offset;
#if GFX_PSP_GE
        struct GfxCmdSnapshot image_cmd;
        struct GfxCmdSnapshot load_cmd;
#endif
    } loaded_texture[2];
    TextureTileState texture_tile[2];
    bool textures_changed[2];
    
    uint32_t other_mode_l, other_mode_h;
    uint32_t combine_mode;
    bool combine_color_mul_env;
    bool combine_color_mul_prim;
    bool combine_two_texture_blend;
    bool combine_two_texture_blend_uses_prim_lod;
    bool combine_two_texture_alpha_blend;
    bool combine_arrow_glow;
    bool combine_alpha_mul_env;
    bool combine_flame_texture_atlas;
    bool combine_texture_tint_uses_prim_lod;
    bool combine_texture_tint_uses_env_alpha;
    
    struct RGBA env_color, prim_color, fog_color, fill_color;
    uint8_t prim_lod_frac;
    uint16_t prim_depth;
    struct XYWidthHeight viewport, scissor;
    bool viewport_or_scissor_changed;
    void *z_buf_address;
    void *color_image_address;
} rdp  __attribute__((aligned(4)));
static const OotPspShadowMask* sPendingShadowMask;
static OotPspFogProjection sFogProjection = { 1.0f, 0.0f };

static struct RenderingState {
    struct XYWidthHeight viewport, scissor;
    struct ShaderProgram *shader_program;
    struct ColorCombiner *color_combiner;
    uint32_t color_combiner_id;
    bool color_combiner_valid;
    struct TextureHashmapNode *textures[2];
    bool depth_test;
    bool depth_mask;
    bool decal_mode;
    bool alpha_blend;
    bool texture_env_color_valid;
    uint32_t bound_texture_id;
    int8_t bound_texture_tile;
    struct RGBA texture_env_color;
    bool tri_pipeline_dirty;
    bool backend_state_dirty;
    struct TriPipelineState tri_pipeline;
} rendering_state __attribute__((aligned(16)));

struct GfxDimensions gfx_current_dimensions __attribute__((aligned(4)));

static inline TextureTileState* gfx_get_texture_tile(int tile) {
    return &rdp.texture_tile[tile != 0];
}

static inline bool gfx_texture_axis_needs_mirror(uint32_t cm, uint32_t mask, uint16_t low, uint16_t high) {
    if (!(cm & G_TX_MIRROR) || mask == G_TX_NOMASK) {
        return false;
    }

    /* RDP clamps before masking/mirroring. Epona's eye and hair tiles set
     * MIRROR | CLAMP with a mask covering the whole image, so coordinates
     * beyond that image must sample its edge, not a second mirrored eye. */
    const uint32_t span = ((uint16_t)(high - low) + 4U) >> G_TEXTURE_IMAGE_FRAC;
    return !(cm & G_TX_CLAMP) || span > (1U << mask);
}

static inline bool gfx_get_render_tile_slot(uint8_t tile, int* slot) {
    if (tile == G_TX_RENDERTILE) {
        *slot = 0;
        return true;
    }

    if (tile == 1) {
        *slot = 1;
        return true;
    }

    return false;
}

static bool dropped_frame;
static const struct RGBA white_color = {0xff, 0xff, 0xff, 0xff};
static OotPspHudAnchor sHudAnchor;
static bool sHudViewportFullscreen = true;
#if defined(TARGET_PSP)
extern bool gfx_scegu_uses_full_display(void);
static bool sFullDisplay;
#endif
static bool sStretchWorld;
static float sNdcAspectScale = 1.0f;
static float sWidescreenMarginPixels;
static float sHudAnchorOffsetPixels;
static float sHudAnchorOffsetNdc;
static float sUploadedProjection[4][4] __attribute__((aligned(16)));
static bool sUploadedProjectionValid;
/* Effective GE projection decoded back to N64 clip-space depth. */
static float sClipProjection[4][4] __attribute__((aligned(16)));

#if GFX_PSP_GE
static uint8_t sInvalidTextureBuf[256] __attribute__((aligned(16))) = { 0xff, 0xff, 0xff, 0xff };
static uint8_t sInvalidPaletteBuf[512] __attribute__((aligned(16))) = { 0xff, 0xff };
static struct GfxCmdSnapshot sCurrentCmd;
#define GFX_VALIDATED_DL_CURSOR_CACHE_SIZE 256
#define GFX_VALIDATED_READ_CACHE_SIZE 256
#define GFX_SEGMENT_ADDRESS_CACHE_SIZE 512
typedef struct GfxValidatedReadCacheEntry {
    uintptr_t addr;
    size_t size;
} GfxValidatedReadCacheEntry;
typedef struct GfxSegmentAddressCacheEntry {
    uintptr_t raw;
    uintptr_t rspBase;
    uintptr_t globalBase;
    void* resolved;
} GfxSegmentAddressCacheEntry;
static uintptr_t sValidatedDlCursorCache[GFX_VALIDATED_DL_CURSOR_CACHE_SIZE];
static GfxValidatedReadCacheEntry sValidatedReadCache[GFX_VALIDATED_READ_CACHE_SIZE];
static GfxSegmentAddressCacheEntry sSegmentAddressCache[GFX_SEGMENT_ADDRESS_CACHE_SIZE];
#if OOT_PSP_GFX_DIAGNOSTICS
#define GFX_CAPTURE_CMD(dst, src) ((dst) = (src))
#else
#define GFX_CAPTURE_CMD(dst, src) ((void)0)
#endif
extern u8 __bss_start[];

#if defined(TARGET_PC)
/* Every PC game pointer lies at or above 4 GiB (oot_pc_memory.c), so a
 * native pointer can never be mistaken for a segmented address. */
static inline bool gfx_addr_is_native(uintptr_t addr) {
    return addr >= OOT_PC_LOW_ADDRESS_LIMIT;
}

static inline bool gfx_native_range_contains(uintptr_t value, size_t size) {
    uintptr_t end;

    if (size == 0) {
        return false;
    }

    end = value + size;
    return (end >= value) && (value >= OOT_PC_LOW_ADDRESS_LIMIT);
}

static inline bool gfx_normalize_native_range(uintptr_t value, size_t size, uintptr_t* normalized) {
    if (!gfx_native_range_contains(value, size)) {
        return false;
    }
    *normalized = value;
    return true;
}

static inline bool gfx_normalize_native_addr(uintptr_t value, uintptr_t* normalized) {
    if (!gfx_addr_is_native(value)) {
        return false;
    }
    *normalized = value;
    return true;
}
#else
static inline bool gfx_addr_is_native(uintptr_t addr) {
    return (addr >= PSP_NATIVE_ADDR_START) && (addr < PSP_NATIVE_ADDR_END);
}

static inline bool gfx_native_range_contains(uintptr_t value, size_t size) {
    uintptr_t end;

    if (size == 0) {
        return false;
    }

    end = value + size;
    if (end < value) {
        return false;
    }

    return (value >= PSP_NATIVE_ADDR_START) && (end <= PSP_NATIVE_ADDR_END);
}

static inline uintptr_t gfx_bswap32(uintptr_t value) {
    uint32_t v = (uint32_t)value;

    return ((v & 0x000000FFU) << 24) | ((v & 0x0000FF00U) << 8) | ((v & 0x00FF0000U) >> 8) |
           ((v & 0xFF000000U) >> 24);
}

static inline bool gfx_normalize_native_range(uintptr_t value, size_t size, uintptr_t* normalized) {
    uintptr_t candidate;

    if (gfx_native_range_contains(value, size)) {
        *normalized = value;
        return true;
    }

    candidate = value & 0x0FFFFFFFU;
    if ((candidate != value) && gfx_native_range_contains(candidate, size)) {
        *normalized = candidate;
        return true;
    }

    if (value >= 0x00010000U) {
        candidate = gfx_bswap32(value);
        if (gfx_native_range_contains(candidate, size)) {
            *normalized = candidate;
            return true;
        }

        candidate &= 0x0FFFFFFFU;
        if (gfx_native_range_contains(candidate, size)) {
            *normalized = candidate;
            return true;
        }
    }

    return false;
}

static inline bool gfx_normalize_native_addr(uintptr_t value, uintptr_t* normalized) {
    uintptr_t candidate;

    if (gfx_addr_is_native(value)) {
        *normalized = value;
        return true;
    }

    candidate = value & 0x0FFFFFFFU;
    if ((candidate != value) && gfx_addr_is_native(candidate)) {
        *normalized = candidate;
        return true;
    }

    if (value >= 0x00010000U) {
        candidate = gfx_bswap32(value);
        if (gfx_addr_is_native(candidate)) {
            *normalized = candidate;
            return true;
        }

        candidate &= 0x0FFFFFFFU;
        if (gfx_addr_is_native(candidate)) {
            *normalized = candidate;
            return true;
        }
    }

    return false;
}

#endif

static bool gfx_range_contains(uintptr_t value, size_t size, uintptr_t rangeStart, uintptr_t rangeEnd) {
    uintptr_t end;

    if (size == 0) {
        return true;
    }

    end = value + size;
    if (end < value) {
        return false;
    }

    return (value >= rangeStart) && (end <= rangeEnd);
}

static bool gfx_is_graph_pool_range(uintptr_t value, size_t size) {
    for (size_t i = 0; i < ARRAY_COUNT(gGfxPools); i++) {
        uintptr_t poolStart = (uintptr_t)&gGfxPools[i];
        uintptr_t poolEnd = poolStart + sizeof(gGfxPools[i]);

        if (gfx_range_contains(value, size, poolStart, poolEnd)) {
            return true;
        }
    }

    return false;
}

#if defined(TARGET_PSP)
static bool gfx_is_static_prx_range(uintptr_t value, size_t size) {
    return gfx_range_contains(value, size, PSP_NATIVE_ADDR_START, (uintptr_t)__bss_start);
}
#endif

static bool gfx_is_valid_native_dl_range(uintptr_t value, size_t size) {
    if (!gfx_native_range_contains(value, size)) {
        return false;
    }

#if defined(TARGET_PC)
    return true;
#else

    if (gfx_is_static_prx_range(value, size)) {
        return true;
    }

    if (gfx_is_graph_pool_range(value, size)) {
        return true;
    }

    if (OotPsp_IsSystemHeapRange((const void*)value, size)) {
        return true;
    }

    return OotPsp_IsRuntimeByteRange((const void*)value, size);
#endif
}

static bool gfx_is_valid_native_read_range(uintptr_t value, size_t size) {
    /* Display lists, loaded objects and staging data share owned storage.
     * Byte layout and read validity do not depend on an asset registration. */
    return gfx_is_valid_native_dl_range(value, size);
}

static inline bool gfx_is_valid_native_read_range_cached(uintptr_t value, size_t size) {
    const size_t cacheIndex = ((value >> 4) ^ size) & (GFX_VALIDATED_READ_CACHE_SIZE - 1);

    if ((sValidatedReadCache[cacheIndex].addr == value) &&
        (sValidatedReadCache[cacheIndex].size == size)) {
        return true;
    }
    if (!gfx_is_valid_native_read_range(value, size)) {
        return false;
    }
    sValidatedReadCache[cacheIndex].addr = value;
    sValidatedReadCache[cacheIndex].size = size;
    return true;
}

static void gfx_log_bad_data_source(const char* context, const void* addr, size_t sizeBytes) {
    static s32 sBadDataSourceLogCount = 0;
    uintptr_t value = (uintptr_t)addr;
    uint8_t segment = value >> 24;
    const struct GfxCmdSnapshot emptyCmd = { 0 };
    const struct GfxCmdSnapshot* segmentCmd = &emptyCmd;

    if (segment < NUM_SEGMENTS) {
        segmentCmd = &rsp.segment_cmd[segment];
    }

    if (sBadDataSourceLogCount < 32) {
        printf("oot-psp gfx bad data source context=%s addr=%08lx size=%lu cur=%08lx/%08lx/%08lx "
               "seg=%u segbase=%08lx segcmd=%08lx/%08lx/%08lx "
               "seg1=%08lx seg2=%08lx seg3=%08lx seg4=%08lx seg6=%08lx seg8=%08lx seg9=%08lx sega=%08lx "
               "segc=%08lx segd=%08lx segacmd=%08lx/%08lx/%08lx\n",
               context, (unsigned long)value, (unsigned long)sizeBytes, (unsigned long)sCurrentCmd.addr,
               (unsigned long)sCurrentCmd.w0, (unsigned long)sCurrentCmd.w1, segment,
               (segment < NUM_SEGMENTS) ? (unsigned long)(uintptr_t)rsp.segments[segment] : 0,
               (unsigned long)segmentCmd->addr, (unsigned long)segmentCmd->w0, (unsigned long)segmentCmd->w1,
               (unsigned long)(uintptr_t)rsp.segments[1], (unsigned long)(uintptr_t)rsp.segments[2],
               (unsigned long)(uintptr_t)rsp.segments[3], (unsigned long)(uintptr_t)rsp.segments[4],
               (unsigned long)(uintptr_t)rsp.segments[6], (unsigned long)(uintptr_t)rsp.segments[8],
               (unsigned long)(uintptr_t)rsp.segments[9], (unsigned long)(uintptr_t)rsp.segments[10],
               (unsigned long)(uintptr_t)rsp.segments[12], (unsigned long)(uintptr_t)rsp.segments[13],
               (unsigned long)rsp.segment_cmd[10].addr, (unsigned long)rsp.segment_cmd[10].w0,
               (unsigned long)rsp.segment_cmd[10].w1);
    } else if (sBadDataSourceLogCount == 32) {
        printf("oot-psp gfx bad data source logs suppressed\n");
    }

    sBadDataSourceLogCount++;
}

static void gfx_log_bad_texture_source(int tile, const char* context, const uint8_t* addr, uint32_t sizeBytes) {
    static s32 sBadTextureSourceLogCount = 0;

    if (sBadTextureSourceLogCount < 16) {
        const struct GfxCmdSnapshot emptyCmd = { 0 };
        const struct GfxCmdSnapshot* imageCmd = &rdp.texture_to_load.image_cmd;
        const struct GfxCmdSnapshot* loadCmd = &emptyCmd;

        if (tile >= 0 && tile < 2) {
            imageCmd = &rdp.loaded_texture[tile].image_cmd;
            loadCmd = &rdp.loaded_texture[tile].load_cmd;
        }

        printf("oot-psp gfx bad texture source context=%s tile=%d addr=%08lx size=%lu cur=%08lx/%08lx/%08lx "
               "setimg=%08lx/%08lx/%08lx load=%08lx/%08lx/%08lx tex=%08lx fmt=%u siz=%u width=%lu "
               "loadslot=%u seg1=%08lx seg4=%08lx seg8=%08lx seg9=%08lx sega=%08lx segd=%08lx "
               "seg8cmd=%08lx/%08lx/%08lx seg9cmd=%08lx/%08lx/%08lx segacmd=%08lx/%08lx/%08lx\n",
               context, tile, (unsigned long)(uintptr_t)addr, (unsigned long)sizeBytes,
               (unsigned long)sCurrentCmd.addr, (unsigned long)sCurrentCmd.w0, (unsigned long)sCurrentCmd.w1,
               (unsigned long)imageCmd->addr, (unsigned long)imageCmd->w0, (unsigned long)imageCmd->w1,
               (unsigned long)loadCmd->addr, (unsigned long)loadCmd->w0, (unsigned long)loadCmd->w1,
               (unsigned long)(uintptr_t)rdp.texture_to_load.addr, rdp.texture_to_load.fmt, rdp.texture_to_load.siz,
               (unsigned long)rdp.texture_to_load.width, rdp.texture_to_load.tile_number,
               (unsigned long)(uintptr_t)rsp.segments[1], (unsigned long)(uintptr_t)rsp.segments[4],
               (unsigned long)(uintptr_t)rsp.segments[8], (unsigned long)(uintptr_t)rsp.segments[9],
               (unsigned long)(uintptr_t)rsp.segments[10], (unsigned long)(uintptr_t)rsp.segments[13],
               (unsigned long)rsp.segment_cmd[8].addr, (unsigned long)rsp.segment_cmd[8].w0,
               (unsigned long)rsp.segment_cmd[8].w1, (unsigned long)rsp.segment_cmd[9].addr,
               (unsigned long)rsp.segment_cmd[9].w0, (unsigned long)rsp.segment_cmd[9].w1,
               (unsigned long)rsp.segment_cmd[10].addr, (unsigned long)rsp.segment_cmd[10].w0,
               (unsigned long)rsp.segment_cmd[10].w1);
    } else if (sBadTextureSourceLogCount == 16) {
        printf("oot-psp gfx bad texture source logs suppressed\n");
    }

    sBadTextureSourceLogCount++;
}

static bool gfx_normalize_texture_source(const uint8_t** addr, uint32_t sizeBytes) {
    uintptr_t normalized;

    if (gfx_normalize_native_range((uintptr_t)*addr, sizeBytes, &normalized) &&
        gfx_is_valid_native_read_range(normalized, sizeBytes)) {
        *addr = (const uint8_t*)normalized;
        return true;
    }

    return false;
}

static uint32_t gfx_texture_palette_key(const uint8_t* addr, uint32_t sizeBytes) {
    uint32_t key;
    const uint8_t* bytes = addr;

    /* Normal-sky TLUTs combine two independently loaded 128-color assets in
     * one 256-color buffer. Query those halves before the full range: a failed
     * full-range query is negatively cached and would hide the two valid asset
     * serials from the narrower queries. This also avoids hashing 512 bytes on
     * every frame while keeping sky-palette DMA replacements visible. */
    if (sizeBytes == GFX_TLUT_SIZE_BYTES) {
        const uint32_t halfSize = sizeBytes / 2;
        const uint32_t firstSerial = OotPsp_GetExternalAssetRangeSerial(addr, halfSize);
        const uint32_t secondSerial = OotPsp_GetExternalAssetRangeSerial(addr + halfSize, halfSize);

        if ((firstSerial != 0) && (secondSerial != 0)) {
            key = 2166136261U;
            key = (key ^ firstSerial) * 16777619U;
            key = (key ^ secondSerial) * 16777619U;
            return key != 0 ? key : 1;
        }
    }

    key = OotPsp_GetExternalAssetRangeSerial(addr, sizeBytes);
    if (key != 0) {
        return key;
    }

    /* Runtime palettes have no asset serial. Hash their contents so in-place
     * changes still invalidate the converted CI texture. */
    if (!gfx_normalize_texture_source(&bytes, sizeBytes)) {
        return 0;
    }

    key = 2166136261U;
    for (uint32_t i = 0; i < sizeBytes; i++) {
        key = (key ^ bytes[i]) * 16777619U;
    }

    return key != 0 ? key : 1;
}

static bool gfx_texture_load_slot(const char* context, int* slot) {
    if (rdp.texture_to_load.tile_number < 2) {
        *slot = rdp.texture_to_load.tile_number;
        return true;
    }

    gfx_log_bad_texture_source(rdp.texture_to_load.tile_number, context, rdp.texture_to_load.addr, 1);
    return false;
}

static void gfx_set_invalid_loaded_texture(int tile) {
    rdp.loaded_texture[tile].shadow = NULL;
    rdp.loaded_texture[tile].addr = sInvalidTextureBuf;
    rdp.loaded_texture[tile].size_bytes = 8;
    rdp.loaded_texture[tile].source_size_bytes = 8;
    rdp.loaded_texture[tile].row_stride_bytes = 2;
    rdp.loaded_texture[tile].source_nibble_offset = 0;
}

static void gfx_set_invalid_texture_tile(int tile) {
    TextureTileState* tileState = gfx_get_texture_tile(tile);

    tileState->uls = 0;
    tileState->ult = 0;
    tileState->lrs = 0;
    tileState->lrt = 0;
    tileState->shifts = G_TX_NOLOD;
    tileState->shiftt = G_TX_NOLOD;
    tileState->line_size_bytes = 2;
}

static void gfx_validate_palette_source(const char* context) {
    if (gfx_normalize_texture_source(&rdp.palette, sizeof(sInvalidPaletteBuf))) {
        return;
    }

    gfx_log_bad_texture_source(-1, context, rdp.palette, sizeof(sInvalidPaletteBuf));
    rdp.palette = sInvalidPaletteBuf;
}

static uint32_t gfx_loaded_texture_source_size(int tile) {
    return rdp.loaded_texture[tile].source_size_bytes != 0 ? rdp.loaded_texture[tile].source_size_bytes
                                                           : rdp.loaded_texture[tile].size_bytes;
}

static bool gfx_validate_texture_source(int tile, const char* context) {
    const uint8_t* addr = rdp.loaded_texture[tile].addr;
    uint32_t sizeBytes = gfx_loaded_texture_source_size(tile);

    if (gfx_normalize_texture_source(&addr, sizeBytes)) {
        rdp.loaded_texture[tile].addr = addr;
        return true;
    }

    gfx_log_bad_texture_source(tile, context, addr, sizeBytes);
    gfx_set_invalid_loaded_texture(tile);
    gfx_set_invalid_texture_tile(tile);
    return false;
}
#endif

static uint32_t gfx_texture_source_span_size(int tile) {
#if GFX_PSP_GE
    return gfx_loaded_texture_source_size(tile);
#else
    return rdp.loaded_texture[tile].source_size_bytes != 0 ? rdp.loaded_texture[tile].source_size_bytes
                                                           : rdp.loaded_texture[tile].size_bytes;
#endif
}

/* Texture/TLUT inputs are canonical bytes before reaching the renderer. */
static inline uint8_t gfx_read_texture_source_u8(const uint8_t* addr, uint32_t offset) {
    return addr[offset];
}

static inline uint16_t gfx_read_texture_source_be16(const uint8_t* addr, uint32_t offset) {
    return ((uint16_t)addr[offset] << 8) | addr[offset + 1];
}

#if GFX_PSP_GE
typedef struct psp_fast_t {
  float u,v;
  struct RGBA color;
  float normal[3];
  float x,y,z;
} psp_fast_t;
typedef char psp_fast_t_size_check[(sizeof(psp_fast_t) == 36) ? 1 : -1];
typedef struct psp_uv_t {
  float u,v;
  uint8_t alpha;
} psp_uv_t;
typedef struct psp_fog_color_t {
  struct RGBA color;
  float x,y,z;
} psp_fog_color_t;
typedef struct psp_fog_textured_t {
  float u,v;
  struct RGBA color;
  float x,y,z;
} psp_fog_textured_t;
typedef union psp_fog_buffer_t {
  psp_fog_color_t color[MAX_BUFFERED * 3];
  psp_fog_textured_t textured[MAX_BUFFERED * 3];
} psp_fog_buffer_t;
typedef char psp_fog_color_t_size_check[(sizeof(psp_fog_color_t) == 16) ? 1 : -1];
typedef char psp_fog_textured_t_size_check[(sizeof(psp_fog_textured_t) == 24) ? 1 : -1];
/* The current 3D batch is written directly into the GE vertex arena: buf_vbo
 * points at an open arena reservation from the first emitted polygon until
 * gfx_flush draws it. There is no staging copy. */
#define GFX_BATCH_VERTEX_CAPACITY (MAX_BUFFERED * 3)
static psp_fast_t* buf_vbo;
extern void* gfx_scegu_reserve_batch_vertices(size_t maxBytes);
extern void gfx_scegu_draw_batch_triangles(const void* vertices, size_t bytes, size_t numTris);
extern void* gfx_scegu_copy_batch_vertices(const void* vertices, size_t bytes);
extern void gfx_scegu_draw_copied_triangles(const void* vertices, size_t numTris);
static psp_uv_t buf_vbo_tex1[MAX_BUFFERED * 3] __attribute__((aligned(32)));
static psp_fog_buffer_t buf_vbo_fog __attribute__((aligned(32)));
static uint8_t buf_vbo_fog_tex1_alpha[MAX_BUFFERED * 3] __attribute__((aligned(32)));
static inline __attribute__((always_inline)) void gfx_two_texture_blend_pass_alphas(
    uint8_t surfaceAlpha, uint8_t mixAlpha, bool blendTextureAlpha,
    bool uncompensatedTextureAlpha, uint8_t* baseAlpha, uint8_t* overlayAlpha);
#else
static float buf_vbo[MAX_BUFFERED * (26 * 3)] // 3 vertices in a triangle and 26 floats per vtx
#endif

#if GFX_PSP_GE && defined(OOTDEBUG)
static uint32_t sPerformanceCommandCount;
static uint32_t sPerformanceInputTriangleCount;
static uint32_t sPerformanceOutputTriangleCount;
static uint32_t sPerformanceFlushCount;
static uint32_t sPerformanceDrawCallCount;
static uint32_t sPerformanceOpaqueDrawCallCount;
static uint32_t sPerformanceOpaqueTriangleCount;
static uint32_t sPerformanceTranslucentDrawCallCount;
static uint32_t sPerformanceTranslucentTriangleCount;
static uint32_t sPerformanceMaxBatchTriangles;
static uint32_t sPerformanceTextureUploadCount;
#endif
static size_t buf_vbo_len;
static size_t buf_num_vert;
static size_t buf_vbo_num_tris;
#if GFX_PSP_GE
static bool sBatchHasVisibleFog;
static unsigned int sBatchDepthBias;
#endif
/* One immutable snapshot per live RSP slot, plus one spare. Queued batches
 * own a copy, so snapshots can be reused without modifying queued GE work. */
static struct GfxPspLighting sLightingStates[MAX_VERTICES + 2];
static struct GfxPspLighting sBatchLighting;
static bool sBatchUsesLighting;
static uint32_t sBatchLightingId;
static bool sLightingStateDirty = true;
static uint32_t sCurrentLighting;

static struct GfxWindowManagerAPI *gfx_wapi;
static struct GfxRenderingAPI *gfx_rapi;
#if OOT_PSP_ME_RENDER
static struct GfxRenderingAPI* sOriginalApi;
static struct GfxRenderingAPI sLocalApi;

void gfx_bind_me_api(uintptr_t local, uintptr_t code, uintptr_t size) {
    if (local) {
        sOriginalApi = gfx_rapi;
        /* The PSP rendering API is a table of 32-bit function pointers. */
        uintptr_t addresses[sizeof(sLocalApi) / sizeof(uintptr_t)];
        memcpy(addresses, gfx_rapi, sizeof(addresses));
        for (unsigned i = 0; i < sizeof(addresses) / sizeof(*addresses); i++) {
            uintptr_t offset = addresses[i] - code;
            if (offset < size) addresses[i] = local + offset;
        }
        memcpy(&sLocalApi, addresses, sizeof(addresses));
        gfx_rapi = &sLocalApi;
    } else if (sOriginalApi) {
        gfx_rapi = sOriginalApi;
        sOriginalApi = NULL;
    }
}
#endif

#if GFX_PSP_GE
static uint8_t psp_texture_stage_buf[256 * 256 * 4] __attribute__((aligned(16)));

/* gEffFire combines a static I8 silhouette with a vertically scrolling I4 noise texture. The GU has one texture
 * unit, so bake representative scroll phases once and select the matching atlas cell with texture coordinates. */
#define GFX_FLAME_ATLAS_FRAME_WIDTH 32
#define GFX_FLAME_ATLAS_FRAME_HEIGHT 64
#define GFX_FLAME_ATLAS_COLUMNS 8
#define GFX_FLAME_ATLAS_ROWS 4
#define GFX_FLAME_ATLAS_PHASE_STEP 4
#define GFX_FLAME_ATLAS_WIDTH (GFX_FLAME_ATLAS_FRAME_WIDTH * GFX_FLAME_ATLAS_COLUMNS)
#define GFX_FLAME_ATLAS_HEIGHT (GFX_FLAME_ATLAS_FRAME_HEIGHT * GFX_FLAME_ATLAS_ROWS)
#define GFX_FLAME_ATLAS_SIZE (GFX_FLAME_ATLAS_WIDTH * GFX_FLAME_ATLAS_HEIGHT)
#define GFX_FLAME_ATLAS_CACHE_SIZE 4

typedef struct __attribute__((aligned(16))) FlameAtlasCacheEntry {
    uint8_t pixels[GFX_FLAME_ATLAS_SIZE];
    uint32_t textureId;
    const uint8_t* texture0Addr;
    const uint8_t* texture1Addr;
    uint32_t lastUsed;
    uint8_t primLodFrac;
    bool pixelsValid;
    bool textureValid;
} FlameAtlasCacheEntry;

static FlameAtlasCacheEntry sFlameAtlasCache[GFX_FLAME_ATLAS_CACHE_SIZE] __attribute__((aligned(16)));
static FlameAtlasCacheEntry* sPreparedFlameAtlas;
static uint32_t sFlameAtlasUseClock;

static inline uint32_t gfx_next_power_of_two(uint32_t value) {
    if (value <= 1) {
        return 1;
    }

    return 1U << (32 - __builtin_clz(value - 1));
}

static inline bool gfx_is_power_of_two(uint32_t value) {
    return value != 0 && (value & (value - 1)) == 0;
}

static inline size_t gfx_gu_texture_bytes_per_pixel(unsigned int type) {
    if (type == GU_PSM_T8) {
        return 1;
    }

    if ((type == GU_PSM_5551) || (type == GU_PSM_4444)) {
        return 2;
    }

    return 4;
}

static inline void gfx_copy_psp_mirrored_row(uint8_t *dst, const uint8_t *src, uint32_t width,
                                             size_t bytes_per_pixel) {
    src += (size_t)width * bytes_per_pixel;

    switch (bytes_per_pixel) {
        case 1:
            while (width-- != 0) {
                *dst++ = *--src;
            }
            break;

        case 2:
            while (width-- != 0) {
                src -= 2;
                dst[0] = src[0];
                dst[1] = src[1];
                dst += 2;
            }
            break;

        default:
            while (width-- != 0) {
                src -= 4;
                dst[0] = src[0];
                dst[1] = src[1];
                dst[2] = src[2];
                dst[3] = src[3];
                dst += 4;
            }
            break;
    }
}

static inline void gfx_copy_psp_texture_texel(uint8_t *dst, const uint8_t *src, size_t bytes_per_pixel) {
    switch (bytes_per_pixel) {
        case 1:
            dst[0] = src[0];
            break;

        case 2:
            dst[0] = src[0];
            dst[1] = src[1];
            break;

        default:
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
            dst[3] = src[3];
            break;
    }
}

static void gfx_fill_psp_texture_horizontal_padding(uint8_t *row, uint32_t content_x, uint32_t content_width,
                                                    uint32_t upload_width, size_t bytes_per_pixel) {
    if (content_width == 0) {
        return;
    }

    if (content_x != 0) {
        const uint8_t *edge = row + (size_t)content_x * bytes_per_pixel;
        uint8_t *dst = row;

        for (uint32_t x = 0; x < content_x; x++) {
            gfx_copy_psp_texture_texel(dst, edge, bytes_per_pixel);
            dst += bytes_per_pixel;
        }
    }

    uint32_t content_right = content_x + content_width;

    if (content_right < upload_width) {
        const uint8_t *edge = row + (size_t)(content_right - 1) * bytes_per_pixel;
        uint8_t *dst = row + (size_t)content_right * bytes_per_pixel;

        for (uint32_t x = content_right; x < upload_width; x++) {
            gfx_copy_psp_texture_texel(dst, edge, bytes_per_pixel);
            dst += bytes_per_pixel;
        }
    }
}

static void gfx_fill_psp_texture_vertical_padding(uint32_t content_y, uint32_t content_height,
                                                  uint32_t upload_height, size_t row_bytes) {
    if (content_height == 0) {
        return;
    }

    if (content_y != 0) {
        const uint8_t *edge_row = psp_texture_stage_buf + (size_t)content_y * row_bytes;

        for (uint32_t y = 0; y < content_y; y++) {
            OotPsp_MemcpyVfpu(psp_texture_stage_buf + (size_t)y * row_bytes, edge_row, row_bytes);
        }
    }

    uint32_t content_bottom = content_y + content_height;

    if (content_bottom < upload_height) {
        const uint8_t *edge_row = psp_texture_stage_buf + (size_t)(content_bottom - 1) * row_bytes;

        for (uint32_t y = content_bottom; y < upload_height; y++) {
            OotPsp_MemcpyVfpu(psp_texture_stage_buf + (size_t)y * row_bytes, edge_row, row_bytes);
        }
    }
}

static const uint8_t *gfx_prepare_psp_texture_for_upload(const uint8_t *src, uint32_t width, uint32_t height, unsigned int type, bool mirror_s, bool mirror_t, uint32_t *upload_width, uint32_t *upload_height, bool *applied_mirror_s, bool *applied_mirror_t) {
    const size_t bytes_per_pixel = gfx_gu_texture_bytes_per_pixel(type);
    const uint32_t pot_width = gfx_next_power_of_two(width);
    const uint32_t pot_height = gfx_next_power_of_two(height);
    bool use_mirror_s = mirror_s;
    bool use_mirror_t = mirror_t;
    uint32_t source_x_offset;
    uint32_t source_y_offset;

    *upload_width = pot_width * (use_mirror_s ? 2 : 1);
    *upload_height = pot_height * (use_mirror_t ? 2 : 1);

    if (!use_mirror_s && !use_mirror_t && pot_width == width && pot_height == height) {
        return src;
    }

    if ((size_t)(*upload_width) * (*upload_height) * bytes_per_pixel > sizeof(psp_texture_stage_buf)) {
        use_mirror_s = false;
        use_mirror_t = false;
        *upload_width = pot_width;
        *upload_height = pot_height;
    }

    if ((size_t)(*upload_width) * (*upload_height) * bytes_per_pixel > sizeof(psp_texture_stage_buf)) {
        *upload_width = width;
        *upload_height = height;
        *applied_mirror_s = false;
        *applied_mirror_t = false;
        return src;
    }

    *applied_mirror_s = use_mirror_s;
    *applied_mirror_t = use_mirror_t;

    source_x_offset = 0;
    source_y_offset = 0;

    const size_t src_row_bytes = (size_t)width * bytes_per_pixel;
    const size_t dst_row_bytes = (size_t)(*upload_width) * bytes_per_pixel;
    const uint32_t base_width = pot_width;
    const uint32_t base_height = pot_height;

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t *src_row = src + (size_t)y * src_row_bytes;
        uint8_t *dst_base = psp_texture_stage_buf + (size_t)(source_y_offset + y) * dst_row_bytes;
        uint8_t *dst_row = dst_base + (size_t)source_x_offset * bytes_per_pixel;

        OotPsp_MemcpyVfpu(dst_row, src_row, src_row_bytes);
        gfx_fill_psp_texture_horizontal_padding(dst_base, 0, width, base_width, bytes_per_pixel);

        if (use_mirror_s) {
            gfx_copy_psp_mirrored_row(dst_base + (size_t)pot_width * bytes_per_pixel,
                                      dst_base, pot_width, bytes_per_pixel);
        }
    }

    gfx_fill_psp_texture_vertical_padding(0, height, base_height, dst_row_bytes);

    if (use_mirror_t) {
        for (uint32_t y = 0; y < pot_height; y++) {
            OotPsp_MemcpyVfpu(psp_texture_stage_buf + (size_t)(2 * pot_height - 1 - y) * dst_row_bytes,
                              psp_texture_stage_buf + (size_t)y * dst_row_bytes,
                              dst_row_bytes);
        }
    }

    return psp_texture_stage_buf;
}

static void gfx_upload_texture_slow(int tile, const uint8_t *buf, uint32_t width, uint32_t height, unsigned int type,
                                    bool mirror_s, bool mirror_t) {
    uint32_t upload_width = width;
    uint32_t upload_height = height;
    bool applied_mirror_s = false;
    bool applied_mirror_t = false;
    const uint8_t *upload_buf = gfx_prepare_psp_texture_for_upload(buf, width, height, type, mirror_s, mirror_t, &upload_width, &upload_height, &applied_mirror_s, &applied_mirror_t);

    rendering_state.textures[tile]->mirror_s = applied_mirror_s;
    rendering_state.textures[tile]->mirror_t = applied_mirror_t;
    rendering_state.textures[tile]->upload_width = upload_width;
    rendering_state.textures[tile]->upload_height = upload_height;

    gfx_rapi->upload_texture(upload_buf, upload_width, upload_height, type);
}

static inline __attribute__((always_inline)) void gfx_upload_texture(int tile, const uint8_t *buf, uint32_t width,
                                                                     uint32_t height, unsigned int type) {
    const TextureTileState* tileState = gfx_get_texture_tile(tile);
    const bool mirror_s = gfx_texture_axis_needs_mirror(tileState->cms, tileState->masks, tileState->uls, tileState->lrs);
    const bool mirror_t = gfx_texture_axis_needs_mirror(tileState->cmt, tileState->maskt, tileState->ult, tileState->lrt);

#if GFX_PSP_GE && defined(OOTDEBUG)
    sPerformanceTextureUploadCount++;
#endif

    if (__builtin_expect(!mirror_s && !mirror_t && gfx_is_power_of_two(width) && gfx_is_power_of_two(height), 1)) {
        rendering_state.textures[tile]->mirror_s = false;
        rendering_state.textures[tile]->mirror_t = false;
        rendering_state.textures[tile]->upload_width = width;
        rendering_state.textures[tile]->upload_height = height;
        gfx_rapi->upload_texture(buf, width, height, type);
        return;
    }

    gfx_upload_texture_slow(tile, buf, width, height, type, mirror_s, mirror_t);
}
#else
static inline void gfx_upload_texture(int tile, const uint8_t *buf, uint32_t width, uint32_t height,
                                      unsigned int type) {
    _UNUSED(tile);
    gfx_rapi->upload_texture(buf, width, height, type);
}
#endif

#if defined(TARGET_PSP)
#include <pspthreadman.h>
__attribute__((unused))
static unsigned long get_time(void) {
    return sceKernelGetSystemTimeWide();
}
#else
#include <time.h>
__attribute__((unused))
static unsigned long get_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
#endif


//******************* Clipping things

// Bits for clipping
// +-+-+-
// xxyyzz
#define Z_NEG  (0x01)
#define Z_POS  (0x02)
#define Y_NEG  (0x04)
#define Y_POS  (0x08)
#define X_NEG  (0x10)
#define X_POS  (0x20)

// Test all but Z_NEG (for No Near Plane microcodes)
#define CLIP_TEST_FLAGS ( X_POS | X_NEG | Y_POS | Y_NEG | Z_POS | Z_NEG)
//#define CLIP_TEST_FLAGS ( Z_POS | Z_NEG ) /* Faster but worse */

static inline float vec3_dot(const float *lhs, const float *rhs){
    return (lhs[0]*rhs[0]) + (lhs[1]*rhs[1]) + (lhs[2]*rhs[2]);
}

static inline float vec4_dot(const float *lhs, const float *rhs){
#if defined(TARGET_PSP)
    float out;

    __asm__ volatile(
        ".set push\n"
        ".set noreorder\n"
        "lv.q C000, 0(%[lhs])\n"
        "lv.q C010, 0(%[rhs])\n"
        "vdot.q S020, C000, C010\n"
        "sv.s S020, 0(%[out])\n"
        ".set pop\n"
        :
        : [lhs] "r"(lhs), [rhs] "r"(rhs), [out] "r"(&out)
        : "memory");

    return out;
#else
    return (lhs[0]*rhs[0]) + (lhs[1]*rhs[1]) + (lhs[2]*rhs[2])+ (lhs[3]*rhs[3]);
#endif
}

void gfx_clip_interpolate_vert(struct LoadedVertex* out, const struct  LoadedVertex* lhs, const struct LoadedVertex* rhs, const float factor )
{
    // modelview-space position emitted to the PSP for projection
    out->x = lhs->x + (rhs->x - lhs->x) * factor;
    out->y = lhs->y + (rhs->y - lhs->y) * factor;
    out->z = lhs->z + (rhs->z - lhs->z) * factor;
    // projected w retained for combiner LOD behavior
    out->w = lhs->w + (rhs->w - lhs->w) * factor;
    // clip-space position used by the frustum clipper
    out->_x = lhs->_x + (rhs->_x - lhs->_x) * factor;
    out->_y = lhs->_y + (rhs->_y - lhs->_y) * factor;
    out->_z = lhs->_z + (rhs->_z - lhs->_z) * factor;
    out->_w = lhs->_w + (rhs->_w - lhs->_w) * factor;
    // color
    out->color.r = lhs->color.r + (rhs->color.r - lhs->color.r) * factor;
    out->color.g = lhs->color.g + (rhs->color.g - lhs->color.g) * factor;
    out->color.b = lhs->color.b + (rhs->color.b - lhs->color.b) * factor;
    out->color.a = lhs->color.a + (rhs->color.a - lhs->color.a) * factor;
    out->fog_alpha = lhs->fog_alpha + (rhs->fog_alpha - lhs->fog_alpha) * factor;
    // texture
    out->u = lhs->u + (rhs->u - lhs->u) * factor;
    out->v = lhs->v + (rhs->v - lhs->v) * factor;
    for (int i = 0; i < 3; i++) {
        out->normal[i] = lhs->normal[i] + (rhs->normal[i] - lhs->normal[i]) * factor;
    }
    out->lighting = lhs->lighting;
}

//*****************************************************************************
//
//	The following clipping code was taken from The Irrlicht Engine.
//	See http://irrlicht.sourceforge.net/ for more information.
//	Copyright (C) 2002-2006 Nikolaus Gebhardt/Alten Thomas
//
//*****************************************************************************
static const float NDCPlane[6][4] __attribute__((aligned(16))) =
{
	{  0.f,  0.f, -1.f, -1.f },	// near: z >= -w
	{  1.f,  0.f,  0.f, -1.f },	// left
	{ -1.f,  0.f,  0.f, -1.f },	// right
	{  0.f,  1.f,  0.f, -1.f },	// bottom
	{  0.f, -1.f,  0.f, -1.f },	// top
	{  0.f,  0.f,  1.f, -1.f }	// far: z <= w
};

static uint32_t clipToHyperPlane( struct LoadedVertex *dest, const struct LoadedVertex *source, uint32_t inCount, const float plane[4] )
{
#if GFX_PSP_GE
	if (inCount == 0) {
		return 0;
	}

#if defined(TARGET_PSP)
	if (OotPspMeRender_OnMe()) {
		return gfx_clip_to_hyperplane_scalar(dest, source, plane, inCount);
	}
	return gfx_clip_to_hyperplane_vfpu(dest, source, plane, inCount);
#else
	return gfx_clip_to_hyperplane_scalar(dest, source, plane, inCount);
#endif
#else
	uint32_t outCount;
	struct LoadedVertex *out;

	const struct LoadedVertex *a;
	const struct LoadedVertex *b;

	float aDotPlane;
	float bDotPlane;

	out = dest;
	outCount = 0;
	b = source;
	bDotPlane = vec4_dot(&b->_x, plane);
    size_t i;

#define EPSILON 0.00000001
	for(i = 1; i < inCount + 1; ++i)
	{
		a = &source[i%inCount];
		aDotPlane = vec4_dot(&a->_x, plane);

		// current point inside
		if ( aDotPlane <= EPSILON )
		{
			// last point outside
			if ( bDotPlane > EPSILON )
			{
				// intersect line segment with plane
                const float dot_projected = bDotPlane - aDotPlane;
				gfx_clip_interpolate_vert(out, b, a, bDotPlane / dot_projected );
				out += 1;
				outCount += 1;
			}
			// copy current to out
			*out = *a;
			b = out;

			out += 1;
			outCount += 1;
		}
		else
		{
			// current point outside

			if ( bDotPlane <= EPSILON )
			{
				// previous was inside
				// intersect line segment with plane
                const float dot_projected = bDotPlane - aDotPlane;
				gfx_clip_interpolate_vert(out, b, a, bDotPlane / dot_projected );

				out += 1;
				outCount += 1;
			}
			b = a;
		}

        bDotPlane = aDotPlane;
	}

	return outCount;
#endif
}

static uint32_t clip_to_frustum(struct LoadedVertex* v0, struct LoadedVertex* v1, uint32_t vIn,
                                uint32_t clipFlags, struct LoadedVertex** clippedVertices)
{
    struct LoadedVertex* source = v0;
    struct LoadedVertex* dest = v1;
    struct LoadedVertex* swap;
    uint32_t vOut = vIn;

    /* A convex polygon whose vertices are all inside a plane remains inside
     * it while clipping against another plane. Only visit planes rejected by
     * at least one of the original triangle's vertices. */
#define CLIP_TO_PLANE_IF_NEEDED(flag, plane)                        \
    do {                                                           \
        if (clipFlags & (flag)) {                                  \
            vOut = clipToHyperPlane(dest, source, vOut, (plane));  \
            swap = source;                                         \
            source = dest;                                         \
            dest = swap;                                           \
            if (vOut == 0) {                                       \
                goto clippingComplete;                             \
            }                                                      \
        }                                                          \
    } while (0)

    CLIP_TO_PLANE_IF_NEEDED(X_POS, NDCPlane[2]); // right
    CLIP_TO_PLANE_IF_NEEDED(X_NEG, NDCPlane[1]); // left
    CLIP_TO_PLANE_IF_NEEDED(Y_POS, NDCPlane[4]); // top
    CLIP_TO_PLANE_IF_NEEDED(Y_NEG, NDCPlane[3]); // bottom
    CLIP_TO_PLANE_IF_NEEDED(Z_POS, NDCPlane[0]); // near
    CLIP_TO_PLANE_IF_NEEDED(Z_NEG, NDCPlane[5]); // far

clippingComplete:
#undef CLIP_TO_PLANE_IF_NEEDED
    *clippedVertices = source;
    return vOut;
}

static struct LoadedVertex temp_a[12];
static struct LoadedVertex temp_b[12];
/* The display-list renderer is single-threaded and the clipper already uses
 * the static temp_a/temp_b pair. Keep retessellation scratch beside it so the
 * common, unclipped triangle path does not reserve over 1 KiB of stack. */
static struct LoadedVertex sClippedVertices[21] __attribute__((aligned(16)));
static struct LoadedVertex* sClippedVertexPtrs[21];

void gfx_clip_single_vert(struct LoadedVertex* p_p_vertices, size_t* p_num_vertices,
                          struct LoadedVertex* v_arr[3], uint32_t clipFlags)
{
	//
	//	At this point all vertices are lit/projected and have both transformed and projected
	//	vertex positions. For the best results we clip against the projected vertex positions,
	//	but use the resulting intersections to interpolate the transformed positions. 
	//	The clipping is more efficient in normalised device coordinates, but rendering these
	//	directly prevents the PSP performing perspective correction. We could invert the projection
	//	matrix and use this to back-project the clip planes into world coordinates, but this
	//	suffers from various precision issues. Carrying around both sets of coordinates gives
	//	us the best of both worlds :)
	//
    size_t clipped_vertices_num = 0;

    temp_a[ 0 ] = *v_arr[ 0 ];
    temp_a[ 1 ] = *v_arr[ 1 ];
    temp_a[ 2 ] = *v_arr[ 2 ];

    struct LoadedVertex* clippedPolygon;
    uint32_t out = clip_to_frustum(temp_a, temp_b, 3, clipFlags, &clippedPolygon);
    if( out < 3 ){
        *p_num_vertices = 0;
        return;
    }

    // Retesselate
    for( uint32_t j = 0; j <= out - 3; ++j )
    {            
        p_p_vertices[clipped_vertices_num++] = clippedPolygon[0];
        p_p_vertices[clipped_vertices_num++] = clippedPolygon[j + 1];
        p_p_vertices[clipped_vertices_num++] = clippedPolygon[j + 2];
    }

	*p_num_vertices = clipped_vertices_num;
}

//******************* End Clipping things

static void gfx_flush(void) {
    if (buf_vbo_len > 0) {
        OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_FLUSH);
        //int num = buf_vbo_num_tris;
        //unsigned long t0 = get_time();
#if GFX_PSP_GE
        const bool twoTextureBlend = rendering_state.tri_pipeline.two_texture_blend &&
                                     rendering_state.textures[0] != NULL && rendering_state.textures[1] != NULL;
        // A zero-alpha fog pass changes neither color nor depth. Avoid its
        // vertex upload, state switches, and draw when the whole batch is clear.
        const bool useFog = rendering_state.tri_pipeline.use_fog && sBatchHasVisibleFog;
        const bool fogUsesTextureAlpha = rendering_state.tri_pipeline.fog_uses_texture_alpha;
        const bool twoTextureAlphaFog =
            useFog && twoTextureBlend && rendering_state.tri_pipeline.two_texture_alpha_blend;

        /* The cache may refresh an animated palette in place on a later
         * frame. Record the allocations consumed by this GU list so a second
         * palette value in the same frame gets a separate allocation instead
         * of changing pixels underneath an already queued draw. */
        if (rendering_state.tri_pipeline.use_texture && !rendering_state.tri_pipeline.flame_texture_atlas) {
            if (twoTextureBlend) {
                rendering_state.textures[0]->last_used_frame = sTextureCacheFrameSerial;
                rendering_state.textures[1]->last_used_frame = sTextureCacheFrameSerial;
            } else {
                int activeTexture = rendering_state.tri_pipeline.comb->active_texture;

                if (activeTexture < 0) {
                    activeTexture = rendering_state.tri_pipeline.used_textures[0] ? 0 : 1;
                }
                if (rendering_state.textures[activeTexture] != NULL) {
                    rendering_state.textures[activeTexture]->last_used_frame = sTextureCacheFrameSerial;
                }
            }
        }

#if defined(OOTDEBUG)
        sPerformanceFlushCount++;
        sPerformanceDrawCallCount += (twoTextureBlend ? 2 : 1) + (useFog ? (twoTextureAlphaFog ? 2 : 1) : 0);
        if (rendering_state.alpha_blend || twoTextureBlend) {
            sPerformanceTranslucentDrawCallCount += twoTextureBlend ? 2 : 1;
            sPerformanceTranslucentTriangleCount += buf_vbo_num_tris * (twoTextureBlend ? 2 : 1);
        } else {
            sPerformanceOpaqueDrawCallCount++;
            sPerformanceOpaqueTriangleCount += buf_vbo_num_tris;
        }
        if (buf_vbo_num_tris > sPerformanceMaxBatchTriangles) {
            sPerformanceMaxBatchTriangles = buf_vbo_num_tris;
        }
#endif

        if (twoTextureBlend) {
            gfx_rapi->set_use_alpha(true);
        }
#endif
        gfx_rapi->set_depth_bias(sBatchDepthBias);
        gfx_scegu_set_lighting(sBatchUsesLighting ? &sBatchLighting : NULL);
#if GFX_PSP_GE
        gfx_scegu_draw_batch_triangles(buf_vbo, buf_vbo_len, buf_vbo_num_tris);
        if (twoTextureBlend) {
            /* The base pass is queued from the arena batch itself, so the
             * overlay pass edits a separate copy. */
            psp_fast_t* overlay = gfx_scegu_copy_batch_vertices(buf_vbo, buf_vbo_len);

            for (size_t i = 0; i < buf_num_vert; i++) {
                overlay[i].u = buf_vbo_tex1[i].u;
                overlay[i].v = buf_vbo_tex1[i].v;
                overlay[i].color.a = buf_vbo_tex1[i].alpha;
            }

            /*
             * The GU has one texture unit. Emulate the RGB part of:
             *   (TEXEL1 - TEXEL0) * mix + TEXEL0
             * with two alpha-blended passes. The per-pass alpha values retain
             * the surface opacity while mix comes from ENV_ALPHA or the
             * programmed LOD fraction.
             */
            gfx_rapi->select_texture(1, rendering_state.textures[1]->texture_id);
            gfx_scegu_draw_copied_triangles(overlay, buf_vbo_num_tris);
            gfx_rapi->set_use_alpha(rendering_state.alpha_blend);
            gfx_rapi->select_texture(0, rendering_state.textures[0]->texture_id);
            rendering_state.bound_texture_id = rendering_state.textures[0]->texture_id;
            rendering_state.bound_texture_tile = 0;
        }
        if (useFog) {
#if defined(OOTDEBUG)
            sPerformanceTranslucentDrawCallCount += twoTextureAlphaFog ? 2 : 1;
            sPerformanceTranslucentTriangleCount += buf_vbo_num_tris * (twoTextureAlphaFog ? 2 : 1);
#endif
            float* fogBuffer = fogUsesTextureAlpha ? (float*)buf_vbo_fog.textured
                                                   : (float*)buf_vbo_fog.color;
            const size_t fogBufferLen =
                (fogUsesTextureAlpha ? sizeof(psp_fog_textured_t) : sizeof(psp_fog_color_t)) *
                buf_num_vert;

            if (twoTextureAlphaFog) {
                gfx_rapi->draw_fog_triangles(fogBuffer, fogBufferLen, buf_vbo_num_tris,
                                             fogUsesTextureAlpha, false);

                for (size_t i = 0; i < buf_num_vert; i++) {
                    if (fogUsesTextureAlpha) {
                        buf_vbo_fog.textured[i].u = buf_vbo_tex1[i].u;
                        buf_vbo_fog.textured[i].v = buf_vbo_tex1[i].v;
                        buf_vbo_fog.textured[i].color.a = buf_vbo_fog_tex1_alpha[i];
                    } else {
                        buf_vbo_fog.color[i].color.a = buf_vbo_fog_tex1_alpha[i];
                    }
                }
                if (fogUsesTextureAlpha) {
                    gfx_rapi->select_texture(1, rendering_state.textures[1]->texture_id);
                }
                gfx_rapi->draw_fog_triangles(fogBuffer, fogBufferLen, buf_vbo_num_tris,
                                             fogUsesTextureAlpha, true);
                if (fogUsesTextureAlpha) {
                    gfx_rapi->select_texture(0, rendering_state.textures[0]->texture_id);
                    rendering_state.bound_texture_id = rendering_state.textures[0]->texture_id;
                    rendering_state.bound_texture_tile = 0;
                }
            } else {
                gfx_rapi->draw_fog_triangles(fogBuffer, fogBufferLen, buf_vbo_num_tris,
                                             fogUsesTextureAlpha, true);
            }
        }
#endif
        buf_vbo_len = 0;
        buf_num_vert = 0;
        buf_vbo_num_tris = 0;
#if GFX_PSP_GE
        sBatchHasVisibleFog = false;
        sBatchDepthBias = 0;
#endif
        //unsigned long t1 = get_time();
        /*if (t1 - t0 > 1000) {
            printf("f: %d %d\n", num, (int)(t1 - t0));
        }*/
    }
}

static struct ShaderProgram *gfx_lookup_or_create_shader_program(uint32_t shader_id) {
    struct ShaderProgram *prg = gfx_rapi->lookup_shader(shader_id);
    if (prg == NULL) {
        gfx_rapi->unload_shader(rendering_state.shader_program);
        prg = gfx_rapi->create_and_load_new_shader(shader_id);
        rendering_state.shader_program = prg;
    }
    return prg;
}

static uint8_t gfx_cc_pick_vertex_color_source(const uint8_t components[4], const uint8_t input_mapping[4],
                                               uint8_t input_count) {
    if (input_count == 0) {
        return CC_0;
    }

#if GFX_PSP_GE
    /* PSP GU has one primary color; approximate UI foreground/background texture blends with the foreground. */
    if ((components[0] == CC_PRIM) && (components[1] == CC_ENV) && (components[3] == CC_ENV) &&
        ((components[2] == CC_TEXEL0) || (components[2] == CC_TEXEL0A) || (components[2] == CC_TEXEL1))) {
        return CC_PRIM;
    }
#endif

    return input_mapping[input_count - 1];
}

static void gfx_generate_cc(struct ColorCombiner *comb, uint32_t cc_id) {
    uint8_t c[2][4];
    uint32_t shader_id = (cc_id >> 24) << 24;
    uint8_t shader_input_mapping[2][4] = {{0}};
    uint8_t shader_input_count[2] = {0};
    struct CCFeatures cc_features;
    for (int i = 0; i < 4; i++) {
        c[0][i] = (cc_id >> (i * 3)) & 7;
        c[1][i] = (cc_id >> (12 + i * 3)) & 7;
    }
    for (int i = 0; i < 2; i++) {
        if (c[i][0] == c[i][1] || c[i][2] == CC_0) {
            c[i][0] = c[i][1] = c[i][2] = 0;
        }
        uint8_t input_number[8] = {0};
        int next_input_number = SHADER_INPUT_1;
        for (int j = 0; j < 4; j++) {
            int val = 0;
            switch (c[i][j]) {
                case CC_0:
                    break;
                case CC_TEXEL0:
                    val = SHADER_TEXEL0;
                    break;
                case CC_TEXEL1:
                    val = SHADER_TEXEL1;
                    break;
                case CC_TEXEL0A:
                    val = SHADER_TEXEL0A;
                    break;
                case CC_PRIM:
                case CC_SHADE:
                case CC_ENV:
                case CC_LOD:
                    if (input_number[c[i][j]] == 0) {
                        shader_input_mapping[i][next_input_number - 1] = c[i][j];
                        input_number[c[i][j]] = next_input_number++;
                    }
                    val = input_number[c[i][j]];
                    break;
            }
            shader_id |= val << (i * 12 + j * 3);
        }
        shader_input_count[i] = next_input_number - SHADER_INPUT_1;
    }
    gfx_cc_get_features(shader_id, &cc_features);
    comb->cc_id = cc_id;
    comb->prg = gfx_lookup_or_create_shader_program(shader_id);
#if GFX_PSP_GE
    const bool collapse_tex1 = cc_features.used_textures[0] && cc_features.used_textures[1];

    comb->used_textures[0] = cc_features.used_textures[0];
    comb->used_textures[1] = cc_features.used_textures[1] && !collapse_tex1;
    comb->active_texture = cc_features.used_textures[0] ? 0 : (cc_features.used_textures[1] ? 1 : -1);
#else
    comb->used_textures[0] = cc_features.used_textures[0];
    comb->used_textures[1] = cc_features.used_textures[1];
    comb->active_texture =
        (cc_features.used_textures[0] && cc_features.used_textures[1]) ? (cc_features.do_single[1] ? 1 : 0) :
        (cc_features.used_textures[0] ? 0 : (cc_features.used_textures[1] ? 1 : -1));
#endif
    comb->uses_texture_alpha = false;
    if (cc_features.opt_alpha) {
        for (int i = 0; i < 4; i++) {
            if ((cc_features.c[1][i] == SHADER_TEXEL0) ||
                (cc_features.c[1][i] == SHADER_TEXEL0A) ||
                (cc_features.c[1][i] == SHADER_TEXEL1)) {
                comb->uses_texture_alpha = true;
                break;
            }
        }
    }
    comb->vertex_color_source[0] =
        gfx_cc_pick_vertex_color_source(c[0], shader_input_mapping[0], shader_input_count[0]);
    comb->vertex_color_source[1] =
        gfx_cc_pick_vertex_color_source(c[1], shader_input_mapping[1], shader_input_count[1]);
    comb->texture_blend = cc_features.opt_texture_blend;
    if (cc_features.opt_texture_blend) {
        if (cc_features.opt_texture_blend_shade) {
            comb->vertex_color_source[0] = CC_SHADE;
            comb->texture_blend_color_source = CC_PRIM;
        } else {
            comb->vertex_color_source[0] = CC_ENV;
            comb->texture_blend_color_source = CC_PRIM;

            /* Double Defense hearts reverse the usual UI endpoints. GU_TFX_BLEND
             * interpolates from the vertex color in D to the texture-environment
             * color in A using the texture intensity. */
            if ((c[0][0] == CC_ENV) && (c[0][1] == CC_PRIM) && (c[0][2] == CC_TEXEL0) &&
                (c[0][3] == CC_PRIM)) {
                comb->vertex_color_source[0] = CC_PRIM;
                comb->texture_blend_color_source = CC_ENV;
            }
        }
    } else {
        comb->texture_blend_color_source = CC_0;
    }
}

static inline struct RGBA gfx_get_vertex_color(const struct ColorCombiner *comb, bool use_alpha, const struct RGBA *shade_color, float lod_w, bool allow_lod) {
    switch (comb->vertex_color_source[use_alpha ? 1 : 0]) {
        case CC_PRIM:
            return rdp.prim_color;
        case CC_SHADE:
            return *shade_color;
        case CC_ENV:
            return rdp.env_color;
        case CC_LOD:
            if (allow_lod) {
                float distance_frac = (lod_w - 3000.0f) / 3000.0f;
                if (distance_frac < 0.0f) distance_frac = 0.0f;
                if (distance_frac > 1.0f) distance_frac = 1.0f;
                const uint8_t lod = distance_frac * 255.0f;
                return (struct RGBA){lod, lod, lod, lod};
            }
            break;
    }
    return white_color;
}

static inline uint8_t gfx_color_mul_channel(uint8_t lhs, uint8_t rhs) {
    return ((uint16_t)lhs * (uint16_t)rhs + 127) / 255;
}

static uint8_t gfx_arrow_shimmer_alpha(uint8_t alpha, float v) {
    /* The arrow mesh's wide eight-sided rim has unscrolled T near zero;
     * its next ring is at 32 texels. Fade just the secondary noise layer
     * across that band. GU interpolates coverage over the faces, so noise
     * cannot reveal the polygon boundary where the main mask is clear. */
    const float coverage = (v - 16.0f) * (1.0f / (1024.0f - 16.0f));
    if (coverage <= 0.0f) return 0;
    if (coverage >= 1.0f) return alpha;
    return (uint8_t)(alpha * coverage + 0.5f);
}

static inline void gfx_color_mul_env(struct RGBA* color) {
    color->r = gfx_color_mul_channel(color->r, rdp.env_color.r);
    color->g = gfx_color_mul_channel(color->g, rdp.env_color.g);
    color->b = gfx_color_mul_channel(color->b, rdp.env_color.b);
}

static inline void gfx_color_mul_prim(struct RGBA* color) {
    color->r = gfx_color_mul_channel(color->r, rdp.prim_color.r);
    color->g = gfx_color_mul_channel(color->g, rdp.prim_color.g);
    color->b = gfx_color_mul_channel(color->b, rdp.prim_color.b);
}

#if GFX_PSP_GE
static inline __attribute__((always_inline)) void gfx_two_texture_blend_pass_alphas(
    uint8_t surfaceAlpha, uint8_t mixAlpha, bool blendTextureAlpha,
    bool uncompensatedTextureAlpha, uint8_t* baseAlpha, uint8_t* overlayAlpha) {
    uint32_t base;
    uint32_t overlay;
    uint32_t denominator;

    /* Opaque geometry is by far the common case and all divisions collapse
     * algebraically. Bottom of the Well's two-texture room materials take
     * this path for every emitted vertex. */
    if (surfaceAlpha == 0xFF) {
        if (blendTextureAlpha) {
            *baseAlpha = 255 - mixAlpha;
            *overlayAlpha = uncompensatedTextureAlpha ? mixAlpha : (mixAlpha != 0 ? 0xFF : 0);
        } else {
            *baseAlpha = mixAlpha != 0xFF ? 0xFF : 0;
            *overlayAlpha = mixAlpha;
        }
        return;
    }

    if (blendTextureAlpha) {
        base = ((uint32_t)surfaceAlpha * (255 - mixAlpha) + 127) / 255;
        if (uncompensatedTextureAlpha) {
            /* Both intensity textures contain coverage. Weight each pass directly so their combined
             * transparency follows the RDP crossfade instead of treating TEXEL0 as opaque. */
            overlay = ((uint32_t)surfaceAlpha * mixAlpha + 127) / 255;
            *baseAlpha = base;
            *overlayAlpha = overlay;
            return;
        }

        /* Draw TEXEL0 first, then TEXEL1. This ordering preserves
         * lerp(TEXEL0.a, TEXEL1.a, mix) when TEXEL0 is opaque, as it is for
         * the Dark Link room's water layer. */
        denominator = 255 - base;
        overlay = 0;

        if (denominator != 0) {
            overlay = ((uint32_t)surfaceAlpha * mixAlpha + denominator / 2) / denominator;
            if (overlay > 255) {
                overlay = 255;
            }
        }

        *baseAlpha = base;
        *overlayAlpha = overlay;
        return;
    }

    overlay = ((uint32_t)surfaceAlpha * mixAlpha + 127) / 255;
    denominator = 255 - overlay;
    base = 0;

    if (denominator != 0) {
        base = ((uint32_t)surfaceAlpha * (255 - mixAlpha) + denominator / 2) / denominator;
        if (base > 255) {
            base = 255;
        }
    }

    *baseAlpha = base;
    *overlayAlpha = overlay;
}
#endif

static inline struct RGBA gfx_get_vertex_rgba(const struct ColorCombiner *comb, bool use_alpha,
                                              const struct RGBA *shade_color, float lod_w, bool allow_lod) {
    struct RGBA color = gfx_get_vertex_color(comb, false, shade_color, lod_w, allow_lod);

    if (use_alpha) {
        color.a = gfx_get_vertex_color(comb, true, shade_color, lod_w, allow_lod).a;
    }

    return color;
}

static inline bool gfx_get_constant_vertex_rgba(const struct TriPipelineState* state, struct RGBA* color) {
    const struct ColorCombiner* comb = state->comb;
    const uint8_t rgbSource = comb->vertex_color_source[0];
    const uint8_t alphaSource = comb->vertex_color_source[1];
    /* Without independent alpha, the RGB selector also supplies the vertex's
     * alpha. Shade and LOD must therefore remain per vertex even when a later
     * texture-tint correction replaces their RGB. */
    if (rgbSource == CC_SHADE || rgbSource == CC_LOD ||
        (state->use_alpha && (alphaSource == CC_SHADE || alphaSource == CC_LOD))) {
        return false;
    }
    *color = gfx_get_vertex_rgba(comb, state->use_alpha, &white_color, 0.0f, true);
    if (state->texture_tint_colors_corrected) {
        color->r = state->texture_tint_env_color.r;
        color->g = state->texture_tint_env_color.g;
        color->b = state->texture_tint_env_color.b;
    }
    if (state->color_mul_env) gfx_color_mul_env(color);
    if (state->color_mul_prim) gfx_color_mul_prim(color);
    if (state->alpha_mul_env) color->a = gfx_color_mul_channel(color->a, rdp.env_color.a);
    return true;
}

static struct ColorCombiner *gfx_lookup_or_create_color_combiner(uint32_t cc_id) {
    const size_t cacheIndex =
        (cc_id ^ (cc_id >> 12) ^ (cc_id >> 24)) & (COLOR_COMBINER_CACHE_SET_COUNT - 1);
    ColorCombinerCacheEntry* cacheSet = color_combiner_cache[cacheIndex];
    ColorCombinerCacheEntry* entry = NULL;

    for (size_t way = 0; way < COLOR_COMBINER_CACHE_WAYS; way++) {
        if (cacheSet[way].valid) {
            if (cacheSet[way].combiner.cc_id == cc_id) {
                return &cacheSet[way].combiner;
            }
        } else if (entry == NULL) {
            entry = &cacheSet[way];
        }
    }

    if (entry == NULL) {
        const uint8_t replacementWay = color_combiner_cache_next_way[cacheIndex];

        entry = &cacheSet[replacementWay];
        color_combiner_cache_next_way[cacheIndex] = (replacementWay + 1) & (COLOR_COMBINER_CACHE_WAYS - 1);
    }

    /* Buffered vertices can still reference this cache slot. Flush before a
     * valid collision replaces it. Empty ways do not need a flush. */
    if (entry->valid) {
        gfx_flush();
    }
    gfx_generate_cc(&entry->combiner, cc_id);
    entry->valid = true;
    return &entry->combiner;
}

extern int gfx_vram_space_available(void);
extern void texman_clear(void);
extern void texman_upload(int width, int height, unsigned int type, const void* buffer);
extern int texman_vram_space_available(unsigned int size);
extern int texman_texture_slot_available(void);
#if GFX_PSP_GE
extern void gfx_scegu_sync_texture_cache(void);
extern void gfx_scegu_apply_vismono(uint8_t primR, uint8_t primG, uint8_t primB, uint8_t alpha,
                                    uint8_t envR, uint8_t envG, uint8_t envB);
#endif

static uint32_t gfx_texture_import_width(int tile);
static uint32_t gfx_texture_import_height(int tile);
static void gfx_texture_import_dimensions(int tile, uint32_t* width, uint32_t* height);

#if GFX_PSP_GE
static unsigned int gfx_texture_cache_upload_type(uint32_t fmt, uint32_t siz) {
    if (((fmt == G_IM_FMT_RGBA) && (siz == G_IM_SIZ_16b)) || (fmt == G_IM_FMT_CI)) {
        return GU_PSM_5551;
    }

    if (fmt == G_IM_FMT_I && siz == G_IM_SIZ_8b) {
        return GU_PSM_T8;
    }
    if (((fmt == G_IM_FMT_IA) && (siz == G_IM_SIZ_8b)) ||
        ((fmt == G_IM_FMT_I) && (siz == G_IM_SIZ_4b))) {
        return GU_PSM_4444;
    }

    return GU_PSM_8888;
}

static unsigned int gfx_texture_cache_upload_size(uint16_t width, uint16_t height, uint32_t fmt, uint32_t siz,
                                                  bool mirror_s, bool mirror_t) {
    const unsigned int type = gfx_texture_cache_upload_type(fmt, siz);
    const size_t bytes_per_pixel = gfx_gu_texture_bytes_per_pixel(type);
    const uint32_t pot_width = gfx_next_power_of_two(width);
    const uint32_t pot_height = gfx_next_power_of_two(height);
    uint32_t upload_width = pot_width * (mirror_s ? 2 : 1);
    uint32_t upload_height = pot_height * (mirror_t ? 2 : 1);
    size_t upload_size = (size_t)upload_width * upload_height * bytes_per_pixel;

    if ((mirror_s || mirror_t) && upload_size > sizeof(psp_texture_stage_buf)) {
        upload_width = pot_width;
        upload_height = pot_height;
        upload_size = (size_t)upload_width * upload_height * bytes_per_pixel;
    }

    if (upload_size > sizeof(psp_texture_stage_buf)) {
        upload_width = width;
        upload_height = height;
    }

#ifdef TARGET_VITA
    /* GXM linear RGBA8 textures use an eight-pixel row alignment. */
    return ((upload_width + 7U) & ~7U) * upload_height * 4U;
#else
    /* The GE rounds each texture row to a 16-byte stride. Tiny intensity
     * maps need that storage too, even though their sampling width is 8. */
    upload_size = (((size_t)upload_width * bytes_per_pixel + 15) & ~(size_t)15) * upload_height;

    if (upload_size > (size_t)0xFFFFFFFFU) {
        return 0xFFFFFFFFU;
    }

    return (unsigned int)upload_size;
#endif
}
#endif

static void gfx_texture_cache_reset(void) {
    texman_clear();
#if GFX_PSP_GE
    for (uint32_t i = 0; i < ARRAY_COUNTU(sFlameAtlasCache); i++) {
        sFlameAtlasCache[i].textureId = 0;
        sFlameAtlasCache[i].textureValid = false;
    }
    sPreparedFlameAtlas = NULL;
    rendering_state.bound_texture_id = 0;
    rendering_state.bound_texture_tile = -1;
#endif
    gfx_texture_cache.pool_pos = 0;
    /* The hash heads are the only entry points. Each new node below
     * initializes every field, so clearing the entire pool is redundant. */
    memset(gfx_texture_cache.hashmap, 0, sizeof(gfx_texture_cache.hashmap));
    rdp.textures_changed[0] = true;
    rdp.textures_changed[1] = true;
    memset(rendering_state.textures, 0, sizeof(rendering_state.textures));
    rendering_state.tri_pipeline_dirty = true;
    rendering_state.backend_state_dirty = true;
}

static void gfx_texture_cache_clear(void) {
    gfx_flush();
#if GFX_PSP_GE
    /* gfx_flush only emits the pending draw. The GU may still be sampling the
     * old texture allocations, so wait before texman_clear recycles their VRAM. */
    gfx_scegu_sync_texture_cache();
#endif
    gfx_texture_cache_reset();
}

void gfx_invalidate_texture_cache(void) {
#if GFX_PSP_GE
    OotPspVideoThread_Wait();
#endif
    /* A PSP display-route change reinitializes the GU and may disturb texture
     * data in the upper EDRAM aperture. This entry point is called between
     * frames, after the old GU list has completed, so only discard the CPU and
     * VRAM allocation metadata here. The next frame will upload every texture
     * again without trying to finish a display list that is no longer open. */
    gfx_texture_cache_reset();
}

static bool gfx_texture_cache_lookup(int tile, struct TextureHashmapNode **n, const uint8_t *orig_addr,
                                     uint32_t fmt, uint32_t siz, bool allocateOnMiss, bool* uploadInPlace) {
    size_t hash = (uintptr_t)orig_addr;
    struct TextureHashmapNode **node;
    const struct TextureHashmapNode* previousNode = *n;

    *uploadInPlace = false;
#if GFX_PSP_GE
    const TextureTileState* tileState = gfx_get_texture_tile(tile);
    const uint32_t source_span_size = gfx_texture_source_span_size(tile);
    const uint32_t source_key = OotPsp_GetExternalAssetRangeSerial(orig_addr, source_span_size);
    const bool dynamic_source = (source_key == 0) && (orig_addr != sInvalidTextureBuf) &&
                                (orig_addr != sInvalidPaletteBuf) &&
                                (rdp.loaded_texture[tile].shadow != NULL ||
                                 OotPsp_IsRuntimeByteRange(orig_addr, source_span_size));
    const bool uses_palette = fmt == G_IM_FMT_CI;
    const uint8_t* palette_addr = uses_palette ? rdp.palette : NULL;
    const uint32_t palette_key = uses_palette ? rdp.palette_key : 0;
    const uint8_t mirror_s = gfx_texture_axis_needs_mirror(tileState->cms, tileState->masks, tileState->uls, tileState->lrs);
    const uint8_t mirror_t = gfx_texture_axis_needs_mirror(tileState->cmt, tileState->maskt, tileState->ult, tileState->lrt);

    hash ^= (size_t)source_key * 2654435761U;
    hash ^= (size_t)palette_addr >> 4;
#else
    const bool dynamic_source = false;
#endif
#if OOT_PSP_ME_RENDER
    /* Texture sources often share their lower bits due to tile alignment.
     * Fold the page number into the bucket before dropping alignment bits. */
    hash ^= (uintptr_t)orig_addr >> 9;
#endif
    hash = (hash >> 5) % (2 * GFX_TEXTURE_CACHE_CAPACITY);
    node = &gfx_texture_cache.hashmap[hash];
    uint32_t importWidth;
    uint32_t importHeight;

    gfx_texture_import_dimensions(tile, &importWidth, &importHeight);
    const uint16_t width = importWidth;
    const uint16_t height = importHeight;

    while (*node != NULL && *node - gfx_texture_cache.pool < (int)gfx_texture_cache.pool_pos) {
        if ((*node)->texture_addr == orig_addr && (*node)->fmt == fmt && (*node)->siz == siz
            && (*node)->width == width && (*node)->height == height
            && (*node)->row_stride_bytes == rdp.loaded_texture[tile].row_stride_bytes
            && (*node)->source_nibble_offset == rdp.loaded_texture[tile].source_nibble_offset
#if GFX_PSP_GE
            && (*node)->source_key == source_key && (*node)->palette_addr == palette_addr
            && (*node)->mirror_s == mirror_s && (*node)->mirror_t == mirror_t
            && (*node)->gpu_shadow == (rdp.loaded_texture[tile].shadow != NULL)
#endif
        ) {
#if GFX_PSP_GE
            const bool paletteChanged = uses_palette && ((*node)->palette_key != palette_key);
            const bool needsUpload = dynamic_source || paletteChanged;

            /* The previous frame is complete before the next one starts, so
             * its allocation can be overwritten safely. If the same palette
             * address genuinely acquires two values during one GU list, keep
             * separate entries so an earlier queued draw is not changed. */
            if (paletteChanged && ((*node)->last_used_frame == sTextureCacheFrameSerial)) {
                node = &(*node)->next;
                continue;
            }
#endif

            *n = *node;
            /* Sampler state belongs to the texture unit, not the texture
             * allocation. Most scene textures share the same filter/wrap
             * settings, so switching cache entries must not reissue an
             * identical backend state change. */
            if ((previousNode == NULL) ||
                (previousNode->linear_filter != (*node)->linear_filter) ||
                (previousNode->cms != (*node)->cms) || (previousNode->cmt != (*node)->cmt) ||
                (previousNode->masks != (*node)->masks) || (previousNode->maskt != (*node)->maskt)) {
                gfx_rapi->set_sampler_parameters(tile, (*node)->linear_filter, (*node)->cms, (*node)->cmt,
                                                 (*node)->masks, (*node)->maskt);
            }
            /* Mutable source pixels and mutable palettes both update the
             * existing allocation. Palette content is deliberately excluded
             * from the bucket hash so animated TLUTs do not allocate one full
             * converted texture per palette version and exhaust the cache. */
#if GFX_PSP_GE
            (*node)->last_used_frame = sTextureCacheFrameSerial;
            if (needsUpload) {
                (*node)->palette_key = palette_key;
                gfx_rapi->select_texture(tile, (*node)->texture_id);
                *uploadInPlace = true;
            }
            return !needsUpload;
#else
            return true;
#endif
        }
        node = &(*node)->next;
    }

    if (!allocateOnMiss) {
        return false;
    }

#if GFX_PSP_GE
    const unsigned int uploadSize = rdp.loaded_texture[tile].shadow != NULL ? OOT_PSP_SHADOW_TEXTURE_BYTES :
        gfx_texture_cache_upload_size(width, height, fmt, siz, mirror_s, mirror_t);
    if (!texman_vram_space_available(uploadSize) ||
        !texman_texture_slot_available()) {
#else
    if (!gfx_vram_space_available() || !texman_texture_slot_available()) {
#endif
        gfx_texture_cache_clear();
        node = &gfx_texture_cache.hashmap[hash];
        //puts("Clearing texture cache");
    }
    if (gfx_texture_cache.pool_pos == sizeof(gfx_texture_cache.pool) / sizeof(struct TextureHashmapNode)) {
        gfx_texture_cache_clear();
        node = &gfx_texture_cache.hashmap[hash];
        //puts("Clearing texture cache");
    }
    *node = &gfx_texture_cache.pool[gfx_texture_cache.pool_pos++];
    (*node)->texture_id = gfx_rapi->new_texture();
    /*@Note: unneeded due to sequential GE flow */
    //gfx_rapi->select_texture(tile, (*node)->texture_id);
    gfx_rapi->set_sampler_parameters(tile, false, 0, 0, G_TX_NOMASK, G_TX_NOMASK);
    (*node)->cms = 0;
    (*node)->cmt = 0;
    (*node)->masks = G_TX_NOMASK;
    (*node)->maskt = G_TX_NOMASK;
    (*node)->linear_filter = false;
#if GFX_PSP_GE
    (*node)->source_key = source_key;
    (*node)->palette_addr = palette_addr;
    (*node)->palette_key = palette_key;
    (*node)->last_used_frame = sTextureCacheFrameSerial;
    (*node)->upload_width = width;
    (*node)->upload_height = height;
    (*node)->mirror_s = mirror_s;
    (*node)->mirror_t = mirror_t;
    (*node)->gpu_shadow = rdp.loaded_texture[tile].shadow != NULL;
#endif
    (*node)->next = NULL;
    (*node)->texture_addr = orig_addr;
    (*node)->fmt = fmt;
    (*node)->siz = siz;
    (*node)->width = width;
    (*node)->height = height;
    (*node)->row_stride_bytes = rdp.loaded_texture[tile].row_stride_bytes;
    (*node)->source_nibble_offset = rdp.loaded_texture[tile].source_nibble_offset;
    *n = *node;
    return false;
}

static uint32_t gfx_texture_tile_width(int tile) {
    const TextureTileState* tileState = gfx_get_texture_tile(tile);

    return (tileState->lrs - tileState->uls + 4) >> G_TEXTURE_IMAGE_FRAC;
}

static uint32_t gfx_texture_tile_height(int tile) {
    const TextureTileState* tileState = gfx_get_texture_tile(tile);

    return (tileState->lrt - tileState->ult + 4) >> G_TEXTURE_IMAGE_FRAC;
}

static uint32_t gfx_texture_row_bytes(uint32_t width, uint32_t siz) {
    switch (siz) {
        case G_IM_SIZ_4b:
            return (width + 1) >> 1;
        case G_IM_SIZ_8b:
            return width;
        case G_IM_SIZ_16b:
            return width << 1;
        case G_IM_SIZ_32b:
            return width << 2;
        default:
            return width;
    }
}

#if GFX_PSP_GE
static uint32_t gfx_texture_import_max_texels(uint8_t fmt, uint8_t siz) {
    switch (fmt) {
        case G_IM_FMT_RGBA:
            if (siz == G_IM_SIZ_16b) {
                return 4096;
            }
            if (siz == G_IM_SIZ_32b) {
                return 4096 / 4;
            }
            break;
        case G_IM_FMT_IA:
            if (siz == G_IM_SIZ_4b) {
                return 32768 / 4;
            }
            if (siz == G_IM_SIZ_8b) {
                return 16384 / 4;
            }
            if (siz == G_IM_SIZ_16b) {
                return 8192 / 4;
            }
            break;
        case G_IM_FMT_CI:
            if (siz == G_IM_SIZ_4b) {
                return 32768 / 4;
            }
            if (siz == G_IM_SIZ_8b) {
                return 16384 / 4;
            }
            break;
        case G_IM_FMT_I:
            if (siz == G_IM_SIZ_4b) {
                return 32768 / 4;
            }
            if (siz == G_IM_SIZ_8b) {
                return 16384 / 4;
            }
            break;
    }

    return 0;
}

static uint32_t gfx_texture_width_from_row_bytes(uint32_t rowBytes, uint32_t siz) {
    switch (siz) {
        case G_IM_SIZ_4b:
            return rowBytes << 1;
        case G_IM_SIZ_8b:
            return rowBytes;
        case G_IM_SIZ_16b:
            return rowBytes >> 1;
        case G_IM_SIZ_32b:
            return rowBytes >> 2;
        default:
            return rowBytes;
    }
}

static bool gfx_try_loaded_texture_dimensions(int tile, uint32_t* width, uint32_t* height) {
    const TextureTileState* tileState = gfx_get_texture_tile(tile);
    uint32_t rowBytes = tileState->line_size_bytes;
    uint32_t rowTexels;
    uint32_t sizeBytes = rdp.loaded_texture[tile].size_bytes;

    if ((rowBytes == 0) || (sizeBytes < rowBytes)) {
        return false;
    }

    rowTexels = gfx_texture_width_from_row_bytes(rowBytes, tileState->siz);
    if (rowTexels <= rdp.loaded_texture[tile].source_nibble_offset) {
        return false;
    }

    *width = rowTexels - rdp.loaded_texture[tile].source_nibble_offset;
    *height = sizeBytes / rowBytes;
    return *height != 0;
}

static bool gfx_texture_tile_dimensions_fit_import(int tile, uint32_t width, uint32_t height) {
    const TextureTileState* tileState = gfx_get_texture_tile(tile);
    uint32_t maxTexels = gfx_texture_import_max_texels(tileState->fmt, tileState->siz);

    if ((width == 0) || (height == 0) || (maxTexels == 0) || (height > (UINT32_MAX / width))) {
        return false;
    }

    return (width * height) <= maxTexels;
}

static bool gfx_texture_tile_dimensions_fit_source(int tile, uint32_t width, uint32_t height) {
    const TextureTileState* tileState = gfx_get_texture_tile(tile);
    uint32_t textureWidth = width + rdp.loaded_texture[tile].source_nibble_offset;
    uint32_t rowBytes;
    uint32_t spanBytes;

    if ((width == 0) || (height == 0) || (textureWidth < width)) {
        return false;
    }

    rowBytes = gfx_texture_row_bytes(textureWidth, tileState->siz);
    if ((rowBytes == 0) || (height > (UINT32_MAX / rowBytes))) {
        return false;
    }

    spanBytes = rowBytes * height;
    return spanBytes <= gfx_loaded_texture_source_size(tile);
}

static void gfx_texture_import_dimensions(int tile, uint32_t* width, uint32_t* height) {
    const TextureTileState* tileState = gfx_get_texture_tile(tile);
    uint32_t tileWidth = gfx_texture_tile_width(tile);
    uint32_t tileHeight = gfx_texture_tile_height(tile);

    /* Scrolling I8 effects change tile bounds without changing the image in
     * TMEM. In particular, elemental arrows view 32x64 masks through 4x32,
     * 64x32 or 128x32 scroll rectangles. Importing that rectangle crops the
     * light-arrow mask down to its almost-transparent first four rows.
     * Wrapped/mirrored tiles retain the loaded image's stride and extent;
     * clamped images keep their explicit tile bounds. */
    if (tileState->fmt == G_IM_FMT_I && tileState->siz == G_IM_SIZ_8b &&
        !(tileState->cms & G_TX_CLAMP) && !(tileState->cmt & G_TX_CLAMP) &&
        (tileState->masks != G_TX_NOMASK || tileState->maskt != G_TX_NOMASK) &&
        rdp.loaded_texture[tile].row_stride_bytes == 0 &&
        gfx_try_loaded_texture_dimensions(tile, width, height) &&
        gfx_texture_tile_dimensions_fit_import(tile, *width, *height) &&
        gfx_texture_tile_dimensions_fit_source(tile, *width, *height)) {
        return;
    }

    if (gfx_texture_tile_dimensions_fit_import(tile, tileWidth, tileHeight) &&
        gfx_texture_tile_dimensions_fit_source(tile, tileWidth, tileHeight)) {
        *width = tileWidth;
        *height = tileHeight;
        return;
    }

    if (gfx_try_loaded_texture_dimensions(tile, width, height)) {
        return;
    }

    *width = tileWidth;
    *height = tileHeight;
}
#else
static void gfx_texture_import_dimensions(int tile, uint32_t* width, uint32_t* height) {
    *width = gfx_texture_tile_width(tile);
    *height = gfx_texture_tile_height(tile);
}
#endif

static uint32_t gfx_texture_import_width(int tile) {
    uint32_t width;
    uint32_t height;

    gfx_texture_import_dimensions(tile, &width, &height);
    return width;
}

static uint32_t gfx_texture_import_height(int tile) {
    uint32_t width;
    uint32_t height;

    gfx_texture_import_dimensions(tile, &width, &height);
    return height;
}

#if GFX_PSP_GE
static void gfx_validate_texture_tile_dimensions(int tile, const char* context) {
    const TextureTileState* tileState = gfx_get_texture_tile(tile);
    uint32_t width;
    uint32_t height;

    gfx_texture_import_dimensions(tile, &width, &height);
    uint32_t textureWidth = width + rdp.loaded_texture[tile].source_nibble_offset;
    bool widthOverflow = textureWidth < width;
    uint32_t rowBytes = widthOverflow ? UINT32_MAX : gfx_texture_row_bytes(textureWidth, tileState->siz);
    uint32_t spanBytes = (height > 0 && rowBytes <= (UINT32_MAX / height)) ? rowBytes * height : UINT32_MAX;
    bool texelOverflow = height != 0 && width > (UINT32_MAX / height);
    uint32_t texels = texelOverflow ? UINT32_MAX : width * height;
    uint32_t maxTexels = gfx_texture_import_max_texels(tileState->fmt, tileState->siz);

    if ((width == 0) || (height == 0) || widthOverflow || texelOverflow || (maxTexels == 0) ||
        (texels > maxTexels)) {
        gfx_log_bad_texture_source(tile, context, rdp.loaded_texture[tile].addr, spanBytes);
        gfx_set_invalid_loaded_texture(tile);
        gfx_set_invalid_texture_tile(tile);
    }
}
#endif

static uint32_t gfx_texture_byte_offset(uint32_t texel, uint32_t siz) {
    if (siz == G_IM_SIZ_4b) {
        return texel >> 1;
    }

    return gfx_texture_row_bytes(texel, siz);
}

static const uint8_t* gfx_texture_row(int tile, uint32_t y, uint32_t fallbackRowBytes) {
    uint32_t stride = rdp.loaded_texture[tile].row_stride_bytes;

    if (stride == 0) {
        stride = fallbackRowBytes;
    }

    return rdp.loaded_texture[tile].addr + (size_t)y * stride;
}

static inline uint16_t gfx_rgba16_to_gu5551(uint16_t color) {
    return ((color & 0x0001U) << 15) | ((color & 0x003EU) << 9) |
           ((color & 0x07C0U) >> 1) | ((color & 0xF800U) >> 11);
}

static void import_texture_rgba16(int tile) {
    uint16_t rgba16_buf[4096] __attribute__ ((aligned(4)));    
    uint32_t width = gfx_texture_import_width(tile);
    uint32_t height = gfx_texture_import_height(tile);
    uint32_t rowBytes = gfx_texture_row_bytes(width, G_IM_SIZ_16b);

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = gfx_texture_row(tile, y, rowBytes);

        for (uint32_t x = 0; x < width; x++) {
            uint32_t i = y * width + x;
            uint16_t col16 = gfx_read_texture_source_be16(row, 2 * x);
            rgba16_buf[i] = gfx_rgba16_to_gu5551(col16);
        }
    }

    gfx_upload_texture(tile, (const uint8_t *)rgba16_buf, width, height, GU_PSM_5551);
}

static void import_texture_rgba32(int tile) {
    uint8_t rgba32_buf[4096] __attribute__ ((aligned(4)));
    uint32_t width = gfx_texture_import_width(tile);
    uint32_t height = gfx_texture_import_height(tile);
    uint32_t rowBytes = gfx_texture_row_bytes(width, G_IM_SIZ_32b);

    if (rdp.loaded_texture[tile].row_stride_bytes == 0 || rdp.loaded_texture[tile].row_stride_bytes == rowBytes) {
        gfx_upload_texture(tile, rdp.loaded_texture[tile].addr, width, height, GU_PSM_8888);
        return;
    }

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = gfx_texture_row(tile, y, rowBytes);

        for (uint32_t x = 0; x < rowBytes; x++) {
            rgba32_buf[y * rowBytes + x] = gfx_read_texture_source_u8(row, x);
        }
    }

    gfx_upload_texture(tile, rgba32_buf, width, height, GU_PSM_8888);
}

static uint8_t gfx_texture_read_4b(int tile, uint32_t x, const uint8_t* row) {
    uint32_t texel = rdp.loaded_texture[tile].source_nibble_offset + x;
    uint8_t byte = gfx_read_texture_source_u8(row, texel >> 1);

    return (byte >> (4 - (texel & 1) * 4)) & 0xf;
}

static void import_texture_ia4(int tile) {
    uint8_t rgba32_buf[32768] __attribute__ ((aligned(4)));
    uint32_t width = gfx_texture_import_width(tile);
    uint32_t height = gfx_texture_import_height(tile);
    uint32_t rowBytes = gfx_texture_row_bytes(width + rdp.loaded_texture[tile].source_nibble_offset, G_IM_SIZ_4b);

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = gfx_texture_row(tile, y, rowBytes);

        for (uint32_t x = 0; x < width; x++) {
            uint32_t i = y * width + x;
            uint8_t part = gfx_texture_read_4b(tile, x, row);
            uint8_t intensity = part >> 1;
            uint8_t alpha = part & 1;
            uint8_t r = intensity;
            uint8_t g = intensity;
            uint8_t b = intensity;
            rgba32_buf[4*i + 0] = SCALE_3_8(r);
            rgba32_buf[4*i + 1] = SCALE_3_8(g);
            rgba32_buf[4*i + 2] = SCALE_3_8(b);
            rgba32_buf[4*i + 3] = alpha ? 255 : 0;
        }
    }

    gfx_upload_texture(tile, rgba32_buf, width, height, GU_PSM_8888);
}

static void import_texture_ia8(int tile) {
    uint16_t rgba16_buf[4096] __attribute__((aligned(4)));
    uint32_t width = gfx_texture_import_width(tile);
    uint32_t height = gfx_texture_import_height(tile);
    uint32_t rowBytes = gfx_texture_row_bytes(width, G_IM_SIZ_8b);

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = gfx_texture_row(tile, y, rowBytes);

        for (uint32_t x = 0; x < width; x++) {
            uint32_t i = y * width + x;
            uint8_t texel = gfx_read_texture_source_u8(row, x);
            uint16_t intensity = texel >> 4;
            uint16_t alpha = texel & 0xF;

            rgba16_buf[i] = (alpha << 12) | (intensity << 8) | (intensity << 4) | intensity;
        }
    }

    gfx_upload_texture(tile, (const uint8_t*)rgba16_buf, width, height, GU_PSM_4444);
}

static void import_texture_ia16(int tile) {
    uint8_t rgba32_buf[8192];
    uint32_t width = gfx_texture_import_width(tile);
    uint32_t height = gfx_texture_import_height(tile);
    uint32_t rowBytes = gfx_texture_row_bytes(width, G_IM_SIZ_16b);

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = gfx_texture_row(tile, y, rowBytes);

        for (uint32_t x = 0; x < width; x++) {
            uint32_t i = y * width + x;
            uint8_t intensity = gfx_read_texture_source_u8(row, 2 * x);
            uint8_t alpha = gfx_read_texture_source_u8(row, 2 * x + 1);
            uint8_t r = intensity;
            uint8_t g = intensity;
            uint8_t b = intensity;
            rgba32_buf[4*i + 0] = r;
            rgba32_buf[4*i + 1] = g;
            rgba32_buf[4*i + 2] = b;
            rgba32_buf[4*i + 3] = alpha;
        }
    }

    gfx_upload_texture(tile, rgba32_buf, width, height, GU_PSM_8888);
}

static void import_texture_i4(int tile) {
    uint16_t rgba16_buf[8192] __attribute__((aligned(4)));
    uint32_t width = gfx_texture_import_width(tile);
    uint32_t height = gfx_texture_import_height(tile);
    uint32_t rowBytes = gfx_texture_row_bytes(width + rdp.loaded_texture[tile].source_nibble_offset, G_IM_SIZ_4b);

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = gfx_texture_row(tile, y, rowBytes);

        for (uint32_t x = 0; x < width; x++) {
            uint32_t i = y * width + x;
            uint16_t intensity = gfx_texture_read_4b(tile, x, row);

            rgba16_buf[i] = (intensity << 12) | (intensity << 8) | (intensity << 4) | intensity;
        }
    }

    gfx_upload_texture(tile, (const uint8_t*)rgba16_buf, width, height, GU_PSM_4444);
}

static void import_texture_i8(int tile) {
#if GFX_PSP_GE
    uint8_t i8_buf[4096] __attribute__ ((aligned(4)));
#else
    uint8_t rgba32_buf[16384];
#endif
    uint32_t width = gfx_texture_import_width(tile);
    uint32_t height = gfx_texture_import_height(tile);
    uint32_t rowBytes = gfx_texture_row_bytes(width, G_IM_SIZ_8b);

#if GFX_PSP_GE
    if (rdp.loaded_texture[tile].row_stride_bytes == 0 || rdp.loaded_texture[tile].row_stride_bytes == rowBytes) {
        gfx_upload_texture(tile, rdp.loaded_texture[tile].addr, width, height, GU_PSM_T8);
        return;
    }

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = gfx_texture_row(tile, y, rowBytes);

        for (uint32_t x = 0; x < width; x++) {
            i8_buf[y * width + x] = gfx_read_texture_source_u8(row, x);
        }
    }

    gfx_upload_texture(tile, i8_buf, width, height, GU_PSM_T8);
#else
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = gfx_texture_row(tile, y, rowBytes);

        for (uint32_t x = 0; x < width; x++) {
            uint32_t i = y * width + x;
            uint8_t intensity = gfx_read_texture_source_u8(row, x);
            uint8_t r = intensity;
            uint8_t g = intensity;
            uint8_t b = intensity;
            rgba32_buf[4*i + 0] = r;
            rgba32_buf[4*i + 1] = g;
            rgba32_buf[4*i + 2] = b;
            rgba32_buf[4*i + 3] = intensity;
        }
    }

    gfx_upload_texture(tile, rgba32_buf, width, height, GU_PSM_8888);
#endif
}


static void import_texture_ci4(int tile) {
    uint16_t rgba16_buf[8192] __attribute__((aligned(4)));
    uint32_t width = gfx_texture_import_width(tile);
    uint32_t height = gfx_texture_import_height(tile);
    uint32_t rowBytes = gfx_texture_row_bytes(width + rdp.loaded_texture[tile].source_nibble_offset, G_IM_SIZ_4b);

#if GFX_PSP_GE
    gfx_validate_palette_source("import_texture_ci4");
#endif

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = gfx_texture_row(tile, y, rowBytes);

        for (uint32_t x = 0; x < width; x++) {
            uint32_t i = y * width + x;
            uint8_t idx = gfx_texture_read_4b(tile, x, row);
            uint16_t col16 = gfx_read_texture_source_be16(rdp.palette, idx * 2);
            rgba16_buf[i] = gfx_rgba16_to_gu5551(col16);
        }
    }

    gfx_upload_texture(tile, (const uint8_t*)rgba16_buf, width, height, GU_PSM_5551);
}

static void import_texture_ci8(int tile) {
    uint16_t rgba16_buf[4096] __attribute__((aligned(4)));
    uint32_t width = gfx_texture_import_width(tile);
    uint32_t height = gfx_texture_import_height(tile);
    uint32_t rowBytes = gfx_texture_row_bytes(width, G_IM_SIZ_8b);

#if GFX_PSP_GE
    gfx_validate_palette_source("import_texture_ci8");
#endif

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = gfx_texture_row(tile, y, rowBytes);

        for (uint32_t x = 0; x < width; x++) {
            uint32_t i = y * width + x;
            uint8_t idx = gfx_read_texture_source_u8(row, x);
            uint16_t col16 = gfx_read_texture_source_be16(rdp.palette, idx * 2);
            rgba16_buf[i] = gfx_rgba16_to_gu5551(col16);
        }
    }

    gfx_upload_texture(tile, (const uint8_t*)rgba16_buf, width, height, GU_PSM_5551);
}

#if defined(TARGET_PSP)
/* Queue the conversion on the Media Engine when the result goes straight to
 * the swizzled power-of-two upload (no padding, mirroring or resampling).
 * Produces exactly the import_texture_* output; see gfx_psp_me_tex.h. */
static bool gfx_import_texture_on_me(int tile) {
    const TextureTileState* tileState = gfx_get_texture_tile(tile);
    const uint32_t width = gfx_texture_import_width(tile);
    const uint32_t height = gfx_texture_import_height(tile);
    const uint8_t* palette = NULL;
    uint32_t paletteBytes = 0;
    unsigned int psm;
    GfxPspTexDecode decode;

    if (width == 0 || height == 0 || width > UINT16_MAX || height > UINT16_MAX ||
        !gfx_is_power_of_two(width) || !gfx_is_power_of_two(height) ||
        gfx_texture_axis_needs_mirror(tileState->cms, tileState->masks, tileState->uls, tileState->lrs) ||
        gfx_texture_axis_needs_mirror(tileState->cmt, tileState->maskt, tileState->ult, tileState->lrt)) {
        return false;
    }

    switch ((tileState->fmt << 4) | tileState->siz) {
        case (G_IM_FMT_RGBA << 4) | G_IM_SIZ_16b:
            decode.op = GFX_PSP_TEX_OP_RGBA16; decode.bytesPerTexel = 2; psm = GU_PSM_5551; break;
        case (G_IM_FMT_RGBA << 4) | G_IM_SIZ_32b:
            decode.op = GFX_PSP_TEX_OP_COPY; decode.bytesPerTexel = 4; psm = GU_PSM_8888; break;
        case (G_IM_FMT_IA << 4) | G_IM_SIZ_4b:
            decode.op = GFX_PSP_TEX_OP_IA4; decode.bytesPerTexel = 4; psm = GU_PSM_8888; break;
        case (G_IM_FMT_IA << 4) | G_IM_SIZ_8b:
            decode.op = GFX_PSP_TEX_OP_IA8; decode.bytesPerTexel = 2; psm = GU_PSM_4444; break;
        case (G_IM_FMT_IA << 4) | G_IM_SIZ_16b:
            decode.op = GFX_PSP_TEX_OP_IA16; decode.bytesPerTexel = 4; psm = GU_PSM_8888; break;
        case (G_IM_FMT_I << 4) | G_IM_SIZ_4b:
            decode.op = GFX_PSP_TEX_OP_I4; decode.bytesPerTexel = 2; psm = GU_PSM_4444; break;
        case (G_IM_FMT_I << 4) | G_IM_SIZ_8b:
            decode.op = GFX_PSP_TEX_OP_COPY; decode.bytesPerTexel = 1; psm = GU_PSM_T8; break;
        case (G_IM_FMT_CI << 4) | G_IM_SIZ_4b:
            decode.op = GFX_PSP_TEX_OP_CI4; decode.bytesPerTexel = 2; psm = GU_PSM_5551;
            paletteBytes = 16 * sizeof(uint16_t); break;
        case (G_IM_FMT_CI << 4) | G_IM_SIZ_8b:
            decode.op = GFX_PSP_TEX_OP_CI8; decode.bytesPerTexel = 2; psm = GU_PSM_5551;
            paletteBytes = 256 * sizeof(uint16_t); break;
        default:
            return false;
    }

    decode.src = rdp.loaded_texture[tile].addr;
    decode.width = (uint16_t)width;
    decode.height = (uint16_t)height;
    decode.nibbleOffset = (uint8_t)rdp.loaded_texture[tile].source_nibble_offset;
    decode.reserved = 0;
    if (decode.nibbleOffset != rdp.loaded_texture[tile].source_nibble_offset) {
        return false;
    }
    decode.stride = rdp.loaded_texture[tile].row_stride_bytes;
    if (decode.stride == 0) {
        decode.stride = gfx_psp_tex_source_row_bytes(&decode);
    }
    if (paletteBytes != 0) {
        gfx_validate_palette_source("import_texture_me");
        palette = rdp.palette;
    }

    if (!gfx_psp_me_tex_upload(&decode, palette, paletteBytes, psm)) {
        return false;
    }
#if defined(OOTDEBUG)
    sPerformanceTextureUploadCount++;
#endif
    rendering_state.textures[tile]->mirror_s = false;
    rendering_state.textures[tile]->mirror_t = false;
    rendering_state.textures[tile]->upload_width = width;
    rendering_state.textures[tile]->upload_height = height;
    return true;
}
#endif

static void import_texture(int tile) {
    OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_TEX_IMPORT);
    const TextureTileState* tileState = gfx_get_texture_tile(tile);
    uint8_t fmt = tileState->fmt;
    uint8_t siz = tileState->siz;
    bool uploadInPlace;

    /* A cache entry was fully validated when it was created. Probe before the
     * more expensive source checks so repeated static display-list loads can
     * reuse it immediately. Mutable sources and palettes still fall through
     * for an upload into their existing allocation. */
    if (gfx_texture_cache_lookup(tile, &rendering_state.textures[tile], rdp.loaded_texture[tile].addr,
                                 fmt, siz, false, &uploadInPlace)) {
        return;
    }

    if (rdp.loaded_texture[tile].shadow != NULL) {
        if (!uploadInPlace) {
            gfx_texture_cache_lookup(tile, &rendering_state.textures[tile], rdp.loaded_texture[tile].addr,
                                     fmt, siz, true, &uploadInPlace);
        }
        gfx_scegu_upload_shadow_mask(tile, rendering_state.textures[tile]->texture_id,
                                     rdp.loaded_texture[tile].shadow);
        return;
    }

#if GFX_PSP_GE
    gfx_validate_texture_source(tile, "import_texture");
    gfx_validate_texture_tile_dimensions(tile, "import_texture-dimensions");
#endif

    if (!uploadInPlace) {
        if (gfx_texture_cache_lookup(tile, &rendering_state.textures[tile], rdp.loaded_texture[tile].addr,
                                     fmt, siz, true, &uploadInPlace)) {
            return;
        }
    }
    
#if defined(TARGET_PSP)
    if (gfx_import_texture_on_me(tile)) {
        return;
    }
#endif

    //int t0 = get_time();
    if (fmt == G_IM_FMT_RGBA) {
        if (siz == G_IM_SIZ_16b) {
            import_texture_rgba16(tile);
        } else if (siz == G_IM_SIZ_32b) {
            import_texture_rgba32(tile);
        } else {
            abort();
        }
    } else if (fmt == G_IM_FMT_IA) {
        if (siz == G_IM_SIZ_4b) {
            import_texture_ia4(tile);
        } else if (siz == G_IM_SIZ_8b) {
            import_texture_ia8(tile);
        } else if (siz == G_IM_SIZ_16b) {
            import_texture_ia16(tile);
        } else {
            abort();
        }
    } else if (fmt == G_IM_FMT_CI) {
        if (siz == G_IM_SIZ_4b) {
            import_texture_ci4(tile);
        } else if (siz == G_IM_SIZ_8b) {
            import_texture_ci8(tile);
        } else {
            abort();
        }
    } else if (fmt == G_IM_FMT_I) {
        if (siz == G_IM_SIZ_4b) {
            import_texture_i4(tile);
        } else if (siz == G_IM_SIZ_8b) {
            import_texture_i8(tile);
        } else {
            abort();
        }
    } else {
        abort();
    }
    //int t1 = get_time();
    //printf("Time diff: %d\n", t1 - t0);
}

#if GFX_PSP_GE
static bool gfx_intensity_tint_texture_is_supported(int tile) {
    const TextureTileState* texture = gfx_get_texture_tile(tile);
    uint32_t width;
    uint32_t height;

    if ((texture->fmt != G_IM_FMT_I) ||
        ((texture->siz != G_IM_SIZ_4b) && (texture->siz != G_IM_SIZ_8b))) {
        return false;
    }

    if (!gfx_try_loaded_texture_dimensions(tile, &width, &height)) {
        gfx_texture_import_dimensions(tile, &width, &height);
    }

    return gfx_texture_tile_dimensions_fit_source(tile, width, height) &&
           gfx_texture_tile_dimensions_fit_import(tile, width, height);
}

static bool gfx_two_intensity_tint_textures_are_supported(void) {
    return gfx_intensity_tint_texture_is_supported(0) && gfx_intensity_tint_texture_is_supported(1);
}

#define GFX_INTENSITY_TINT_CACHE_SIZE 16
#define GFX_INTENSITY_TINT_CACHE_SINGLE_PRIM_LOD 0
#define GFX_INTENSITY_TINT_CACHE_TWO_PRIM_LOD 1
#define GFX_INTENSITY_TINT_CACHE_SINGLE_ENV_ALPHA 2

typedef struct GfxIntensityTintCacheEntry {
    const uint8_t* addr;
    uint32_t sourceSerial;
    uint32_t sourceSpan;
    uint32_t rowStride;
    uint32_t sizeBytes;
    uint32_t width;
    uint32_t height;
    struct RGBA inputPrimColor;
    struct RGBA inputEnvColor;
    struct RGBA outputPrimColor;
    struct RGBA outputEnvColor;
    uint8_t sourceNibbleOffset;
    uint8_t siz;
    uint8_t tintFactor;
    uint8_t mode;
    bool valid;
} GfxIntensityTintCacheEntry;

static GfxIntensityTintCacheEntry sIntensityTintCache[GFX_INTENSITY_TINT_CACHE_SIZE];
static uint8_t sIntensityTintCacheNext;

static bool gfx_intensity_tint_cache_lookup(uint8_t mode, uint8_t tintFactor, int tile, uint32_t width,
                                            uint32_t height, struct RGBA* primColor, struct RGBA* envColor) {
    const uint8_t* addr = rdp.loaded_texture[tile].addr;
    const uint32_t sourceSpan = gfx_texture_source_span_size(tile);
    const uint32_t sourceSerial = OotPsp_GetExternalAssetRangeSerial(addr, sourceSpan);

    if ((sourceSerial == 0) && OotPsp_IsRuntimeByteRange(addr, sourceSpan)) {
        return false;
    }

    for (uint32_t i = 0; i < GFX_INTENSITY_TINT_CACHE_SIZE; i++) {
        const GfxIntensityTintCacheEntry* entry = &sIntensityTintCache[i];

        if (entry->valid && (entry->mode == mode) && (entry->addr == addr) &&
            (entry->sourceSerial == sourceSerial) && (entry->sourceSpan == sourceSpan) &&
            (entry->rowStride == rdp.loaded_texture[tile].row_stride_bytes) &&
            (entry->sizeBytes == rdp.loaded_texture[tile].size_bytes) && (entry->width == width) &&
            (entry->height == height) &&
            (entry->sourceNibbleOffset == rdp.loaded_texture[tile].source_nibble_offset) &&
            (entry->siz == gfx_get_texture_tile(tile)->siz) && (entry->tintFactor == tintFactor) &&
            (entry->inputPrimColor.r == rdp.prim_color.r) &&
            (entry->inputPrimColor.g == rdp.prim_color.g) &&
            (entry->inputPrimColor.b == rdp.prim_color.b) &&
            (entry->inputEnvColor.r == rdp.env_color.r) &&
            (entry->inputEnvColor.g == rdp.env_color.g) &&
            (entry->inputEnvColor.b == rdp.env_color.b)) {
            *primColor = entry->outputPrimColor;
            *envColor = entry->outputEnvColor;
            return true;
        }
    }

    return false;
}

static void gfx_intensity_tint_cache_store(uint8_t mode, uint8_t tintFactor, int tile, uint32_t width,
                                           uint32_t height, const struct RGBA* primColor,
                                           const struct RGBA* envColor) {
    const uint8_t* addr = rdp.loaded_texture[tile].addr;
    const uint32_t sourceSpan = gfx_texture_source_span_size(tile);
    const uint32_t sourceSerial = OotPsp_GetExternalAssetRangeSerial(addr, sourceSpan);
    GfxIntensityTintCacheEntry* entry;

    if ((sourceSerial == 0) && OotPsp_IsRuntimeByteRange(addr, sourceSpan)) {
        return;
    }

    entry = &sIntensityTintCache[sIntensityTintCacheNext];
    sIntensityTintCacheNext = (sIntensityTintCacheNext + 1) % GFX_INTENSITY_TINT_CACHE_SIZE;
    entry->addr = addr;
    entry->sourceSerial = sourceSerial;
    entry->sourceSpan = sourceSpan;
    entry->rowStride = rdp.loaded_texture[tile].row_stride_bytes;
    entry->sizeBytes = rdp.loaded_texture[tile].size_bytes;
    entry->width = width;
    entry->height = height;
    entry->inputPrimColor = rdp.prim_color;
    entry->inputEnvColor = rdp.env_color;
    entry->outputPrimColor = *primColor;
    entry->outputEnvColor = *envColor;
    entry->sourceNibbleOffset = rdp.loaded_texture[tile].source_nibble_offset;
    entry->siz = gfx_get_texture_tile(tile)->siz;
    entry->tintFactor = tintFactor;
    entry->mode = mode;
    entry->valid = true;
}

static int32_t gfx_div_round_nearest_s64(int64_t numerator, int64_t denominator) {
    return numerator >= 0 ? (numerator + denominator / 2) / denominator
                          : -((-numerator + denominator / 2) / denominator);
}

static bool gfx_get_single_texture_tint_colors(uint8_t tintFactor, uint8_t cacheMode,
                                               struct RGBA* primColor, struct RGBA* envColor) {
    const TextureTileState* texture0 = gfx_get_texture_tile(0);
    uint64_t intensitySum = 0;
    uint64_t intensitySquaredSum = 0;
    int64_t colorSum[3] = { 0 };
    int64_t intensityColorSum[3] = { 0 };
    uint32_t width;
    uint32_t height;
    uint32_t texelCount;
    uint32_t rowBytes;

    if (!gfx_intensity_tint_texture_is_supported(0) ||
        !gfx_validate_texture_source(0, "single-texture-tint-texture0") ||
        !gfx_try_loaded_texture_dimensions(0, &width, &height) ||
        (height > (UINT32_MAX / width))) {
        return false;
    }

    if (gfx_intensity_tint_cache_lookup(cacheMode, tintFactor, 0, width, height, primColor, envColor)) {
        return true;
    }

    texelCount = width * height;
    rowBytes = gfx_texture_row_bytes(width + rdp.loaded_texture[0].source_nibble_offset, texture0->siz);

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = gfx_texture_row(0, y, rowBytes);

        for (uint32_t x = 0; x < width; x++) {
            const int32_t intensity = texture0->siz == G_IM_SIZ_4b
                                          ? gfx_texture_read_4b(0, x, row) * 0x11
                                          : gfx_read_texture_source_u8(row, x);

            intensitySum += intensity;
            intensitySquaredSum += intensity * intensity;
            for (uint32_t channel = 0; channel < 3; channel++) {
                const int32_t prim = ((const uint8_t*)&rdp.prim_color)[channel];
                const int32_t env = ((const uint8_t*)&rdp.env_color)[channel];
                int32_t combinedNumerator =
                    intensity * 256 + (intensity - prim) * tintFactor;

                combinedNumerator = combinedNumerator < 0 ? 0 :
                                    (combinedNumerator > 255 * 256 ? 255 * 256 : combinedNumerator);
                const int32_t combined = (combinedNumerator + 128) / 256;
                const int32_t color =
                    env + gfx_div_round_nearest_s64((int64_t)(prim - env) * combined, 255);

                colorSum[channel] += color;
                intensityColorSum[channel] += intensity * color;
            }
        }
    }

    const int64_t denominator =
        (int64_t)texelCount * intensitySquaredSum - (int64_t)intensitySum * intensitySum;
    if (denominator == 0) {
        return false;
    }

    *primColor = rdp.prim_color;
    *envColor = rdp.env_color;

    /*
     * These single-texture materials first calculate
     *
     *   TEXEL0 + (TEXEL0 - PRIMITIVE) * tintFactor
     *
     * using either PRIM_LOD_FRAC or ENV_ALPHA, then tint the result between ENVIRONMENT and PRIMITIVE. Fit the
     * GU's one-cycle tint endpoints to that result over the material's actual intensity distribution. Including
     * the RDP first-cycle clamp keeps bright highlights at their programmed PRIMITIVE color while restoring the
     * intended low-intensity endpoint.
     */
    for (uint32_t channel = 0; channel < 3; channel++) {
        const int64_t slopeNumerator =
            (int64_t)texelCount * intensityColorSum[channel] -
            (int64_t)intensitySum * colorSum[channel];
        const int64_t envNumerator =
            colorSum[channel] * (int64_t)intensitySquaredSum -
            (int64_t)intensitySum * intensityColorSum[channel];
        int32_t correctedEnv = gfx_div_round_nearest_s64(envNumerator, denominator);
        int32_t correctedPrim =
            gfx_div_round_nearest_s64(envNumerator + 255 * slopeNumerator, denominator);

        correctedPrim = correctedPrim < 0 ? 0 : (correctedPrim > 255 ? 255 : correctedPrim);
        correctedEnv = correctedEnv < 0 ? 0 : (correctedEnv > 255 ? 255 : correctedEnv);
        ((uint8_t*)primColor)[channel] = correctedPrim;
        ((uint8_t*)envColor)[channel] = correctedEnv;
    }

    gfx_intensity_tint_cache_store(cacheMode, tintFactor, 0, width, height, primColor, envColor);

    return true;
}

static bool gfx_get_two_texture_prim_lod_tint_colors(struct RGBA* primColor, struct RGBA* envColor) {
    const TextureTileState* texture0 = gfx_get_texture_tile(0);
    uint32_t width;
    uint32_t height;
    uint32_t rowBytes;
    uint64_t intensitySum = 0;
    uint32_t texelCount;
    uint8_t meanIntensity;

    if (!gfx_two_intensity_tint_textures_are_supported() ||
        !gfx_validate_texture_source(0, "two-prim-lod-tint-texture0")) {
        return false;
    }

    if (!gfx_try_loaded_texture_dimensions(0, &width, &height) ||
        !gfx_texture_tile_dimensions_fit_source(0, width, height) ||
        !gfx_texture_tile_dimensions_fit_import(0, width, height)) {
        gfx_validate_texture_tile_dimensions(0, "two-prim-lod-tint-texture0-dimensions");
        gfx_texture_import_dimensions(0, &width, &height);
    }
    if ((width == 0) || (height == 0) || (height > (UINT32_MAX / width))) {
        return false;
    }

    if (gfx_intensity_tint_cache_lookup(GFX_INTENSITY_TINT_CACHE_TWO_PRIM_LOD, rdp.prim_lod_frac, 0,
                                        width, height, primColor, envColor)) {
        return true;
    }

    texelCount = width * height;
    rowBytes = gfx_texture_row_bytes(width + rdp.loaded_texture[0].source_nibble_offset, texture0->siz);

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* row = gfx_texture_row(0, y, rowBytes);

        for (uint32_t x = 0; x < width; x++) {
            if (texture0->siz == G_IM_SIZ_4b) {
                intensitySum += gfx_texture_read_4b(0, x, row) * 0x11U;
            } else {
                intensitySum += gfx_read_texture_source_u8(row, x);
            }
        }
    }

    meanIntensity = (intensitySum + texelCount / 2) / texelCount;
    *primColor = rdp.prim_color;
    *envColor = rdp.env_color;

    /*
     * The two GU passes reproduce lerp(TEXEL0, TEXEL1, PRIM_LOD_FRAC), while this RDP first cycle is
     *
     *   TEXEL0 + (TEXEL1 - PRIMITIVE) * PRIM_LOD_FRAC
     *
     * Their difference is PRIM_LOD_FRAC * (TEXEL0 - PRIMITIVE). Fold TEXEL0's mean difference into both tint
     * endpoints. This preserves the animated two-texture detail without biasing the result toward the pale
     * PRIMITIVE endpoint.
     */
    for (uint32_t channel = 0; channel < 3; channel++) {
        const int32_t prim = ((const uint8_t*)&rdp.prim_color)[channel];
        const int32_t env = ((const uint8_t*)&rdp.env_color)[channel];
        const int64_t numerator =
            (int64_t)(prim - env) * (meanIntensity - prim) * rdp.prim_lod_frac;
        const int32_t denominator = 255 * 256;
        const int32_t correction = numerator >= 0 ? (numerator + denominator / 2) / denominator
                                                   : -((-numerator + denominator / 2) / denominator);
        int32_t correctedPrim = prim + correction;
        int32_t correctedEnv = env + correction;

        correctedPrim = correctedPrim < 0 ? 0 : (correctedPrim > 255 ? 255 : correctedPrim);
        correctedEnv = correctedEnv < 0 ? 0 : (correctedEnv > 255 ? 255 : correctedEnv);
        ((uint8_t*)primColor)[channel] = correctedPrim;
        ((uint8_t*)envColor)[channel] = correctedEnv;
    }

    gfx_intensity_tint_cache_store(GFX_INTENSITY_TINT_CACHE_TWO_PRIM_LOD, rdp.prim_lod_frac, 0, width,
                                   height, primColor, envColor);

    return true;
}

static bool gfx_flame_atlas_material_is_supported(void) {
    const TextureTileState* texture0 = gfx_get_texture_tile(0);
    const TextureTileState* texture1 = gfx_get_texture_tile(1);

    return (texture0->fmt == G_IM_FMT_I) && (texture0->siz == G_IM_SIZ_8b) &&
           (texture1->fmt == G_IM_FMT_I) && (texture1->siz == G_IM_SIZ_4b) &&
           (gfx_texture_import_width(0) == GFX_FLAME_ATLAS_FRAME_WIDTH) &&
           (gfx_texture_import_height(0) == GFX_FLAME_ATLAS_FRAME_HEIGHT) &&
           (gfx_texture_import_width(1) == GFX_FLAME_ATLAS_FRAME_WIDTH) &&
           (gfx_texture_import_height(1) == (GFX_FLAME_ATLAS_PHASE_STEP * GFX_FLAME_ATLAS_COLUMNS *
                                             GFX_FLAME_ATLAS_ROWS));
}

static void gfx_build_flame_atlas(FlameAtlasCacheEntry* entry) {
    const uint32_t texture0RowBytes = gfx_texture_row_bytes(GFX_FLAME_ATLAS_FRAME_WIDTH, G_IM_SIZ_8b);
    const uint32_t texture1RowBytes = gfx_texture_row_bytes(GFX_FLAME_ATLAS_FRAME_WIDTH, G_IM_SIZ_4b);
    uint8_t noiseSubtraction[16];

    /* The RDP expression is TEXEL0 + (TEXEL1 - 1) * PRIM_LOD_FRAC. Its fraction uses an 8-bit fixed-point
     * denominator, so precompute the only 16 possible I4 noise contributions rather than doing arithmetic for
     * every atlas texel. Thirty-two phases keep the scroll error within two source rows. */
    for (uint32_t noise = 0; noise < ARRAY_COUNTU(noiseSubtraction); noise++) {
        noiseSubtraction[noise] =
            (uint8_t)(((uint32_t)(0xFF - (noise * 0x11)) * entry->primLodFrac + 0x80) >> 8);
    }

    for (uint32_t phase = 0; phase < (GFX_FLAME_ATLAS_COLUMNS * GFX_FLAME_ATLAS_ROWS); phase++) {
        const uint32_t atlasX = (phase % GFX_FLAME_ATLAS_COLUMNS) * GFX_FLAME_ATLAS_FRAME_WIDTH;
        const uint32_t atlasY = (phase / GFX_FLAME_ATLAS_COLUMNS) * GFX_FLAME_ATLAS_FRAME_HEIGHT;
        const uint32_t texture1Offset = phase * GFX_FLAME_ATLAS_PHASE_STEP;

        for (uint32_t y = 0; y < GFX_FLAME_ATLAS_FRAME_HEIGHT; y++) {
            const uint8_t* texture0Row = gfx_texture_row(0, y, texture0RowBytes);
            const uint8_t* texture1Row =
                gfx_texture_row(1, (y - texture1Offset) & 0x7F, texture1RowBytes);
            uint8_t* atlasRow =
                &entry->pixels[(atlasY + y) * GFX_FLAME_ATLAS_WIDTH + atlasX];

            for (uint32_t x = 0; x < GFX_FLAME_ATLAS_FRAME_WIDTH; x++) {
                const uint8_t flame = gfx_read_texture_source_u8(texture0Row, x);
                const uint8_t noise = gfx_texture_read_4b(1, x, texture1Row);
                const uint8_t subtraction = noiseSubtraction[noise];

                atlasRow[x] = flame > subtraction ? flame - subtraction : 0;
            }
        }
    }
}

static bool gfx_prepare_flame_atlas(void) {
    FlameAtlasCacheEntry* entry = NULL;
    FlameAtlasCacheEntry* victim = &sFlameAtlasCache[0];

    for (uint32_t i = 0; i < ARRAY_COUNTU(sFlameAtlasCache); i++) {
        FlameAtlasCacheEntry* candidate = &sFlameAtlasCache[i];

        if (candidate->pixelsValid && (candidate->texture0Addr == rdp.loaded_texture[0].addr) &&
            (candidate->texture1Addr == rdp.loaded_texture[1].addr) &&
            (candidate->primLodFrac == rdp.prim_lod_frac)) {
            entry = candidate;
            break;
        }
        if (!candidate->pixelsValid ||
            (victim->pixelsValid && (candidate->lastUsed < victim->lastUsed))) {
            victim = candidate;
        }
    }

    /* Tile-size commands change for every flame. Source textures do not, so a cache hit stays at pointer
     * comparisons even when the Poe Collector's four souls alternate between three different face images. */
    if ((entry != NULL) && entry->textureValid) {
        entry->lastUsed = ++sFlameAtlasUseClock;
        sPreparedFlameAtlas = entry;
        return true;
    }

    if (!gfx_flame_atlas_material_is_supported() ||
        !gfx_validate_texture_source(0, "flame-atlas-texture0") ||
        !gfx_validate_texture_source(1, "flame-atlas-texture1")) {
        return false;
    }

    if (entry == NULL) {
        entry = victim;
    }

    gfx_flush();
    if (entry->textureId == 0) {
        unsigned int atlasBytes = GFX_FLAME_ATLAS_SIZE;
#ifdef TARGET_VITA
        atlasBytes *= 4;
#endif
        if (!texman_vram_space_available(atlasBytes) || !texman_texture_slot_available()) {
            gfx_texture_cache_clear();
        }
        entry->textureId = gfx_rapi->new_texture();
    } else {
        gfx_rapi->select_texture(0, entry->textureId);
    }

    if (!entry->pixelsValid || (entry->texture0Addr != rdp.loaded_texture[0].addr) ||
        (entry->texture1Addr != rdp.loaded_texture[1].addr) ||
        (entry->primLodFrac != rdp.prim_lod_frac)) {
        entry->texture0Addr = rdp.loaded_texture[0].addr;
        entry->texture1Addr = rdp.loaded_texture[1].addr;
        entry->primLodFrac = rdp.prim_lod_frac;
        gfx_build_flame_atlas(entry);
        entry->pixelsValid = true;
    }
    gfx_rapi->upload_texture(entry->pixels, GFX_FLAME_ATLAS_WIDTH, GFX_FLAME_ATLAS_HEIGHT, GU_PSM_T8);

    entry->textureValid = true;
    entry->lastUsed = ++sFlameAtlasUseClock;
    sPreparedFlameAtlas = entry;
    return true;
}
#endif

static inline void gfx_mark_tri_pipeline_dirty(void) {
    rendering_state.tri_pipeline_dirty = true;
}

static inline bool gfx_blend_cycle_uses_framebuffer(uint32_t other_mode_l, uint32_t m2a_shift, uint32_t m2b_shift) {
    uint32_t m2a = (other_mode_l >> m2a_shift) & 3;
    uint32_t m2b = (other_mode_l >> m2b_shift) & 3;

    return (m2a == G_BL_CLR_MEM) && ((m2b == G_BL_1MA) || (m2b == G_BL_1));
}

static inline bool gfx_blend_cycle_preserves_color(uint32_t other_mode_l, uint32_t m1a_shift,
                                                   uint32_t m1b_shift, uint32_t m2a_shift,
                                                   uint32_t m2b_shift) {
    return (((other_mode_l >> m1a_shift) & 3) == G_BL_CLR_BL) &&
           (((other_mode_l >> m1b_shift) & 3) == G_BL_0) &&
           (((other_mode_l >> m2a_shift) & 3) == G_BL_CLR_MEM) &&
           (((other_mode_l >> m2b_shift) & 3) == G_BL_1MA);
}

static inline float gfx_texture_shift_scale(uint8_t shift) {
    static const float scales[16] = {
        1.0f,       0.5f,       0.25f,      0.125f,
        0.0625f,    0.03125f,   0.015625f,  0.0078125f,
        0.00390625f, 0.001953125f, 0.0009765625f, 32.0f,
        16.0f,      8.0f,       4.0f,       2.0f,
    };

    return scales[shift & 0xF];
}

// The RDP clamps at the tile boundary before masking. When a tile spans
// several copies of one loaded image (owl feathers), the GE must repeat it.
static inline uint8_t gfx_tile_sampler_mode(uint8_t mode, uint8_t mask, uint16_t lo, uint16_t hi) {
    if ((mode & G_TX_CLAMP) && mask != G_TX_NOMASK && hi >= lo &&
        (hi - lo + 4) >= (2 << (mask + G_TEXTURE_IMAGE_FRAC))) {
        return mode & ~G_TX_CLAMP;
    }
    return mode;
}

static void gfx_prepare_texture_coord_state(struct TriPipelineState* state, int coordSlot, int textureSlot,
                                            bool linear_filter) {
    const TextureTileState* tileState = gfx_get_texture_tile(textureSlot);
    const float filter_bias = linear_filter ? 16.0f : 0.0f;
    const float shift_scale_s = gfx_texture_shift_scale(tileState->shifts);
    const float shift_scale_t = gfx_texture_shift_scale(tileState->shiftt);

    const float nominal_span_u = 8.0f * (tileState->lrs - tileState->uls + 4);
    const float nominal_span_v = 8.0f * (tileState->lrt - tileState->ult + 4);

    if (nominal_span_u == 0.0f || nominal_span_v == 0.0f) {
        return;
    }

    const float inv_nominal_span_u = 1.0f / nominal_span_u;
    const float inv_nominal_span_v = 1.0f / nominal_span_v;

    /* Reuse each reciprocal for scale and bias. PSP scalar floating-point
     * division is expensive, and this state is rebuilt for every material. */
    state->tex_u_scale[coordSlot] = shift_scale_s * inv_nominal_span_u;
    state->tex_v_scale[coordSlot] = shift_scale_t * inv_nominal_span_v;
    state->tex_u_bias[coordSlot] =
        (filter_bias - tileState->uls * 8.0f) * inv_nominal_span_u;
    state->tex_v_bias[coordSlot] =
        (filter_bias - tileState->ult * 8.0f) * inv_nominal_span_v;
    /* G_TX_NOMASK clamps at the tile edge; it does not fit the tile to the
     * primitive. The moon uses 128-texel UVs for a 64-texel tile, leaving the
     * rest of its quad transparent. Rescaling those UVs doubles its diameter. */
#if GFX_PSP_GE
    {
        const struct TextureHashmapNode* texture_node = rendering_state.textures[textureSlot];
        const uint32_t tile_width = (tileState->lrs - tileState->uls + 4) / 4;
        const uint32_t tile_height = (tileState->lrt - tileState->ult + 4) / 4;

        if (texture_node != NULL && tile_width != 0 && tile_height != 0) {
            if ((texture_node->upload_width != 0) && (texture_node->upload_width != tile_width)) {
                const float upload_width = texture_node->upload_width;
                const float u_factor = (float)tile_width / upload_width;

                state->tex_u_scale[coordSlot] *= u_factor;
                state->tex_u_bias[coordSlot] *= u_factor;
            }

            if ((texture_node->upload_height != 0) && (texture_node->upload_height != tile_height)) {
                const float upload_height = texture_node->upload_height;
                const float v_factor = (float)tile_height / upload_height;

                state->tex_v_scale[coordSlot] *= v_factor;
                state->tex_v_bias[coordSlot] *= v_factor;
            }

        }
    }
#endif
}

#if GFX_PSP_GE
static void gfx_prepare_flame_atlas_coord_state(struct TriPipelineState* state) {
    const TextureTileState* texture0 = gfx_get_texture_tile(0);
    const TextureTileState* texture1 = gfx_get_texture_tile(1);
    const float textureSpanU = 8.0f * (texture0->lrs - texture0->uls + 4);
    const float textureSpanV = 8.0f * (texture0->lrt - texture0->ult + 4);
    const uint32_t scrollPixels = (texture1->ult + 2) >> G_TEXTURE_IMAGE_FRAC;
    const uint32_t phase = ((scrollPixels + (GFX_FLAME_ATLAS_PHASE_STEP / 2)) /
                            GFX_FLAME_ATLAS_PHASE_STEP) &
                           ((GFX_FLAME_ATLAS_COLUMNS * GFX_FLAME_ATLAS_ROWS) - 1);
    const uint32_t atlasX = (phase % GFX_FLAME_ATLAS_COLUMNS) * GFX_FLAME_ATLAS_FRAME_WIDTH;
    const uint32_t atlasY = (phase / GFX_FLAME_ATLAS_COLUMNS) * GFX_FLAME_ATLAS_FRAME_HEIGHT;

    state->tex_u_scale[0] = (GFX_FLAME_ATLAS_FRAME_WIDTH - 1.0f) /
                            (GFX_FLAME_ATLAS_WIDTH * textureSpanU);
    state->tex_v_scale[0] = (GFX_FLAME_ATLAS_FRAME_HEIGHT - 1.0f) /
                            (GFX_FLAME_ATLAS_HEIGHT * textureSpanV);
    state->tex_u_bias[0] =
        (atlasX + 0.5f - (texture0->uls * 8.0f * (GFX_FLAME_ATLAS_FRAME_WIDTH - 1.0f) / textureSpanU)) /
        GFX_FLAME_ATLAS_WIDTH;
    state->tex_v_bias[0] =
        (atlasY + 0.5f - (texture0->ult * 8.0f * (GFX_FLAME_ATLAS_FRAME_HEIGHT - 1.0f) / textureSpanV)) /
        GFX_FLAME_ATLAS_HEIGHT;
}
#endif

static inline void gfx_prepare_color_multipliers(struct TriPipelineState* state) {
    /* White material factors are exact identities. Keeping these flags set
     * makes ordinary character skin/hair use the general per-vertex combiner
     * instead of the shade-copy loop, even though the tint changes nothing. */
    state->color_mul_env = rdp.combine_color_mul_env &&
        (rdp.env_color.r != 255 || rdp.env_color.g != 255 || rdp.env_color.b != 255);
    state->color_mul_prim = rdp.combine_color_mul_prim &&
        (rdp.prim_color.r != 255 || rdp.prim_color.g != 255 || rdp.prim_color.b != 255);
    state->alpha_mul_env = rdp.combine_alpha_mul_env && rdp.env_color.a != 255;
}

static void gfx_prepare_tri_pipeline_state(void) {
    if (!rendering_state.tri_pipeline_dirty) {
        return;
    }
    OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_PREPARE);

#if GFX_PSP_GE
    const bool flame_texture_atlas =
        rdp.combine_flame_texture_atlas && gfx_prepare_flame_atlas();
#else
    const bool flame_texture_atlas = false;
#endif
    /* Setup display lists often switch away from the flame combiner and back without drawing anything. Delay
     * this transition flush until a different path actually prepares geometry, allowing consecutive flames to
     * remain in one GU triangle batch. Their transforms, colors, and atlas phases are already per-vertex. */
    if (flame_texture_atlas != rendering_state.tri_pipeline.flame_texture_atlas) {
        gfx_flush();
    }
    /* The two-texture fallback is another property consumed by gfx_flush itself. Keep the prepared value until
     * geometry actually reaches the new combiner, just as the flame-atlas path does. This collapses material
     * setup display lists that switch the combiner several times without emitting triangles. */
    if (rdp.combine_two_texture_blend != rendering_state.tri_pipeline.two_texture_blend) {
        gfx_flush();
    }
    if ((rdp.combine_two_texture_blend_uses_prim_lod !=
         rendering_state.tri_pipeline.two_texture_blend_uses_prim_lod) ||
        (rdp.combine_two_texture_alpha_blend !=
         rendering_state.tri_pipeline.two_texture_alpha_blend)) {
        gfx_flush();
    }
    const bool backend_state_dirty = rendering_state.backend_state_dirty;
    bool depth_test = (rsp.geometry_mode & G_ZBUFFER) == G_ZBUFFER;
    if (backend_state_dirty || depth_test != rendering_state.depth_test) {
        gfx_flush();
        gfx_rapi->set_depth_test(depth_test);
        rendering_state.depth_test = depth_test;
    }

    bool z_upd = (rdp.other_mode_l & Z_UPD) == Z_UPD;
    if (backend_state_dirty || z_upd != rendering_state.depth_mask) {
        gfx_flush();
        gfx_rapi->set_depth_mask(z_upd);
        rendering_state.depth_mask = z_upd;
    }

    bool zmode_decal = (rdp.other_mode_l & ZMODE_DEC) == ZMODE_DEC;
    if (backend_state_dirty || zmode_decal != rendering_state.decal_mode) {
        gfx_flush();
        gfx_rapi->set_depth_bias(zmode_decal ? 32 : 0);
        rendering_state.decal_mode = zmode_decal;
    }

    if (backend_state_dirty || rdp.viewport_or_scissor_changed) {
        if (backend_state_dirty || memcmp(&rdp.viewport, &rendering_state.viewport, sizeof(rdp.viewport)) != 0) {
            gfx_flush();
            gfx_rapi->set_viewport(rdp.viewport.x, rdp.viewport.y, rdp.viewport.width, rdp.viewport.height);
            rendering_state.viewport = rdp.viewport;
        }
        if (backend_state_dirty || memcmp(&rdp.scissor, &rendering_state.scissor, sizeof(rdp.scissor)) != 0) {
            gfx_flush();
            gfx_rapi->set_scissor(rdp.scissor.x, rdp.scissor.y, rdp.scissor.width, rdp.scissor.height);
            rendering_state.scissor = rdp.scissor;
        }
        rdp.viewport_or_scissor_changed = false;
    }

    uint32_t cc_id = rdp.combine_mode;

    uint32_t alpha_compare = rdp.other_mode_l & (3 << G_MDSFT_ALPHACOMPARE);
    bool alpha_blend = (rdp.other_mode_l & FORCE_BL) &&
                       (gfx_blend_cycle_uses_framebuffer(rdp.other_mode_l, 22, 18) ||
                        gfx_blend_cycle_uses_framebuffer(rdp.other_mode_l, 20, 16));
    bool use_fog = (rdp.other_mode_l >> 30) == G_BL_CLR_FOG;
    bool texture_edge = (rdp.other_mode_l & CVG_X_ALPHA) == CVG_X_ALPHA;
    bool use_noise = alpha_compare == G_AC_DITHER;
    bool alpha_threshold = alpha_compare == G_AC_THRESHOLD;
    bool depth_only = z_upd && (rdp.other_mode_l & FORCE_BL) &&
                      gfx_blend_cycle_preserves_color(rdp.other_mode_l, 30, 26, 22, 18) &&
                      gfx_blend_cycle_preserves_color(rdp.other_mode_l, 28, 24, 20, 16);
    bool use_alpha = alpha_blend || texture_edge || (alpha_compare != G_AC_NONE);

    if (use_alpha) cc_id |= SHADER_OPT_ALPHA;
    if (use_fog) cc_id |= SHADER_OPT_FOG;
    if (texture_edge) cc_id |= SHADER_OPT_TEXTURE_EDGE;
    if (use_noise) cc_id |= SHADER_OPT_NOISE;
    if (alpha_threshold) cc_id |= SHADER_OPT_ALPHA_THRESHOLD;
    if (depth_only) cc_id |= SHADER_OPT_DEPTH_ONLY;

    if (!use_alpha) {
        cc_id &= ~0xfff000;
    }

    if (backend_state_dirty || !rendering_state.color_combiner_valid || rendering_state.color_combiner_id != cc_id) {
        rendering_state.color_combiner = gfx_lookup_or_create_color_combiner(cc_id);
        rendering_state.color_combiner_id = cc_id;
        rendering_state.color_combiner_valid = true;
    }

    struct ColorCombiner *comb = rendering_state.color_combiner;
    struct ShaderProgram *prg = comb->prg;
    struct RGBA textureTintPrimColor = rdp.prim_color;
    struct RGBA textureTintEnvColor = rdp.env_color;
    struct RGBA* textureBlendColor = &textureTintPrimColor;
    bool textureTintColorsCorrected = false;
    bool twoTextureUncompensatedAlpha = false;
#if GFX_PSP_GE
    twoTextureUncompensatedAlpha =
        rdp.combine_two_texture_blend && rdp.combine_two_texture_alpha_blend &&
        gfx_two_intensity_tint_textures_are_supported();
    if (rdp.combine_texture_tint_uses_prim_lod) {
        if (rdp.combine_two_texture_blend &&
            gfx_get_two_texture_prim_lod_tint_colors(&textureTintPrimColor, &textureTintEnvColor)) {
            textureTintColorsCorrected = true;
        } else if (!rdp.combine_two_texture_blend) {
            textureTintColorsCorrected = gfx_get_single_texture_tint_colors(
                rdp.prim_lod_frac, GFX_INTENSITY_TINT_CACHE_SINGLE_PRIM_LOD, &textureTintPrimColor,
                &textureTintEnvColor);
        }
    } else if (rdp.combine_texture_tint_uses_env_alpha && !rdp.combine_two_texture_blend) {
        textureTintColorsCorrected = gfx_get_single_texture_tint_colors(
            rdp.env_color.a, GFX_INTENSITY_TINT_CACHE_SINGLE_ENV_ALPHA, &textureTintPrimColor,
            &textureTintEnvColor);
    }
#endif
    if (comb->texture_blend_color_source == CC_ENV) {
        textureBlendColor = &textureTintEnvColor;
    }
    if (backend_state_dirty || prg != rendering_state.shader_program) {
        gfx_flush();
        gfx_rapi->unload_shader(backend_state_dirty ? NULL : rendering_state.shader_program);
        gfx_rapi->load_shader(prg);
        rendering_state.shader_program = prg;
    }
    if (backend_state_dirty || alpha_blend != rendering_state.alpha_blend) {
        gfx_flush();
        gfx_rapi->set_use_alpha(alpha_blend);
        rendering_state.alpha_blend = alpha_blend;
    }
    if (comb->texture_blend &&
        (backend_state_dirty || !rendering_state.texture_env_color_valid ||
         (rendering_state.texture_env_color.r != textureBlendColor->r) ||
         (rendering_state.texture_env_color.g != textureBlendColor->g) ||
         (rendering_state.texture_env_color.b != textureBlendColor->b))) {
        gfx_flush();
        /* GU_TFX_BLEND uses only the texture-environment RGB. Flame opacity is already emitted per vertex, so
         * changing primitive alpha (as every Poe trail element does) must not split the triangle batch. */
        gfx_rapi->set_texture_env_color(textureBlendColor->r, textureBlendColor->g, textureBlendColor->b, 0xFF);
        rendering_state.texture_env_color = *textureBlendColor;
        rendering_state.texture_env_color.a = 0xFF;
        rendering_state.texture_env_color_valid = true;
    }

    const bool used_textures[2] = {
        comb->used_textures[0],
        comb->used_textures[1] || rdp.combine_two_texture_blend,
    };
    const bool linear_filter = (rdp.other_mode_h & (3U << G_MDSFT_TEXTFILT)) != G_TF_POINT;
    const int active_texture = comb->active_texture;

    for (int i = 0; i < 2; i++) {
        if (used_textures[i] && !flame_texture_atlas) {
            const TextureTileState* tileState = gfx_get_texture_tile(i);

            if (rendering_state.textures[i] == NULL) {
                rdp.textures_changed[i] = true;
            }

            if (rdp.textures_changed[i]) {
                gfx_flush();
                import_texture(i);
                rdp.textures_changed[i] = false;
            }
            const uint8_t cms = gfx_tile_sampler_mode(tileState->cms, tileState->masks, tileState->uls, tileState->lrs);
            const uint8_t cmt = gfx_tile_sampler_mode(tileState->cmt, tileState->maskt, tileState->ult, tileState->lrt);
            if (backend_state_dirty ||
                linear_filter != rendering_state.textures[i]->linear_filter ||
                cms != rendering_state.textures[i]->cms ||
                cmt != rendering_state.textures[i]->cmt ||
                tileState->masks != rendering_state.textures[i]->masks ||
                tileState->maskt != rendering_state.textures[i]->maskt) {
                gfx_flush();
                gfx_rapi->set_sampler_parameters(i, linear_filter, cms, cmt,
                                                 tileState->masks, tileState->maskt);
                rendering_state.textures[i]->linear_filter = linear_filter;
                rendering_state.textures[i]->cms = cms;
                rendering_state.textures[i]->cmt = cmt;
                rendering_state.textures[i]->masks = tileState->masks;
                rendering_state.textures[i]->maskt = tileState->maskt;
            }
        }
    }

    if (flame_texture_atlas) {
#if GFX_PSP_GE
        const uint32_t atlasTextureId = sPreparedFlameAtlas->textureId;

        if (backend_state_dirty || (rendering_state.bound_texture_id != atlasTextureId) ||
            (rendering_state.bound_texture_tile != 0)) {
            gfx_flush();
            gfx_rapi->set_sampler_parameters(0, linear_filter, G_TX_CLAMP, G_TX_CLAMP,
                                             G_TX_NOMASK, G_TX_NOMASK);
            gfx_rapi->select_texture(0, atlasTextureId);
            rendering_state.bound_texture_id = atlasTextureId;
            rendering_state.bound_texture_tile = 0;
        }
#endif
    } else if ((active_texture >= 0) && (rendering_state.textures[active_texture] != NULL)) {
        const uint32_t textureId = rendering_state.textures[active_texture]->texture_id;

        if (backend_state_dirty || (rendering_state.bound_texture_id != textureId) ||
            (rendering_state.bound_texture_tile != active_texture)) {
            gfx_flush();
            gfx_rapi->select_texture(active_texture, textureId);
            rendering_state.bound_texture_id = textureId;
            rendering_state.bound_texture_tile = active_texture;
        }
    }

    struct TriPipelineState *state = &rendering_state.tri_pipeline;
    state->comb = comb;
    state->use_alpha = use_alpha;
    state->use_fog = use_fog;
    state->used_textures[0] = used_textures[0];
    state->used_textures[1] = used_textures[1];
    state->use_texture = used_textures[0] || used_textures[1];
    state->two_texture_blend = rdp.combine_two_texture_blend;
    state->two_texture_blend_uses_prim_lod = rdp.combine_two_texture_blend_uses_prim_lod;
    state->two_texture_alpha_blend = rdp.combine_two_texture_alpha_blend;
    state->arrow_glow = rdp.combine_arrow_glow;
    /* Texture-edge pixels become fully opaque after passing the alpha test.
     * When the base pass writes depth, GU_EQUAL already gives the fog pass the
     * exact same cutout mask. Sampling texture alpha again would attenuate fog
     * at bilinear-filtered silhouettes and leave visible seams around trees,
     * fences, and similar cards. Non-depth-writing cutouts and translucent
     * materials still need texture alpha to mask the separate fog pass. */
    state->fog_uses_texture_alpha =
        use_fog && comb->uses_texture_alpha && !(texture_edge && depth_test && z_upd);
    state->flame_texture_atlas = flame_texture_atlas;
    state->texture_tint_colors_corrected = textureTintColorsCorrected;
    state->two_texture_uncompensated_alpha = twoTextureUncompensatedAlpha;
    state->texture_tint_env_color = textureTintEnvColor;
    gfx_prepare_color_multipliers(state);
#if OOT_PSP_ME_RENDER
    state->simpleShade = comb->vertex_color_source[0] == CC_SHADE &&
        (!state->use_alpha || comb->vertex_color_source[1] == CC_SHADE) &&
        !state->texture_tint_colors_corrected && !state->color_mul_env && !state->color_mul_prim &&
        !state->alpha_mul_env && !state->two_texture_blend;
#endif
    for (int i = 0; i < 2; i++) {
        state->tex_u_scale[i] = 0.0f;
        state->tex_v_scale[i] = 0.0f;
        state->tex_u_bias[i] = 0.0f;
        state->tex_v_bias[i] = 0.0f;
    }
    if (state->use_texture) {
        int base_texture = state->two_texture_blend ? 0 : active_texture;

        if (base_texture < 0) {
            base_texture = used_textures[0] ? 0 : 1;
        }

        if (state->flame_texture_atlas) {
#if GFX_PSP_GE
            gfx_prepare_flame_atlas_coord_state(state);
#endif
        } else {
            gfx_prepare_texture_coord_state(state, 0, base_texture, linear_filter);
        }
        if (state->two_texture_blend && !state->flame_texture_atlas) {
            gfx_prepare_texture_coord_state(state, 1, 1, linear_filter);
        }
    }

    rendering_state.tri_pipeline_dirty = false;
    rendering_state.backend_state_dirty = false;
}

static inline float dot(const float a[3], const float b[3])
{
    return (a[0] * b[0]) + (a[1] * b[1]) + (a[2] * b[2]);
}

static uint8_t gfx_clamp_num_lights(uint32_t num_lights) {
    const uint32_t max_lights_with_ambient = MAX_LIGHTS + 1;

    if (num_lights == 0) return 1; // Always retain the ambient slot.
    return (num_lights > max_lights_with_ambient) ? max_lights_with_ambient : num_lights;
}

static uint32_t gfx_capture_lighting(void) {
    if (!sLightingStateDirty) return sCurrentLighting;
    struct GfxPspLighting state = {0};
    const uint32_t directionalCount = rsp.current_num_lights - 1;
    const uint8_t* ambient = rsp.current_lights[directionalCount].col;
    uint32_t selected = 0;

    /* Point lights have already been converted to actor-relative directions
     * and attenuated RGB by Lights_BindPoint. Rank that resulting energy,
     * preserving source order on ties. Never let a zero direction consume a
     * hardware slot. */
    for (uint32_t slot = 0; slot < GFX_PSP_MAX_LIGHTS; slot++) {
        uint32_t best = MAX_LIGHTS, energy = 0;
        for (uint32_t i = 0; i < directionalCount; i++) {
            const Light_t* light = &rsp.current_lights[i];
            const uint32_t candidate = light->col[0] + light->col[1] + light->col[2];
            if (!(selected & (1U << i)) && candidate > energy &&
                (light->dir[0] || light->dir[1] || light->dir[2])) {
                best = i;
                energy = candidate;
            }
        }
        if (best == MAX_LIGHTS) break;
        selected |= 1U << best;
        const Light_t* light = &rsp.current_lights[best];
        struct GfxPspDirectionalLight* dest = &state.lights[state.count++];
        for (int axis = 0; axis < 3; axis++) dest->direction[axis] = light->dir[axis];
        dest->color = light->col[0] | (light->col[1] << 8) | (light->col[2] << 16);
    }

    /* Preserve some energy from lights beyond the four GE slots. The mean
     * of max(0, N dot L) over a sphere is 1/4, so approximate those weaker
     * lights with a small ambient contribution rather than dropping them.
     * This is computed once per light set, never per vertex. */
    uint32_t ambientRgb[3] = {ambient[0], ambient[1], ambient[2]};
    for (uint32_t i = 0; i < directionalCount; i++) {
        const Light_t* light = &rsp.current_lights[i];
        if (!(selected & (1U << i)) && (light->dir[0] || light->dir[1] || light->dir[2])) {
            for (int axis = 0; axis < 3; axis++) ambientRgb[axis] += (light->col[axis] + 2) / 4;
        }
    }
    for (int axis = 0; axis < 3; axis++) {
        if (ambientRgb[axis] > 255) ambientRgb[axis] = 255;
    }
    state.ambient = ambientRgb[0] | (ambientRgb[1] << 8) | (ambientRgb[2] << 16) | 0xff000000U;

    for (uint32_t i = 1; i < MAX_VERTICES + 2; i++) {
        if (memcmp(&state, &sLightingStates[i], sizeof(state)) == 0) {
            sLightingStateDirty = false;
            return sCurrentLighting = i;
        }
    }
    bool used[MAX_VERTICES + 2] = {false};
    for (uint32_t i = 0; i < MAX_VERTICES; i++) used[rsp.loaded_vertices[i].lighting] = true;
    for (uint32_t i = 1; i < MAX_VERTICES + 2; i++) {
        if (!used[i]) {
            /* A batch retains a copy even when no RSP slot references its
             * snapshot. Invalidate its fast identity check before reuse. */
            if (sBatchLightingId == i) sBatchLightingId = 0;
            sLightingStates[i] = state;
            sLightingStateDirty = false;
            return sCurrentLighting = i;
        }
    }
    /* 64 live slots cannot retain all 65 snapshots. */
    assert(false);
    return 0;
}

static void calculate_normal_dir_scalar(const Light_t *light, float coeffs[3]) {
    float light_dir[3] = {
        light->dir[0] / 127.0f,
        light->dir[1] / 127.0f,
        light->dir[2] / 127.0f
    };
    const float (*matrix)[4] = rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1];
    float dot;

    coeffs[0] = light_dir[0] * matrix[0][0] + light_dir[1] * matrix[0][1] + light_dir[2] * matrix[0][2];
    coeffs[1] = light_dir[0] * matrix[1][0] + light_dir[1] * matrix[1][1] + light_dir[2] * matrix[1][2];
    coeffs[2] = light_dir[0] * matrix[2][0] + light_dir[1] * matrix[2][1] + light_dir[2] * matrix[2][2];

    dot = coeffs[0] * coeffs[0] + coeffs[1] * coeffs[1] + coeffs[2] * coeffs[2];
    if (dot > 0.00001f) {
        const float scale = 1.0f / sqrtf(dot);
        coeffs[0] *= scale;
        coeffs[1] *= scale;
        coeffs[2] *= scale;
    }
}

static void calculate_normal_dir(const Light_t *light, float coeffs[3]) {
#if defined(TARGET_PSP)
    if (OotPspMeRender_OnMe()) {
        calculate_normal_dir_scalar(light, coeffs);
        return;
    }
    const float (*matrix)[4] = rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1];
    const int32_t dirX = light->dir[0];
    const int32_t dirY = light->dir[1];
    const int32_t dirZ = light->dir[2];
    union {
        float value;
        uint32_t bits;
    } invDirScale = { 1.0f / 127.0f }, dot;

    /* Convert all three signed direction components and transform them in
     * parallel. The scalar path emitted three divides before the matrix
     * multiply; one vector scale produces the same normalized input. */
    __asm__ volatile(
        ".set push\n"
        ".set noreorder\n"
        "mtv %[dirX], S100\n"
        "mtv %[dirY], S101\n"
        "mtv %[dirZ], S102\n"
        "vi2f.s S100, S100, 0\n"
        "vi2f.s S101, S101, 0\n"
        "vi2f.s S102, S102, 0\n"
        "mtv %[invDirScale], S110\n"
        "vscl.t C100, C100, S110\n"
        "lv.q C000, 0(%[matrix])\n"
        "lv.q C010, 16(%[matrix])\n"
        "lv.q C020, 32(%[matrix])\n"
        "vdot.t S200, C000, C100\n"
        "vdot.t S201, C010, C100\n"
        "vdot.t S202, C020, C100\n"
        "vdot.t S210, C200, C200\n"
        "sv.s S200, 0(%[coeffs])\n"
        "sv.s S201, 4(%[coeffs])\n"
        "sv.s S202, 8(%[coeffs])\n"
        "mfv %[dot], S210\n"
        ".set pop\n"
        : [dot] "=r"(dot.bits)
        : [dirX] "r"(dirX), [dirY] "r"(dirY), [dirZ] "r"(dirZ),
          [invDirScale] "r"(invDirScale.bits), [matrix] "r"(matrix), [coeffs] "r"(coeffs)
        : "memory");

    if (dot.value > 0.00001f) {
        union {
            float value;
            uint32_t bits;
        } scale = { 1.0f / sqrtf(dot.value) };

        __asm__ volatile(
            ".set push\n"
            ".set noreorder\n"
            "lv.s S200, 0(%[coeffs])\n"
            "lv.s S201, 4(%[coeffs])\n"
            "lv.s S202, 8(%[coeffs])\n"
            "mtv %[scale], S210\n"
            "vscl.t C200, C200, S210\n"
            "sv.s S200, 0(%[coeffs])\n"
            "sv.s S201, 4(%[coeffs])\n"
            "sv.s S202, 8(%[coeffs])\n"
            ".set pop\n"
            :
            : [coeffs] "r"(coeffs), [scale] "r"(scale.bits)
            : "memory");
    }
#else
    calculate_normal_dir_scalar(light, coeffs);
#endif
}

static void gfx_matrix_mul(float res[4][4], const float a[4][4], const float b[4][4]) {
#if defined(TARGET_VITA)
    /* res can alias either operand. Read all of b before writing row zero. */
    const float32x4_t b0 = vld1q_f32(b[0]), b1 = vld1q_f32(b[1]), b2 = vld1q_f32(b[2]), b3 = vld1q_f32(b[3]);
    for (int row = 0; row < 4; row++) {
        float32x4_t r = vld1q_f32(a[row]);
        float32x4_t v = vmulq_lane_f32(b0, vget_low_f32(r), 0);
        v = vmlaq_lane_f32(v, b1, vget_low_f32(r), 1);
        v = vmlaq_lane_f32(v, b2, vget_high_f32(r), 0);
        v = vmlaq_lane_f32(v, b3, vget_high_f32(r), 1);
        vst1q_f32(res[row], v);
    }
#else
#if defined(TARGET_PSP)
    if (OotPspMeRender_OnMe()) {
#else
    {
#endif
        float out[4][4];

        for (int row = 0; row < 4; row++) {
            for (int col = 0; col < 4; col++) {
                out[row][col] = a[row][0] * b[0][col] + a[row][1] * b[1][col] + a[row][2] * b[2][col] +
                                a[row][3] * b[3][col];
            }
        }
        memcpy(res, out, sizeof(out));
        return;
    }
#if defined(TARGET_PSP)
    __asm__ volatile(
        "lv.q C000, 0(%[b])\n"
        "lv.q C010, 16(%[b])\n"
        "lv.q C020, 32(%[b])\n"
        "lv.q C030, 48(%[b])\n"
        "lv.q C100, 0(%[a])\n"
        "lv.q C110, 16(%[a])\n"
        "lv.q C120, 32(%[a])\n"
        "lv.q C130, 48(%[a])\n"
        "vscl.q C200, C000, S100\n"
        "vscl.q C210, C010, S101\n"
        "vadd.q C200, C200, C210\n"
        "vscl.q C210, C020, S102\n"
        "vadd.q C200, C200, C210\n"
        "vscl.q C210, C030, S103\n"
        "vadd.q C200, C200, C210\n"
        "sv.q C200, 0(%[res])\n"
        "vscl.q C200, C000, S110\n"
        "vscl.q C210, C010, S111\n"
        "vadd.q C200, C200, C210\n"
        "vscl.q C210, C020, S112\n"
        "vadd.q C200, C200, C210\n"
        "vscl.q C210, C030, S113\n"
        "vadd.q C200, C200, C210\n"
        "sv.q C200, 16(%[res])\n"
        "vscl.q C200, C000, S120\n"
        "vscl.q C210, C010, S121\n"
        "vadd.q C200, C200, C210\n"
        "vscl.q C210, C020, S122\n"
        "vadd.q C200, C200, C210\n"
        "vscl.q C210, C030, S123\n"
        "vadd.q C200, C200, C210\n"
        "sv.q C200, 32(%[res])\n"
        "vscl.q C200, C000, S130\n"
        "vscl.q C210, C010, S131\n"
        "vadd.q C200, C200, C210\n"
        "vscl.q C210, C020, S132\n"
        "vadd.q C200, C200, C210\n"
        "vscl.q C210, C030, S133\n"
        "vadd.q C200, C200, C210\n"
        "sv.q C200, 48(%[res])\n"
        :
        : [res] "r"(res), [a] "r"(a), [b] "r"(b)
        : "memory");
#endif
#endif
}

static inline void gfx_transform_vec4(float out[4], const float matrix[4][4], const float in[4]) {
    out[0] = (in[0] * matrix[0][0]) + (in[1] * matrix[1][0]) + (in[2] * matrix[2][0]) +
             (in[3] * matrix[3][0]);
    out[1] = (in[0] * matrix[0][1]) + (in[1] * matrix[1][1]) + (in[2] * matrix[2][1]) +
             (in[3] * matrix[3][1]);
    out[2] = (in[0] * matrix[0][2]) + (in[1] * matrix[1][2]) + (in[2] * matrix[2][2]) +
             (in[3] * matrix[3][2]);
    out[3] = (in[0] * matrix[0][3]) + (in[1] * matrix[1][3]) + (in[2] * matrix[2][3]) +
             (in[3] * matrix[3][3]);
}

static inline void gfx_upload_projection_matrix(const float matrix[4][4]) {
    if (sUploadedProjectionValid && memcmp(sUploadedProjection, matrix, sizeof(sUploadedProjection)) == 0) {
        return;
    }

    float geProjection[4][4] __attribute__((aligned(16)));
    memcpy(geProjection, matrix, sizeof(geProjection));
    /* Evaluate reversed depth directly: D = (W - Z) / (2 W). The normal
     * viewport expression subtracts nearly equal float24 values at distance,
     * letting road and terrain tessellations disagree by several depth units.
     * Form the small depth coefficients before GE command truncation. */
    for (size_t row = 0; row < 4; row++) {
        geProjection[row][2] = (matrix[row][3] - matrix[row][2]) * 0.5f;
        for (size_t col = 0; col < 4; col++) {
            uint32_t bits;
            memcpy(&bits, &geProjection[row][col], sizeof(bits));
            bits &= 0xFFFFFF00U; /* sceGuSetMatrix sends float bits >> 8. */
            memcpy(&geProjection[row][col], &bits, sizeof(bits));
        }
    }
    sceGuSetMatrix(GU_PROJECTION, (const ScePspFMatrix4*)geProjection);
    memcpy(sUploadedProjection, matrix, sizeof(sUploadedProjection));
    memcpy(sClipProjection, geProjection, sizeof(sClipProjection));
    /* CPU clipping and fog keep their N64 -W..W depth convention. Decode it
     * from the encoded GE operands, including the effective HUD adjustment. */
    for (size_t row = 0; row < 4; row++) {
        sClipProjection[row][2] = geProjection[row][3] - 2.0f * geProjection[row][2];
    }
    sUploadedProjectionValid = true;
}

static bool gfx_hud_anchor_enabled(void);

static inline bool gfx_should_adjust_projection(void) {
    // Stretch keeps the original world projection but preserves anchored HUD proportions.
    return sHudViewportFullscreen && (!sStretchWorld || gfx_hud_anchor_enabled());
}

static inline __attribute__((always_inline)) void gfx_apply_projection_matrix(void) {
    float projection[4][4];
    float anchorOffset = 0.0f;

    if (!gfx_should_adjust_projection()) {
        gfx_upload_projection_matrix(rsp.P_matrix);
        return;
    }

    memcpy(projection, rsp.P_matrix, sizeof(projection));
    if (gfx_hud_anchor_enabled()) {
        anchorOffset = sHudAnchorOffsetNdc;
    }
    for (size_t i = 0; i < 4; i++) {
        projection[i][0] = (projection[i][0] * sNdcAspectScale) +
                           (projection[i][3] * anchorOffset);
    }

    gfx_upload_projection_matrix(projection);
}

static void gfx_apply_modelview_matrix(void) {
    /*
     * F3DEX2 transforms vertices when SPVertex runs. Link's flexible limb display
     * lists rely on that: they load a few vertices under one segment-D matrix,
     * switch matrices, then emit triangles using both batches. Keep the PSP GU
     * model matrix at identity and store modelview-transformed positions per
     * loaded vertex so later matrix commands cannot retarget old vertices. The
     * rendering backend restores the identity model matrix once per frame.
     */
    rsp.lights_changed = true;
}

static inline void gfx_read_matrix(const int32_t* addr, float matrix[4][4]) {
#ifndef GBI_FLOATS
    // Original GBI where fixed point matrices are used
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j += 2) {
            int32_t int_part = addr[i * 2 + j / 2];
            uint32_t frac_part = addr[8 + i * 2 + j / 2];
            matrix[i][j] = (int32_t)((int_part & 0xffff0000) | (frac_part >> 16)) / 65536.0f;
            matrix[i][j + 1] = (int32_t)((int_part << 16) | (frac_part & 0xffff)) / 65536.0f;
        }
    }
#else
    // For a modified GBI where fixed point values are replaced with floats
    memcpy(matrix, addr, 16 * sizeof(float));
#endif

#if GFX_PSP_GE
    OotPspFrameInterpolation_Resolve(addr, matrix);
#endif
}

#if OOT_PSP_ME_RENDER
/* Pull each side plane back through the limb matrix. A sphere of radius r
 * is outside when the signed distance is below -r times the normal length.
 * Test the actual interpolated pose and projection on every pass. */
static GFX_DL_HANDLER bool gfx_flex_outside(unsigned count, uint32_t params) {
    unsigned extended = (params >> 16) & 255;
    float baseRadius = ((params >> 8) & 255) * 128;
    float extraRadius = (params >> 24) * 128;
    const int32_t* matrices = rsp.segments[13];
    const float (*p)[4] = sClipProjection;
    unsigned planes = 15;

    if (!count || !baseRadius || extended > count || (extended && !extraRadius) ||
        !gfx_native_range_contains((uintptr_t)matrices, count * sizeof(Mtx))) return false;
    for (unsigned limb = 0; limb < count; limb++) {
        float m[4][4] __attribute__((aligned(16)));
        float radius = limb + 1 == extended ? extraRadius : baseRadius;
        gfx_read_matrix(matrices + limb * 16, m);
        if (m[0][3] != 0 || m[1][3] != 0 || m[2][3] != 0 || m[3][3] != 1) return false;
        for (unsigned i = 0; i < 4; i++) {
            if (!(planes & (1u << i))) continue;
            unsigned col = i >> 1;
            float sign = (i & 1) ? -1.0f : 1.0f;
            float x = p[0][3] + sign * p[0][col];
            float y = p[1][3] + sign * p[1][col];
            float z = p[2][3] + sign * p[2][col];
            float w = p[3][3] + sign * p[3][col];
            float d = m[3][0]*x + m[3][1]*y + m[3][2]*z + w + 1.0f;
            float a = m[0][0]*x + m[0][1]*y + m[0][2]*z;
            float b = m[1][0]*x + m[1][1]*y + m[1][2]*z;
            float c = m[2][0]*x + m[2][1]*y + m[2][2]*z;
            if (!(d < 0 && d*d > radius*radius*(a*a + b*b + c*c))) planes &= ~(1u << i);
        }
        if (!planes) return false;
    }
    return true;
}
#endif

static GFX_DL_HANDLER void gfx_sp_matrix(uint8_t parameters, const int32_t *addr) {
    float matrix[4][4] __attribute__((aligned(16)));
#if GFX_PSP_GE
    /* Command operands are resolved to native PSP addresses by seg_addr(). */
    if (addr == NULL) {
        gfx_log_bad_data_source("matrix", addr, sizeof(Mtx));
        return;
    }
#endif
    gfx_read_matrix(addr, matrix);
    if (parameters & G_MTX_PROJECTION) {
        /*
         * Pending vertices still use the projection currently installed in the
         * backend. Submit them before replacing it. Model-view changes do not
         * need this: SPVertex has already transformed and lit those vertices.
         */
        gfx_flush();
        if (parameters & G_MTX_LOAD) {
            memcpy(rsp.P_matrix, matrix, sizeof(matrix));
        } else {
            gfx_matrix_mul(rsp.P_matrix, matrix, rsp.P_matrix);
        }
        gfx_apply_projection_matrix();
    } else { // G_MTX_MODELVIEW
        if ((parameters & G_MTX_PUSH) && rsp.modelview_matrix_stack_size < MODELVIEW_STACK_SIZE) {
            ++rsp.modelview_matrix_stack_size;
            memcpy(rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1], rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 2], sizeof(matrix));
        }
        if (parameters & G_MTX_LOAD) {
            memcpy(rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1], matrix, sizeof(matrix));
        } else {
            gfx_matrix_mul(rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1], matrix, rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1]);
        }
        gfx_apply_modelview_matrix();
    }
}

static void gfx_sp_pop_matrix(uint32_t count) {
    if (count == 0) {
        return;
    }

    while (count--) {
        if (rsp.modelview_matrix_stack_size > 1) {
            --rsp.modelview_matrix_stack_size;
        }
    }
    gfx_apply_modelview_matrix();
}

static float gfx_adjust_x_for_aspect_ratio(float x) {
    return x * sNdcAspectScale;
}

static float gfx_hud_anchor_direction(void) {
    if (sHudAnchor == OOT_PSP_HUD_ANCHOR_LEFT) {
        return -1.0f;
    }
    if (sHudAnchor == OOT_PSP_HUD_ANCHOR_RIGHT) {
        return 1.0f;
    }
    return 0.0f;
}

static bool gfx_hud_anchor_enabled(void) {
    return sHudAnchor != OOT_PSP_HUD_ANCHOR_NONE;
}

static inline float gfx_transform_clip_x(float x, float w) {
    if (gfx_should_adjust_projection()) {
        const float anchorOffset = gfx_hud_anchor_enabled() ? sHudAnchorOffsetNdc * w : 0.0f;
        return x * sNdcAspectScale + anchorOffset;
    }
    return x;
}

static void gfx_update_screen_metrics(void) {
    const float width = (float)gfx_current_dimensions.width;
    const float height = gfx_current_dimensions.height != 0 ? (float)gfx_current_dimensions.height : 1.0f;
    float margin = (width - (height * (4.0f / 3.0f))) * 0.5f;

#if GFX_PSP_GE
    sStretchWorld = OotPspVideo_IsStretchActive();
#endif
    gfx_current_dimensions.aspect_ratio = width / height;
    sNdcAspectScale = width != 0.0f ? (height * (4.0f / 3.0f)) / width : 1.0f;

    if (margin < 0.0f) {
        margin = 0.0f;
    }
    sWidescreenMarginPixels = margin;
    sHudAnchorOffsetPixels = gfx_hud_anchor_direction() * sWidescreenMarginPixels;
    sHudAnchorOffsetNdc = width != 0.0f ? 2.0f * sHudAnchorOffsetPixels / width : 0.0f;
}

static float gfx_widescreen_margin_pixels(void) {
    return sWidescreenMarginPixels;
}

static float gfx_hud_anchor_offset_pixels(void) {
    return sHudAnchorOffsetPixels;
}

struct ShaderProgram {
    bool enabled;
    uint32_t shader_id;
    struct CCFeatures cc;
    int mix;
    bool texture_used[2];
    int texture_ord[2];
    int num_inputs;
};

#ifndef OOT_PSP_NATIVE_MESH_ENTRIES
#define OOT_PSP_NATIVE_MESH_ENTRIES 8
#endif
#if GFX_PSP_GE && defined(F3DEX_GBI_2) && OOT_PSP_NATIVE_MESH_ENTRIES > 0
static void gfx_native_forget(uint64_t mask);
static void gfx_native_materialize(uint64_t mask);
#else
#define gfx_native_forget(mask) ((void)0)
#define gfx_native_materialize(mask) ((void)0)
#endif

static bool gfx_lift_floor_decal(struct LoadedVertex* v, const float projection[4][4]) {
    const float nx = v->normal[0], ny = v->normal[1], nz = v->normal[2];
    const float lengthSq = nx * nx + ny * ny + nz * nz;
    /* Terrain paths are upward-facing lit decals. A fixed one-world-unit
     * separation covers the measured half-unit mesh rounding while avoiding
     * a screen-depth offset that grows into several world units at distance. */
    if (!(ny > 0.0f && ny * ny > 0.25f * lengthSq)) return false;
    const float scale = 1.0f / sqrtf(lengthSq);
    const float dx = nx * scale, dy = ny * scale, dz = nz * scale;
    v->x += dx;
    v->y += dy;
    v->z += dz;
    /* Update the CPU clip coordinates before clipping. GU projects the same
     * displaced positions, so screen-edge intersections remain consistent. */
    v->_x += dx * projection[0][0] + dy * projection[1][0] + dz * projection[2][0];
    v->_y += dx * projection[0][1] + dy * projection[1][1] + dz * projection[2][1];
    v->_z += dx * projection[0][2] + dy * projection[1][2] + dz * projection[2][2];
    v->_w += dx * projection[0][3] + dy * projection[1][3] + dz * projection[2][3];
    return true;
}

#if OOT_PSP_ME_RENDER
/* Affine models in the normal lit, fogged world path have a constant model W.
 * Keep the model/clip sums in the same order as the general transformation. */
static GFX_DL_HANDLER void gfx_me_world_vertices(struct LoadedVertex* restrict d, const Vtx* src,
                                                unsigned count, const struct GfxVfpuTransformState* state,
                                                uint32_t lighting) {
    const float (*m)[4] = state->model;
    const float (*p)[4] = state->projection;
    const uint32_t scaleS = rsp.texture_scaling_factor.s;
    const uint32_t scaleT = rsp.texture_scaling_factor.t;
    for (; count; --count, ++d, ++src) {
        const Vtx_t* v = &src->v;
        float x = v->ob[0], y = v->ob[1], z = v->ob[2];
        float ax = x*m[0][0] + y*m[1][0] + z*m[2][0] + m[3][0];
        float ay = x*m[0][1] + y*m[1][1] + z*m[2][1] + m[3][1];
        float az = x*m[0][2] + y*m[1][2] + z*m[2][2] + m[3][2];
        float cx = ax*p[0][0] + ay*p[1][0] + az*p[2][0] + p[3][0];
        float cy = ax*p[0][1] + ay*p[1][1] + az*p[2][1] + p[3][1];
        float cz = ax*p[0][2] + ay*p[1][2] + az*p[2][2] + p[3][2];
        float cw = ax*p[0][3] + ay*p[1][3] + az*p[2][3] + p[3][3];
        float fog = cw > 0 ? cz / cw * state->fog_mul + state->fog_offset : 0;
        d->x = ax;
        d->y = ay;
        d->z = az;
        d->w = cw;
        d->_x = cx;
        d->_y = cy;
        d->_z = cz;
        d->_w = cw;
        d->u = (int16_t)((v->tc[0] * scaleS) >> 16);
        d->v = (int16_t)((v->tc[1] * scaleT) >> 16);
        d->color = (struct RGBA){255, 255, 255, v->cn[3]};
        d->fog_alpha = (uint8_t)(int32_t)(fog < 0 ? 0 : fog > 255 ? 255 : fog);
        d->decal_lifted = 0;
        d->clip_rej = (cx < -cw ? X_POS : 0) | (cx > cw ? X_NEG : 0) |
                      (cy < -cw ? Y_POS : 0) | (cy > cw ? Y_NEG : 0) |
                      (cz < -cw ? Z_POS : 0) | (cz > cw ? Z_NEG : 0);
        const float nx = (int8_t)v->cn[0], ny = (int8_t)v->cn[1], nz = (int8_t)v->cn[2];
        for (int i = 0; i < 3; i++) {
            d->normal[i] = nx*m[0][i] + ny*m[1][i] + nz*m[2][i];
        }
        d->lighting = lighting;
    }
}
#endif

static bool gfx_sp_vertex(size_t n_vertices, size_t dest_index, const Vtx *vertices) {
#if !GFX_PSP_GE
    float temp_vec[4] __attribute__((aligned(16)));
    float model_vec[4] __attribute__((aligned(16)));
    float proj_vec[4] __attribute__((aligned(16)));
#endif
    const uint32_t geometryMode = rsp.geometry_mode;
    uint32_t lighting = 0;
#if GFX_PSP_GE
    if (n_vertices == 0) {
        return true;
    }

    if ((dest_index >= MAX_VERTICES) || (n_vertices > (MAX_VERTICES - dest_index))) {
        gfx_log_bad_data_source("vertex-count", vertices, n_vertices * sizeof(Vtx));
        return false;
    }

    /* Command operands are resolved to native PSP addresses by seg_addr(). */
    if (vertices == NULL) {
        gfx_log_bad_data_source("vertex", vertices, n_vertices * sizeof(Vtx));
        return false;
    }

    gfx_native_forget((UINT64_MAX >> (64 - n_vertices)) << dest_index);

    if (geometryMode & G_LIGHTING) lighting = gfx_capture_lighting();

    {
        const struct GfxVfpuTransformState transformState = {
            rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1],
            sClipProjection,
            rsp.fog_mul * sFogProjection.scale,
            rsp.fog_offset + rsp.fog_mul * sFogProjection.offset,
            (geometryMode & G_FOG) != 0,
            (geometryMode & G_LIGHTING) != 0,
        };

#if OOT_PSP_ME_RENDER
        /* Let the scalar path finish each vertex while it is still hot. */
        if (OotPspMeRender_OnMe() && !(geometryMode & G_TEXTURE_GEN) &&
            (rdp.other_mode_l & ZMODE_DEC) != ZMODE_DEC) {
            const float (*m)[4] = transformState.model;
            if (transformState.lighting_enabled && transformState.fog_enabled &&
                m[0][3] == 0 && m[1][3] == 0 && m[2][3] == 0 && m[3][3] == 1) {
                gfx_me_world_vertices(&rsp.loaded_vertices[dest_index], vertices, n_vertices, &transformState, lighting);
                return true;
            }
            const uint32_t scaleS = rsp.texture_scaling_factor.s;
            const uint32_t scaleT = rsp.texture_scaling_factor.t;
            for (size_t i = 0; i < n_vertices; ++i) {
                struct LoadedVertex* d = &rsp.loaded_vertices[dest_index + i];
                const Vtx_t* v = &vertices[i].v;
                gfx_transform_vertices_scalar(d, &vertices[i], 1, &transformState);
                d->lighting = lighting;
                d->decal_lifted = 0;
                d->w = d->_w;
                d->u = (int16_t)((v->tc[0] * scaleS) >> 16);
                d->v = (int16_t)((v->tc[1] * scaleT) >> 16);
                if (geometryMode & G_LIGHTING) {
                    d->color.r = d->color.g = d->color.b = 255;
                } else {
                    memcpy(&d->color, v->cn, sizeof(d->color));
                }
                d->clip_rej = (d->_x < -d->_w ? X_POS : 0) | (d->_x > d->_w ? X_NEG : 0) |
                              (d->_y < -d->_w ? Y_POS : 0) | (d->_y > d->_w ? Y_NEG : 0) |
                              (d->_z < -d->_w ? Z_POS : 0) | (d->_z > d->_w ? Z_NEG : 0);
            }
            return true;
        }
#endif
        gfx_transform_vertices(&rsp.loaded_vertices[dest_index], vertices, n_vertices, &transformState);
    }
#endif
    if ((geometryMode & G_LIGHTING) && (geometryMode & G_TEXTURE_GEN) && rsp.lights_changed) {
        static const Light_t lookat_x = {{0, 0, 0}, 0, {0, 0, 0}, 0, {127, 0, 0}, 0};
        static const Light_t lookat_y = {{0, 0, 0}, 0, {0, 0, 0}, 0, {0, 127, 0}, 0};

        calculate_normal_dir(&lookat_x, rsp.current_lookat_coeffs[0]);
        calculate_normal_dir(&lookat_y, rsp.current_lookat_coeffs[1]);
        rsp.lights_changed = false;
    }

#ifdef TARGET_PSP
    const uint8_t* effectAlpha = OotTexture_GetVertexAlpha(vertices, n_vertices);
#endif
    for (size_t i = 0; i < n_vertices; i++, dest_index++) {
        const Vtx_t *v = &vertices[i].v;
        const Vtx_tn *vn = &vertices[i].n;
        struct LoadedVertex *d = &rsp.loaded_vertices[dest_index];
        d->lighting = lighting;
        d->decal_lifted = 0;

#if GFX_PSP_GE
        if ((rdp.other_mode_l & ZMODE_DEC) == ZMODE_DEC &&
            (geometryMode & G_LIGHTING) && !(geometryMode & G_TEXTURE_GEN)) {
            d->decal_lifted = gfx_lift_floor_decal(d, sClipProjection);
        }
        float w = d->_w;
        /* sClipProjection already contains the effective aspect/anchor adjustment. */
        float x = d->_x;
        const float y = d->_y;
        const float z = d->_z;
#else
        temp_vec[0] = v->ob[0];
        temp_vec[1] = v->ob[1];
        temp_vec[2] = v->ob[2];
        temp_vec[3] = 1.0f;

        gfx_transform_vec4(model_vec, rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1], temp_vec);
        gfx_transform_vec4(proj_vec, rsp.P_matrix, model_vec);

        float w = proj_vec[3];
        float x = gfx_transform_clip_x(proj_vec[0], w);
        const float y = proj_vec[1];
        const float z = proj_vec[2];
#endif

        short U = v->tc[0] * rsp.texture_scaling_factor.s >> 16;
        short V = v->tc[1] * rsp.texture_scaling_factor.t >> 16;
        
        if (geometryMode & G_LIGHTING) {
            /* GE supplies shade RGB. CPU combiner multiplication below now
             * produces the material tint, rather than a prelit color. */
            d->color.r = d->color.g = d->color.b = 255;
            
            if (geometryMode & G_TEXTURE_GEN) {
                float dotx = 0, doty = 0;
                dotx += vn->n[0] * rsp.current_lookat_coeffs[0][0];
                dotx += vn->n[1] * rsp.current_lookat_coeffs[0][1];
                dotx += vn->n[2] * rsp.current_lookat_coeffs[0][2];
                doty += vn->n[0] * rsp.current_lookat_coeffs[1][0];
                doty += vn->n[1] * rsp.current_lookat_coeffs[1][1];
                doty += vn->n[2] * rsp.current_lookat_coeffs[1][2];
                
                U = (int32_t)((dotx * (1.0f / 127.0f) + 1.0f) * 0.25f * rsp.texture_scaling_factor.s);
                V = (int32_t)((doty * (1.0f / 127.0f) + 1.0f) * 0.25f * rsp.texture_scaling_factor.t);
            }
        } else {
            d->color.r = v->cn[0];
            d->color.g = v->cn[1];
            d->color.b = v->cn[2];
        }
        
        d->u = U;
        d->v = V;
        
        // Trivial clip rejection. Accumulate in a register so the PSP path
        // writes the loaded vertex once instead of load/OR/store per plane.
        uint32_t clipRej = 0;
        if (x < -w) clipRej |= X_POS;
        if (x > w) clipRej |= X_NEG;
        if (y < -w) clipRej |= Y_POS;
        if (y > w) clipRej |= Y_NEG;
        if (z < -w) clipRej |= Z_POS;
        if (z > w) clipRej |= Z_NEG;
        d->clip_rej = clipRej;

#if !GFX_PSP_GE
        d->x = model_vec[0];
        d->y = model_vec[1];
        d->z = model_vec[2];
#endif
        d->w = w;

        d->_x = x;
        d->_y = y;
        d->_z = z;
        d->_w = w;

#if !GFX_PSP_GE
#ifdef TARGET_PSP
        d->color.a = effectAlpha ? effectAlpha[i] : v->cn[3];
#else
        d->color.a = v->cn[3];
#endif
#endif
    }

    return true;
}

#if defined(TARGET_PSP)
/* A full N64 viewport can still be a centered JPEG room or a pillarboxed
 * image. Only let the GE handle overhangs at the physical display edges. */
static inline bool gfx_can_use_guard_band(const struct XYWidthHeight* viewport,
                                          const struct XYWidthHeight* scissor) {
    /* Depthless skybox tiles share edges. Mixing clipped and unclipped
     * triangles can make the GE round those edges to different pixels. */
    return (rsp.geometry_mode & G_ZBUFFER) && sFullDisplay && viewport->x == 0 && viewport->y == 0 &&
           viewport->width == gfx_current_dimensions.width && viewport->height == gfx_current_dimensions.height &&
           scissor->x == 0 && scissor->y == 0 && scissor->width == viewport->width &&
           scissor->height == viewport->height && sClipProjection[2][3] != 0.0f;
}
#endif

static bool gfx_sp_cull_display_list(uint32_t firstVertex, uint32_t lastVertex) {
    uint8_t commonClipPlanes = CLIP_TEST_FLAGS;

    if ((firstVertex >= MAX_VERTICES) || (lastVertex >= MAX_VERTICES) ||
        (firstVertex > lastVertex)) {
        return false;
    }

    gfx_native_materialize((UINT64_MAX >> (63 - lastVertex + firstVertex)) << firstVertex);

    /* G_CULLDL ends the current display list when every bounding-volume
     * vertex lies outside the same side of the view frustum. SPVertex has
     * already recorded those six homogeneous clip-plane tests in clip_rej. */
    for (uint32_t i = firstVertex; i <= lastVertex; i++) {
        commonClipPlanes &= rsp.loaded_vertices[i].clip_rej;
    }

    return commonClipPlanes != 0;
}

#if GFX_PSP_GE && defined(F3DEX_GBI_2)
static __attribute__((noinline, no_instrument_function)) void *seg_addr(uintptr_t w1);

static bool gfx_decode_vertex_cmd_f3dex2(uint32_t w0, uint32_t* n, uint32_t* destIndex) {
    const uint32_t count = (w0 >> 12) & 0xFF;
    const uint32_t end = (w0 >> 1) & 0x7F;

    if (((w0 & 0x00F00F01U) != 0) || (count == 0) || (count > MAX_VERTICES) || (end > MAX_VERTICES) ||
        (end < count)) {
        return false;
    }

    *n = count;
    *destIndex = end - count;
    return true;
}

static GFX_DL_HANDLER bool gfx_sp_vertex_f3dex2(uint32_t w0, uintptr_t rawAddr) {
    uint32_t n;
    uint32_t destIndex;

    if (!gfx_decode_vertex_cmd_f3dex2(w0, &n, &destIndex)) {
        n = (w0 >> 12) & 0xFF;
        gfx_log_bad_data_source("vertex-cmd", (const void*)rawAddr, n * sizeof(Vtx));
        return false;
    }

    return gfx_sp_vertex(n, destIndex, seg_addr(rawAddr));
}
#endif

#if GFX_PSP_GE
static inline __attribute__((always_inline)) float gfx_triangle_cross_homogeneous_vfpu(
    const struct LoadedVertex* v1, const struct LoadedVertex* v2, const struct LoadedVertex* v3) {
    union {
        uint32_t bits;
        float value;
    } cross;

#if defined(TARGET_PSP)
    if (OotPspMeRender_OnMe()) {
#else
    {
#endif
        const float ax = v1->_x * v2->_w - v2->_x * v1->_w;
        const float ay = v1->_y * v2->_w - v2->_y * v1->_w;
        const float bx = v3->_x * v2->_w - v2->_x * v3->_w;
        const float by = v3->_y * v2->_w - v2->_y * v3->_w;

        return ax * by - ay * bx;
    }

#if defined(TARGET_PSP)
    /* Each source vector is (_x, _y, _z, _w).  Compute the 2D determinant
     * after homogeneous projection without scalar divides. */
    __asm__ volatile(
        ".set push\n"
        ".set noreorder\n"
        "lv.q C000, 16(%[v1])\n"
        "lv.q C010, 16(%[v2])\n"
        "lv.q C020, 16(%[v3])\n"
        "vscl.p C100, C000, S013\n"
        "vscl.p C110, C010, S003\n"
        "vsub.p C100, C100, C110\n"
        "vscl.p C110, C020, S013\n"
        "vscl.p C120, C010, S023\n"
        "vsub.p C110, C110, C120\n"
        "vdet.p S120, C100, C110\n"
        "mfv %[cross], S120\n"
        ".set pop\n"
        : [cross] "=r"(cross.bits)
        : [v1] "r"(v1), [v2] "r"(v2), [v3] "r"(v3)
        : "memory");

    return cross.value;
#endif
}
#endif

#if defined(F3DEX_GBI_2) || defined(F3DEX_GBI) || defined(F3DLP_GBI)
#define GFX_TRI_INDEX_DIVISOR 2
#else
#define GFX_TRI_INDEX_DIVISOR 10
#endif

static inline __attribute__((always_inline)) void gfx_emit_simple_base_vertex(
    psp_fast_t* out, const struct LoadedVertex* vertex, bool textured,
    float uScale, float vScale, float uBias, float vBias) {
    out->u = textured ? vertex->u * uScale + uBias : 0.0f;
    out->v = textured ? vertex->v * vScale + vBias : 0.0f;
    out->color = vertex->color;
    memcpy(out->normal, vertex->normal, sizeof(out->normal));
    out->x = vertex->x;
    out->y = vertex->y;
    out->z = vertex->z;
}

static void gfx_initialize_fog_prefix(const struct TriPipelineState* state, size_t count) {
    /* Earlier polygons in this batch had zero fog in both passes. If a later
     * polygon makes fog visible, reconstruct their transparent overlay from
     * the base vertices once. Entirely clear batches never build this stream. */
    struct RGBA color = rdp.fog_color;
    color.a = 0;
    if (state->fog_uses_texture_alpha) {
        psp_fog_textured_t* fog = buf_vbo_fog.textured;
        for (size_t i = 0; i < count; i++) {
            fog[i].u = buf_vbo[i].u;
            fog[i].v = buf_vbo[i].v;
            fog[i].color = color;
            fog[i].x = buf_vbo[i].x;
            fog[i].y = buf_vbo[i].y;
            fog[i].z = buf_vbo[i].z;
        }
    } else {
        psp_fog_color_t* fog = buf_vbo_fog.color;
        for (size_t i = 0; i < count; i++) {
            fog[i].color = color;
            fog[i].x = buf_vbo[i].x;
            fog[i].y = buf_vbo[i].y;
            fog[i].z = buf_vbo[i].z;
        }
    }
    if (state->two_texture_blend && state->two_texture_alpha_blend) {
        memset(buf_vbo_fog_tex1_alpha, 0, count);
    }
}

static GFX_DL_HANDLER bool gfx_emit_simple_vertices(struct LoadedVertex* const* vertices, size_t count,
                                     const struct TriPipelineState* state) {
    const struct ColorCombiner* comb = state->comb;
    psp_fast_t* output;
    const float uScale = state->tex_u_scale[0], vScale = state->tex_v_scale[0];
    const float uBias = state->tex_u_bias[0], vBias = state->tex_v_bias[0];

    if (comb->vertex_color_source[0] != CC_SHADE ||
        (state->use_alpha && comb->vertex_color_source[1] != CC_SHADE) ||
        state->texture_tint_colors_corrected || state->color_mul_env || state->color_mul_prim ||
        state->alpha_mul_env || state->two_texture_blend) {
        return false;
    }

    /* Decode the material once for this polygon. Common shade batches avoid
     * combiner switches and optional effect tests at every output vertex. */
    output = &buf_vbo[buf_num_vert];
    if (state->use_texture) {
        for (size_t i = 0; i < count; i++) {
            gfx_emit_simple_base_vertex(output + i, vertices[i], true, uScale, vScale, uBias, vBias);
        }
    } else {
        for (size_t i = 0; i < count; i++) {
            gfx_emit_simple_base_vertex(output + i, vertices[i], false, uScale, vScale, uBias, vBias);
        }
    }
    bool emitFog = state->use_fog && sBatchHasVisibleFog;
    if (state->use_fog && !emitFog) {
        for (size_t i = 0; i < count; i++) {
            const struct LoadedVertex* vertex = vertices[i];
            const uint8_t alpha = state->use_alpha
                ? gfx_color_mul_channel(vertex->fog_alpha, vertex->color.a) : vertex->fog_alpha;
            if (alpha != 0) {
                gfx_initialize_fog_prefix(state, buf_num_vert);
                emitFog = true;
                break;
            }
        }
    }
    if (emitFog) {
        const struct RGBA color = rdp.fog_color;
        uint8_t visibleAlpha = 0;

        if (state->fog_uses_texture_alpha) {
            psp_fog_textured_t* fog = &buf_vbo_fog.textured[buf_num_vert];
            for (size_t i = 0; i < count; i++) {
                const struct LoadedVertex* vertex = vertices[i];
                const uint8_t alpha = state->use_alpha
                    ? gfx_color_mul_channel(vertex->fog_alpha, vertex->color.a) : vertex->fog_alpha;
                fog[i].u = output[i].u;
                fog[i].v = output[i].v;
                fog[i].color = color;
                fog[i].color.a = alpha;
                fog[i].x = vertex->x;
                fog[i].y = vertex->y;
                fog[i].z = vertex->z;
                visibleAlpha |= alpha;
            }
        } else {
            psp_fog_color_t* fog = &buf_vbo_fog.color[buf_num_vert];
            for (size_t i = 0; i < count; i++) {
                const struct LoadedVertex* vertex = vertices[i];
                const uint8_t alpha = state->use_alpha
                    ? gfx_color_mul_channel(vertex->fog_alpha, vertex->color.a) : vertex->fog_alpha;
                fog[i].color = color;
                fog[i].color.a = alpha;
                fog[i].x = vertex->x;
                fog[i].y = vertex->y;
                fog[i].z = vertex->z;
                visibleAlpha |= alpha;
            }
        }
        sBatchHasVisibleFog |= visibleAlpha != 0;
    }
    buf_num_vert += count;
    buf_vbo_len += count * sizeof(psp_fast_t);
    return true;
}

/* Keep the multipass/tint/LOD fallback out of the common triangle handler.
 * Its register saves and instruction footprint otherwise affect ordinary
 * character triangles even when the shade-copy emitter handles them. */
static GFX_DL_HANDLER void gfx_emit_general_vertices(struct LoadedVertex* const* clipped_vertices,
                                                     size_t clipped_vertices_num,
                                                     const struct TriPipelineState* state) {
    struct ColorCombiner* comb = state->comb;
    const bool use_alpha = state->use_alpha;
    const bool use_texture = state->use_texture;
    const float* tex_u_scale = state->tex_u_scale;
    const float* tex_v_scale = state->tex_v_scale;
    const float* tex_u_bias = state->tex_u_bias;
    const float* tex_v_bias = state->tex_v_bias;
    struct RGBA constantColor;
    const bool hasConstantColor = gfx_get_constant_vertex_rgba(state, &constantColor);

    size_t i;
    for (i = 0; i < clipped_vertices_num; i++) {
        const struct LoadedVertex *vertex = clipped_vertices[i];
        psp_fast_t *out = &buf_vbo[buf_num_vert];

        out->x = vertex->x;
        out->y = vertex->y;
        out->z = vertex->z;
        memcpy(out->normal, vertex->normal, sizeof(out->normal));

        if (use_texture) {
            out->u = vertex->u * tex_u_scale[0] + tex_u_bias[0];
            out->v = vertex->v * tex_v_scale[0] + tex_v_bias[0];
            if (state->two_texture_blend) {
                buf_vbo_tex1[buf_num_vert].u = vertex->u * tex_u_scale[1] + tex_u_bias[1];
                buf_vbo_tex1[buf_num_vert].v = vertex->v * tex_v_scale[1] + tex_v_bias[1];
            }
        } else {
            out->u = 0.0f;
            out->v = 0.0f;
        }

        if (hasConstantColor) {
            out->color = constantColor;
        } else {
            out->color = gfx_get_vertex_rgba(comb, use_alpha, &vertex->color, vertex->w, true);
            if (state->texture_tint_colors_corrected) {
                out->color.r = state->texture_tint_env_color.r;
                out->color.g = state->texture_tint_env_color.g;
                out->color.b = state->texture_tint_env_color.b;
            }
            if (state->color_mul_env) {
                gfx_color_mul_env(&out->color);
            }
            if (state->color_mul_prim) {
                gfx_color_mul_prim(&out->color);
            }
            if (state->alpha_mul_env) {
                out->color.a = gfx_color_mul_channel(out->color.a, rdp.env_color.a);
            }
        }

        const uint8_t surfaceAlpha = use_alpha ? out->color.a : 0xFF;

        if (state->two_texture_blend) {
            uint8_t baseAlpha;
            uint8_t overlayAlpha;
            const uint8_t mixAlpha = state->two_texture_blend_uses_prim_lod
                                         ? rdp.prim_lod_frac
                                         : rdp.env_color.a;

            gfx_two_texture_blend_pass_alphas(out->color.a, mixAlpha, state->two_texture_alpha_blend,
                                              state->two_texture_uncompensated_alpha, &baseAlpha,
                                              &overlayAlpha);
            out->color.a = baseAlpha;
            if (state->arrow_glow) overlayAlpha = gfx_arrow_shimmer_alpha(overlayAlpha, vertex->v);
            buf_vbo_tex1[buf_num_vert].alpha = overlayAlpha;
        }
        if (state->use_fog && (sBatchHasVisibleFog || vertex->fog_alpha != 0)) {
            struct RGBA fogColor = rdp.fog_color;
            const bool hadVisibleFog = sBatchHasVisibleFog;

            fogColor.a = gfx_color_mul_channel(vertex->fog_alpha, surfaceAlpha);
            if (state->two_texture_blend && state->two_texture_alpha_blend) {
                uint8_t baseAlpha;
                uint8_t overlayAlpha;
                const uint8_t mixAlpha = state->two_texture_blend_uses_prim_lod
                                             ? rdp.prim_lod_frac
                                             : rdp.env_color.a;

                gfx_two_texture_blend_pass_alphas(fogColor.a, mixAlpha, true,
                                                  state->two_texture_uncompensated_alpha, &baseAlpha,
                                                  &overlayAlpha);
                fogColor.a = baseAlpha;
                buf_vbo_fog_tex1_alpha[buf_num_vert] = overlayAlpha;
                sBatchHasVisibleFog |= overlayAlpha != 0;
            }
            sBatchHasVisibleFog |= fogColor.a != 0;
            if (!hadVisibleFog && sBatchHasVisibleFog) {
                gfx_initialize_fog_prefix(state, buf_num_vert);
            }
            if (sBatchHasVisibleFog) {
                if (state->fog_uses_texture_alpha) {
                    psp_fog_textured_t* fogOut = &buf_vbo_fog.textured[buf_num_vert];

                    fogOut->u = out->u;
                    fogOut->v = out->v;
                    fogOut->color = fogColor;
                    fogOut->x = vertex->x;
                    fogOut->y = vertex->y;
                    fogOut->z = vertex->z;
                } else {
                    psp_fog_color_t* fogOut = &buf_vbo_fog.color[buf_num_vert];

                    fogOut->color = fogColor;
                    fogOut->x = vertex->x;
                    fogOut->y = vertex->y;
                    fogOut->z = vertex->z;
                }
            }
        }
        buf_num_vert++;
        buf_vbo_len += sizeof(psp_fast_t);
    }
}

static void gfx_sp_triangles(uint32_t packed0, uint32_t packed1, uint8_t triangleCount) {
    /* Most model geometry uses G_TRI2. Keep both triangles in one handler invocation so the PSP pays the large
     * clip/material setup prologue once per command while retaining independent culling and clipping. */
#if GFX_PSP_GE && defined(OOTDEBUG)
    sPerformanceInputTriangleCount += triangleCount;
#endif
    for (uint8_t triangle = 0; triangle < triangleCount; triangle++) {
        const uint32_t packed = triangle == 0 ? packed0 : packed1;
        const uint8_t vtx1_idx = ((packed >> 16) & 0xFF) / GFX_TRI_INDEX_DIVISOR;
        const uint8_t vtx2_idx = ((packed >> 8) & 0xFF) / GFX_TRI_INDEX_DIVISOR;
        const uint8_t vtx3_idx = (packed & 0xFF) / GFX_TRI_INDEX_DIVISOR;
        if (vtx1_idx >= MAX_VERTICES || vtx2_idx >= MAX_VERTICES || vtx3_idx >= MAX_VERTICES) continue;
        gfx_native_materialize((UINT64_C(1) << vtx1_idx) | (UINT64_C(1) << vtx2_idx) | (UINT64_C(1) << vtx3_idx));
        struct LoadedVertex *v1 = &rsp.loaded_vertices[vtx1_idx];
        struct LoadedVertex *v2 = &rsp.loaded_vertices[vtx2_idx];
        struct LoadedVertex *v3 = &rsp.loaded_vertices[vtx3_idx];
        struct LoadedVertex *v_arr[3] = {v1, v2, v3};
        const uint32_t clip_flags = v1->clip_rej | v2->clip_rej | v3->clip_rej;

        if (v1->clip_rej & v2->clip_rej & v3->clip_rej) {
            // The whole triangle lies outside the visible area
            continue;
        }
        bool needsClip = (clip_flags & CLIP_TEST_FLAGS) != 0;
#if defined(TARGET_PSP)
        if (needsClip && !(clip_flags & (Z_POS | Z_NEG)) && gfx_can_use_guard_band(&rdp.viewport, &rdp.scissor) &&
            fabsf(v1->_x) <= 2 * v1->_w && fabsf(v1->_y) <= 2 * v1->_w &&
            fabsf(v2->_x) <= 2 * v2->_w && fabsf(v2->_y) <= 2 * v2->_w &&
            fabsf(v3->_x) <= 2 * v3->_w && fabsf(v3->_y) <= 2 * v3->_w) {
            needsClip = false;
        }
#endif
        const uint32_t cull_mode = rsp.geometry_mode & G_CULL_BOTH;
#if GFX_PSP_GE
        if (cull_mode != 0) {
            float cross;

            if (!needsClip) {
                /* Vertices inside the depth range have nonnegative W. The homogeneous
                 * winding test avoids three divides on the common path.  The VFPU
                 * evaluates both projected edge vectors in parallel. */
                cross = gfx_triangle_cross_homogeneous_vfpu(v1, v2, v3);
            } else {
                /* Scripted cameras can sit outside one-sided scene geometry. A
                 * large back face crossing the frustum must be rejected before it
                 * is clipped, or it covers the intended cutscene view. */
                const float invW1 = 1.0f / v1->_w;
                const float invW2 = 1.0f / v2->_w;
                const float invW3 = 1.0f / v3->_w;
                const float dx1 = v1->_x * invW1 - v2->_x * invW2;
                const float dy1 = v1->_y * invW1 - v2->_y * invW2;
                const float dx2 = v3->_x * invW3 - v2->_x * invW2;
                const float dy2 = v3->_y * invW3 - v2->_y * invW2;

                cross = dx1 * dy2 - dy1 * dx2;
                if ((v1->_w < 0.0f) ^ (v2->_w < 0.0f) ^ (v3->_w < 0.0f)) {
                    cross = -cross;
                }
            }

            if (((cull_mode == G_CULL_FRONT) && (cross <= 0.0f)) ||
                ((cull_mode == G_CULL_BACK) && (cross >= 0.0f)) ||
                (cull_mode == G_CULL_BOTH)) {
                continue;
            }
        }
#else
        if (cull_mode != 0) {
            const float inv_w1 = 1.0f / v1->_w;
            const float inv_w2 = 1.0f / v2->_w;
            const float inv_w3 = 1.0f / v3->_w;
            float dx1 = v1->_x * inv_w1 - v2->_x * inv_w2;
            float dy1 = v1->_y * inv_w1 - v2->_y * inv_w2;
            float dx2 = v3->_x * inv_w3 - v2->_x * inv_w2;
            float dy2 = v3->_y * inv_w3 - v2->_y * inv_w2;
            float cross = dx1 * dy2 - dy1 * dx2;

            if ((v1->_w < 0) ^ (v2->_w < 0) ^ (v3->_w < 0)) {
                // If one vertex lies behind the eye, negating cross will give the correct result.
                // If all vertices lie behind the eye, the triangle will be rejected anyway.
                cross = -cross;
            }

            switch (cull_mode) {
                case G_CULL_FRONT:
                    if (cross <= 0) continue;
                    break;
                case G_CULL_BACK:
                    if (cross >= 0) continue;
                    break;
                case G_CULL_BOTH:
                    // Why is this even an option?
                    continue;
            }
        }
#endif

    /* Setup to clip but if we dont, we preload correct values and fix up pointers; */
    struct LoadedVertex **clipped_vertices = v_arr;
    size_t clipped_vertices_num = 3;
    /* A triangle clipped against six planes can become a nine-vertex polygon. */
    if (needsClip) {
        {
            OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_CLIP);
            gfx_clip_single_vert(sClippedVertices, &clipped_vertices_num, v_arr, clip_flags);
        }

        if (!clipped_vertices_num) {
            /* No idea if this is possible */
            continue;
        }
        size_t i;
        for (i = 0; i < clipped_vertices_num; i++) {
            sClippedVertexPtrs[i] = &sClippedVertices[i];
        }
        clipped_vertices = sClippedVertexPtrs;
    }

    gfx_prepare_tri_pipeline_state();
    const struct TriPipelineState *state = &rendering_state.tri_pipeline;
    struct ColorCombiner *comb = state->comb;

    /* Lighting is a load-time property, like position. In particular, a limb
     * matrix change must not rotate normals or relight cached parent vertices.
     * GE has one light set per draw; for a triangle spanning different light
     * sets use the majority set, or the first vertex's set if all differ. */
    uint32_t lighting = v1->lighting;
    if (v2->lighting == v3->lighting) lighting = v2->lighting;
    const bool useLighting = lighting != 0 && comb->vertex_color_source[0] == CC_SHADE &&
                             !state->texture_tint_colors_corrected;
    if (sBatchUsesLighting != useLighting || (useLighting && sBatchLightingId != lighting)) {
        gfx_flush();
        sBatchUsesLighting = useLighting;
        sBatchLightingId = lighting;
        if (useLighting) sBatchLighting = sLightingStates[lighting];
    }

    const size_t new_tri_count = clipped_vertices_num / 3;

    if (new_tri_count == 0) {
        continue;
    }

#if GFX_PSP_GE && defined(OOTDEBUG)
    sPerformanceOutputTriangleCount += new_tri_count;
#endif

#if GFX_PSP_GE
    if ((buf_num_vert + clipped_vertices_num) > GFX_BATCH_VERTEX_CAPACITY) {
        gfx_flush();
    }
#endif

    if ((buf_vbo_num_tris + new_tri_count) > MAX_BUFFERED) {
        gfx_flush();
    }

    if (rendering_state.decal_mode) {
        const unsigned int bias = v1->decal_lifted && v2->decal_lifted && v3->decal_lifted ? 2 : 32;
        if (sBatchDepthBias != 0 && sBatchDepthBias != bias) gfx_flush();
        sBatchDepthBias = bias;
    }

#if GFX_PSP_GE
    /* Every flush for this polygon has happened above; open the arena batch
     * the emitters write into. */
    if (buf_num_vert == 0) {
        buf_vbo = gfx_scegu_reserve_batch_vertices(sizeof(psp_fast_t) * GFX_BATCH_VERTEX_CAPACITY);
    }
#endif
    {
        OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_EMIT);
#if OOT_PSP_ME_RENDER
        if (state->simpleShade && clipped_vertices == v_arr && state->use_texture &&
            (!state->use_fog || (!sBatchHasVisibleFog && !(v1->fog_alpha | v2->fog_alpha | v3->fog_alpha)))) {
            psp_fast_t* out = &buf_vbo[buf_num_vert];
            for (unsigned i = 0; i < 3; i++) {
                gfx_emit_simple_base_vertex(&out[i], v_arr[i], true, state->tex_u_scale[0], state->tex_v_scale[0],
                                            state->tex_u_bias[0], state->tex_v_bias[0]);
            }
            buf_num_vert += 3;
            buf_vbo_len += 3 * sizeof(*out);
        } else if (!state->simpleShade || !gfx_emit_simple_vertices(clipped_vertices, clipped_vertices_num, state)) {
#else
        if (!gfx_emit_simple_vertices(clipped_vertices, clipped_vertices_num, state)) {
#endif
            gfx_emit_general_vertices(clipped_vertices, clipped_vertices_num, state);
        }
    }
    buf_vbo_num_tris += new_tri_count;
    if (buf_vbo_num_tris >= MAX_BUFFERED) {
        gfx_flush();
    }
    }
}

#undef GFX_TRI_INDEX_DIVISOR

/* This will be going away possibly, it all depends on how we end up treating hw sprites */
#if GFX_PSP_GE
static inline void gfx_normalize_2d_repeat_axis(short* first, short* second, uint8_t cm, uint8_t mask,
                                                uint16_t period, bool repeatNomask) {
    int32_t minimum;
    int32_t maximum;
    int32_t offset;

    if ((cm & G_TX_CLAMP) || (!repeatNomask && mask == G_TX_NOMASK) || period == 0) {
        return;
    }

    minimum = *first < *second ? *first : *second;
    if (minimum >= 0) {
        return;
    }

    maximum = *first > *second ? *first : *second;
    offset = ((-minimum + period - 1) / period) * period;
    if (maximum + offset > INT16_MAX) {
        return;
    }

    *first += offset;
    *second += offset;
}

static inline void gfx_normalize_2d_repeat_uvs(VertexColor vertices[2], const TextureTileState* tileState,
                                                const struct TextureHashmapNode* texture, bool repeatNomask) {
    if (texture == NULL) {
        return;
    }

    gfx_normalize_2d_repeat_axis(&vertices[0].u, &vertices[1].u, tileState->cms, tileState->masks,
                                 texture->upload_width, repeatNomask);
    gfx_normalize_2d_repeat_axis(&vertices[0].v, &vertices[1].v, tileState->cmt, tileState->maskt,
                                 texture->upload_height, repeatNomask);
}

static inline uint8_t gfx_2d_physical_repeat_mask(uint8_t cm, uint8_t mask, bool repeatNomask) {
    return repeatNomask && !(cm & G_TX_CLAMP) && mask == G_TX_NOMASK ? 1 : mask;
}
#endif

static void gfx_sp_tri1_2d(uint8_t vtx1_idx, uint8_t vtx2_idx, UNUSED uint8_t vtx3_idx) {
    struct VertexColor *v1 = &rsp.loaded_vertices_2D[vtx1_idx];
    struct VertexColor *v2 = &rsp.loaded_vertices_2D[vtx2_idx];
    struct VertexColor *v_arr[2] = {v1, v2};

    gfx_prepare_tri_pipeline_state();
    const struct TriPipelineState *state = &rendering_state.tri_pipeline;
    struct ColorCombiner *comb = state->comb;
    const bool use_alpha = state->use_alpha;
    const bool use_texture = state->use_texture;
    const int texture_tile = state->two_texture_blend ? 0 : (comb->active_texture >= 0 ? comb->active_texture : 0);
    const TextureTileState* tileState = gfx_get_texture_tile(texture_tile);
#if GFX_PSP_GE
    const bool twoTextureBlend =
        state->two_texture_blend && rendering_state.textures[0] != NULL && rendering_state.textures[1] != NULL;
    bool baseSamplerOverridden = false;
    uint8_t secondPassAlpha[2] = { 0 };
#endif
    //uint32_t tex_width = (tileState->lrs - tileState->uls + 4) / 4;
    //uint32_t tex_height = (tileState->lrt - tileState->ult + 4) / 4;

    VertexColor tri_buf[2] = {{0}};
    int tri_num_vert = 0;
    
    for (int i = 0; i < 2; i++) {
        tri_buf[tri_num_vert].x = v_arr[i]->x;
        tri_buf[tri_num_vert].y = v_arr[i]->y;
        /* GU_TRANSFORM_2D uses the depth value verbatim and the PSP backend's
         * reversed depth buffer maps the N64's near value (0) to 0xffff. */
        tri_buf[tri_num_vert].z = ((rdp.other_mode_l & G_ZS_PRIM) == G_ZS_PRIM)
                                      ? (uint16_t)(0xffffU - rdp.prim_depth)
                                      : 0;
        
        if (use_texture) {
            int32_t u = ((v_arr[i]->u * gfx_texture_shift_scale(tileState->shifts)) - tileState->uls * 8) / 32;
            int32_t v = ((v_arr[i]->v * gfx_texture_shift_scale(tileState->shiftt)) - tileState->ult * 8) / 32;
#if GFX_PSP_GE
            const int active_texture = comb->active_texture;
            const struct TextureHashmapNode *texture_node =
                active_texture >= 0 ? rendering_state.textures[active_texture] : NULL;

            _UNUSED(texture_node);
#endif
            /*
            if ((rdp.other_mode_h & (3U << G_MDSFT_TEXTFILT)) != G_TF_POINT) {
                // Linear filter adds 0.5f to the coordinates
                u += 0.5f;
                v += 0.5f;
            }
            */
            tri_buf[tri_num_vert].u = u;
            tri_buf[tri_num_vert].v = v;
        } else {
            tri_buf[tri_num_vert].u = 0;
            tri_buf[tri_num_vert].v = 0;
        }
        
        /*
        //@Note no fog currently
        if (use_fog) {
            tri_buf[buf_vbo_len++] = rdp.fog_color.r / 255.0f;
            tri_buf[buf_vbo_len++] = rdp.fog_color.g / 255.0f;
            tri_buf[buf_vbo_len++] = rdp.fog_color.b / 255.0f;
            tri_buf[buf_vbo_len++] = v_arr[i]->color.a / 255.0f; // fog factor (not alpha)
        }
        */
        tri_buf[tri_num_vert].color = gfx_get_vertex_rgba(comb, use_alpha, &v_arr[i]->color, 0.0f, false);
        if (state->texture_tint_colors_corrected) {
            tri_buf[tri_num_vert].color.r = state->texture_tint_env_color.r;
            tri_buf[tri_num_vert].color.g = state->texture_tint_env_color.g;
            tri_buf[tri_num_vert].color.b = state->texture_tint_env_color.b;
        }
        if (state->color_mul_env) {
            gfx_color_mul_env(&tri_buf[tri_num_vert].color);
        }
        if (state->color_mul_prim) {
            gfx_color_mul_prim(&tri_buf[tri_num_vert].color);
        }
        if (state->alpha_mul_env) {
            tri_buf[tri_num_vert].color.a =
                gfx_color_mul_channel(tri_buf[tri_num_vert].color.a, rdp.env_color.a);
        }
#if GFX_PSP_GE
        if (twoTextureBlend) {
            uint8_t baseAlpha;
            const uint8_t mixAlpha = state->two_texture_blend_uses_prim_lod
                                         ? rdp.prim_lod_frac
                                         : rdp.env_color.a;

            gfx_two_texture_blend_pass_alphas(tri_buf[tri_num_vert].color.a, mixAlpha,
                                              state->two_texture_alpha_blend,
                                              state->two_texture_uncompensated_alpha, &baseAlpha,
                                              &secondPassAlpha[tri_num_vert]);
            tri_buf[tri_num_vert].color.a = baseAlpha;
        }
#endif
        tri_num_vert++;
    }

#if GFX_PSP_GE
    if (twoTextureBlend && use_texture && rendering_state.textures[texture_tile] != NULL) {
        const uint8_t physicalMasks =
            gfx_2d_physical_repeat_mask(tileState->cms, tileState->masks, true);
        const uint8_t physicalMaskt =
            gfx_2d_physical_repeat_mask(tileState->cmt, tileState->maskt, true);

        gfx_normalize_2d_repeat_uvs(tri_buf, tileState, rendering_state.textures[texture_tile], true);
        baseSamplerOverridden = physicalMasks != tileState->masks || physicalMaskt != tileState->maskt;
        if (baseSamplerOverridden) {
            gfx_rapi->set_sampler_parameters(texture_tile,
                                             rendering_state.textures[texture_tile]->linear_filter,
                                             tileState->cms, tileState->cmt, physicalMasks, physicalMaskt);
        }
    }

    if (use_texture && !state->flame_texture_atlas && rendering_state.textures[texture_tile] != NULL) {
        rendering_state.textures[texture_tile]->last_used_frame = sTextureCacheFrameSerial;
        if (twoTextureBlend) {
            rendering_state.textures[1]->last_used_frame = sTextureCacheFrameSerial;
            gfx_rapi->set_use_alpha(true);
        }
    }
#endif
    gfx_scegu_draw_triangles_2d((float*)&tri_buf[0],0,1);
#if GFX_PSP_GE
    if (twoTextureBlend) {
        const TextureTileState* tile1State = gfx_get_texture_tile(1);
        const float shiftScaleS = gfx_texture_shift_scale(tile1State->shifts);
        const float shiftScaleT = gfx_texture_shift_scale(tile1State->shiftt);
        const uint8_t physicalMasks =
            gfx_2d_physical_repeat_mask(tile1State->cms, tile1State->masks, true);
        const uint8_t physicalMaskt =
            gfx_2d_physical_repeat_mask(tile1State->cmt, tile1State->maskt, true);
        const bool secondSamplerOverridden =
            physicalMasks != tile1State->masks || physicalMaskt != tile1State->maskt;

        for (int i = 0; i < 2; i++) {
            tri_buf[i].u = ((v_arr[i]->u * shiftScaleS) - tile1State->uls * 8) / 32;
            tri_buf[i].v = ((v_arr[i]->v * shiftScaleT) - tile1State->ult * 8) / 32;
            tri_buf[i].color.a = secondPassAlpha[i];
        }

        gfx_normalize_2d_repeat_uvs(tri_buf, tile1State, rendering_state.textures[1], true);

        if (secondSamplerOverridden) {
            gfx_rapi->set_sampler_parameters(1, rendering_state.textures[1]->linear_filter,
                                             tile1State->cms, tile1State->cmt,
                                             physicalMasks, physicalMaskt);
        }
        gfx_rapi->select_texture(1, rendering_state.textures[1]->texture_id);
        gfx_scegu_draw_triangles_2d((float*)&tri_buf[0], 0, 1);
        gfx_rapi->set_use_alpha(rendering_state.alpha_blend);
        if (secondSamplerOverridden) {
            gfx_rapi->set_sampler_parameters(1, rendering_state.textures[1]->linear_filter,
                                             tile1State->cms, tile1State->cmt,
                                             tile1State->masks, tile1State->maskt);
        }
        if (baseSamplerOverridden) {
            gfx_rapi->set_sampler_parameters(0, rendering_state.textures[0]->linear_filter,
                                             tileState->cms, tileState->cmt,
                                             tileState->masks, tileState->maskt);
        }
        gfx_rapi->select_texture(0, rendering_state.textures[0]->texture_id);
        rendering_state.bound_texture_id = rendering_state.textures[0]->texture_id;
        rendering_state.bound_texture_tile = 0;
    }
#endif
}

static void gfx_sp_geometry_mode(uint32_t clear, uint32_t set) {
    uint32_t geometryMode = (rsp.geometry_mode & ~clear) | set;

    if (geometryMode == rsp.geometry_mode) {
        return;
    }
    rsp.geometry_mode = geometryMode;
    gfx_mark_tri_pipeline_dirty();
}

static void gfx_calc_and_set_viewport(const Vp_t *viewport) {
#if GFX_PSP_GE
    /* Command operands are resolved to native PSP addresses by seg_addr(). */
    if (viewport == NULL) {
        gfx_log_bad_data_source("viewport", viewport, sizeof(Vp_t));
        rdp.viewport.x = 0;
        rdp.viewport.y = 0;
        rdp.viewport.width = gfx_current_dimensions.width;
        rdp.viewport.height = gfx_current_dimensions.height;
        sHudViewportFullscreen = true;
        rdp.viewport_or_scissor_changed = true;
        gfx_mark_tri_pipeline_dirty();
        return;
    }
#endif

    // 2 bits fraction
    float width = 2.0f * viewport->vscale[0] / 4.0f;
    float height = 2.0f * viewport->vscale[1] / 4.0f;
    float x = (viewport->vtrans[0] / 4.0f) - width / 2.0f;
    float y = SCREEN_HEIGHT - ((viewport->vtrans[1] / 4.0f) + height / 2.0f);

    sHudViewportFullscreen =
        (x <= 0.0f) && (y <= 0.0f) && (width >= SCREEN_WIDTH) && (height >= SCREEN_HEIGHT);
    
    if (gfx_hud_anchor_enabled() && !sHudViewportFullscreen) {
        width *= RATIO_Y;
        x = (x * RATIO_Y) + gfx_widescreen_margin_pixels() + gfx_hud_anchor_offset_pixels();
    } else {
        width *= RATIO_X;
        x *= RATIO_X;
    }
    height *= RATIO_Y;
    y *= RATIO_Y;
    
    rdp.viewport.x = x;
    rdp.viewport.y = y;
    rdp.viewport.width = width;
    rdp.viewport.height = height;
    
    rdp.viewport_or_scissor_changed = true;
    gfx_mark_tri_pipeline_dirty();
}

static void gfx_sp_movemem(uint8_t index, uint8_t offset, const void* data) {
    switch (index) {
        case G_MV_VIEWPORT:
            gfx_calc_and_set_viewport((const Vp_t *) data);
            break;
#if 0
        case G_MV_LOOKATY:
        case G_MV_LOOKATX:
            memcpy(rsp.current_lookat + (index - G_MV_LOOKATY) / 2, data, sizeof(Light_t));
            //rsp.lights_changed = 1;
            break;
#endif
#ifdef F3DEX_GBI_2
        case G_MV_LIGHT: {
            int lightidx = offset / 24 - 2;
            if (lightidx >= 0 && lightidx <= MAX_LIGHTS) { // skip lookat
#if GFX_PSP_GE
                /* Command operands are resolved to native PSP addresses by seg_addr(). */
                if (data == NULL) {
                    gfx_log_bad_data_source("light", data, sizeof(Light_t));
                    break;
                }
#endif
                const size_t lightSize = lightidx == rsp.current_num_lights - 1
                                             ? sizeof(Ambient_t) : sizeof(Light_t);
                memset(rsp.current_lights + lightidx, 0, sizeof(Light_t));
                memcpy(rsp.current_lights + lightidx, data, lightSize);
                sLightingStateDirty = true;
            }
            break;
        }
#else
        case G_MV_L0:
        case G_MV_L1:
        case G_MV_L2:
#if GFX_PSP_GE
        {
            /* Command operands are resolved to native PSP addresses by seg_addr(). */
            if (data == NULL) {
                gfx_log_bad_data_source("light", data, sizeof(Light_t));
                break;
            }
        }
#endif
            {
                const uint32_t lightidx = (index - G_MV_L0) / 2;
                const size_t lightSize = lightidx == rsp.current_num_lights - 1
                                             ? sizeof(Ambient_t) : sizeof(Light_t);
                memset(rsp.current_lights + lightidx, 0, sizeof(Light_t));
                memcpy(rsp.current_lights + lightidx, data, lightSize);
                sLightingStateDirty = true;
            }
            break;
#endif
    }
}

static void gfx_sp_moveword(uint8_t index, uint16_t offset, uintptr_t data) {
    switch (index) {
        case G_MW_NUMLIGHT:
#ifdef F3DEX_GBI_2
            rsp.current_num_lights = gfx_clamp_num_lights(data / 24 + 1); // add ambient light
#else
            // Ambient light is included
            // The 31th bit is a flag that lights should be recalculated
            rsp.current_num_lights = gfx_clamp_num_lights((data - 0x80000000U) / 32);
#endif
            rsp.lights_changed = 1;
            sLightingStateDirty = true;
            break;
        case G_MW_FOG:
            rsp.fog_mul = (int16_t)(data >> 16);
            rsp.fog_offset = (int16_t)data;
            break;
        case G_MW_SEGMENT:
        {
            uint8_t segment = offset >> 2;
            uintptr_t base = data;
            uintptr_t normalized;

            if (segment < NUM_SEGMENTS) {
                if (gfx_normalize_native_addr(base, &normalized)) {
                    base = normalized;
                }
                rsp.segments[segment] = (void*)base;
                GFX_CAPTURE_CMD(rsp.segment_cmd[segment], sCurrentCmd);
            }
            break;
        }
    }
}

static void gfx_sp_texture(uint16_t sc, uint16_t tc, uint8_t level, uint8_t tile, uint8_t on) {
    _UNUSED(level);
    _UNUSED(tile);
    _UNUSED(on);

    rsp.texture_scaling_factor.s = sc;
    rsp.texture_scaling_factor.t = tc;
}

/* Snap shared U10.2 edges once. Rounding the scissor origin and height
 * separately can leave a row between the scene and the letterbox fill. */
static int gfx_screen_edge_y(int32_t y) {
    return (y * (int)gfx_current_dimensions.height + 2 * SCREEN_HEIGHT) / (4 * SCREEN_HEIGHT);
}

static void gfx_dp_set_scissor(uint32_t mode, uint32_t ulx, uint32_t uly, uint32_t lrx, uint32_t lry) {
    _UNUSED(mode);

    float x = ulx / 4.0f * RATIO_X;
    float y = (SCREEN_HEIGHT - lry / 4.0f) * RATIO_Y;
    float width = (lrx - ulx) / 4.0f * RATIO_X;
    float height = (lry - uly) / 4.0f * RATIO_Y;
    
#if defined(TARGET_PC)
    /* The A button and its label set a scissor before the matching HUD
     * viewport. Apply the same widescreen transform to both rectangles. */
    if (gfx_hud_anchor_enabled() && (ulx != 0 || lrx < SCREEN_WIDTH * 4)) {
        x = ulx / 4.0f * RATIO_Y + gfx_widescreen_margin_pixels() + gfx_hud_anchor_offset_pixels();
        width = (lrx - ulx) / 4.0f * RATIO_Y;
    }
#endif
    if (ulx == 0 && lrx == SCREEN_WIDTH * 4 && uly <= lry && lry <= SCREEN_HEIGHT * 4) {
        int bottom = gfx_screen_edge_y(lry);
        y = gfx_current_dimensions.height - bottom;
        height = bottom - gfx_screen_edge_y(uly);
    }
    struct XYWidthHeight scissor = { x, y, width, height };

    if (memcmp(&rdp.scissor, &scissor, sizeof(scissor)) == 0) {
        return;
    }
    rdp.scissor = scissor;
    
    rdp.viewport_or_scissor_changed = true;
    gfx_mark_tri_pipeline_dirty();
}

static void gfx_dp_set_texture_image(uint32_t format, uint32_t size, uint32_t width, const void* addr) {
    rdp.texture_to_load.addr = addr;
    rdp.texture_to_load.shadow = addr == (const void*)sPendingShadowMask ? sPendingShadowMask : NULL;
    sPendingShadowMask = NULL;
    rdp.texture_to_load.fmt = format;
    rdp.texture_to_load.siz = size;
    rdp.texture_to_load.width = width;
#if GFX_PSP_GE
    GFX_CAPTURE_CMD(rdp.texture_to_load.image_cmd, sCurrentCmd);
#endif
}

static void gfx_dp_set_tile(uint8_t fmt, uint32_t siz, uint32_t line, uint32_t tmem, uint8_t tile, UNUSED uint32_t palette, uint32_t cmt, uint32_t maskt, uint32_t shiftt, uint32_t cms, uint32_t masks, uint32_t shifts) {
    int renderSlot;

    if (gfx_get_render_tile_slot(tile, &renderSlot)) {
        TextureTileState* tileState = gfx_get_texture_tile(renderSlot);
        const uint32_t lineSizeBytes = line * 8;
        const bool oldMirrorS = gfx_texture_axis_needs_mirror(tileState->cms, tileState->masks, tileState->uls, tileState->lrs);
        const bool oldMirrorT = gfx_texture_axis_needs_mirror(tileState->cmt, tileState->maskt, tileState->ult, tileState->lrt);
        const bool newMirrorS = gfx_texture_axis_needs_mirror(cms, masks, tileState->uls, tileState->lrs);
        const bool newMirrorT = gfx_texture_axis_needs_mirror(cmt, maskt, tileState->ult, tileState->lrt);
        bool descriptorChanged = (tileState->fmt != fmt) || (tileState->siz != siz) ||
                                 (tileState->cms != cms) || (tileState->cmt != cmt) ||
                                 (tileState->masks != masks) || (tileState->maskt != maskt) ||
                                 (tileState->shifts != shifts) || (tileState->shiftt != shiftt) ||
                                 (tileState->line_size_bytes != lineSizeBytes);
        bool textureImportChanged = (tileState->fmt != fmt) || (tileState->siz != siz) ||
                                    (tileState->line_size_bytes != lineSizeBytes) ||
                                    (oldMirrorS != newMirrorS) || (oldMirrorT != newMirrorT);

        if (tile == G_TX_RENDERTILE) {
            SUPPORT_CHECK(palette == 0); // palette should set upper 4 bits of color index in 4b mode
        }
        tileState->fmt = fmt;
        tileState->siz = siz;
        tileState->cms = cms;
        tileState->cmt = cmt;
        tileState->masks = masks;
        tileState->maskt = maskt;
        tileState->shifts = shifts;
        tileState->shiftt = shiftt;
        tileState->line_size_bytes = lineSizeBytes;
#if GFX_PSP_GE
        if (renderSlot == 1 && tmem == 0 && rdp.loaded_texture[0].addr != NULL) {
            const bool sourceChanged = rdp.textures_changed[0] ||
                                       (rdp.loaded_texture[1].addr != rdp.loaded_texture[0].addr) ||
                                       (rdp.loaded_texture[1].size_bytes != rdp.loaded_texture[0].size_bytes) ||
                                       (rdp.loaded_texture[1].source_size_bytes != rdp.loaded_texture[0].source_size_bytes) ||
                                       (rdp.loaded_texture[1].row_stride_bytes != rdp.loaded_texture[0].row_stride_bytes) ||
                                       (rdp.loaded_texture[1].source_nibble_offset != rdp.loaded_texture[0].source_nibble_offset);

            descriptorChanged = descriptorChanged || sourceChanged;
            textureImportChanged = textureImportChanged || sourceChanged;
            /*
             * Many scrolling-surface display lists load one image into TMEM 0,
             * then define tile 1 as another view of that same TMEM data. The
             * PSP backend uses separate texture objects, so mirror the source
             * load into slot 1 while keeping tile 1's own descriptor above.
             */
            rdp.loaded_texture[1] = rdp.loaded_texture[0];
        }
#endif
        if (descriptorChanged) {
            /* Wrap, clamp, masks, and filtering are sampler/coordinate state. They do not change the uploaded
             * image unless PSP mirror emulation turns on or off, so avoid a cache lookup and texture bind for
             * sampler-only display-list changes. */
            if (textureImportChanged) {
                rdp.textures_changed[renderSlot] = true;
            }
            gfx_mark_tri_pipeline_dirty();
        }
    }
    
    if (tile == G_TX_LOADTILE) {
        /*
         * Two-texture display lists often place tile 1 at TMEM 0x80 for
         * smaller tiles and 0x100 for larger blocks. The PSP backend only
         * tracks two texture slots, so treat any non-zero TMEM base as slot 1.
         */
        rdp.texture_to_load.tile_number = tmem != 0;
    }
}

static void gfx_dp_set_tile_size(uint8_t tile, uint16_t uls, uint16_t ult, uint16_t lrs, uint16_t lrt) {
    int renderSlot;

    if (gfx_get_render_tile_slot(tile, &renderSlot)) {
        TextureTileState* tileState = gfx_get_texture_tile(renderSlot);
        const uint16_t oldSpanS = tileState->lrs - tileState->uls;
        const uint16_t oldSpanT = tileState->lrt - tileState->ult;
        const uint16_t newSpanS = lrs - uls;
        const uint16_t newSpanT = lrt - ult;

        if ((tileState->uls == uls) && (tileState->ult == ult) &&
            (tileState->lrs == lrs) && (tileState->lrt == lrt)) {
            return;
        }

        tileState->uls = uls;
        tileState->ult = ult;
        tileState->lrs = lrs;
        tileState->lrt = lrt;
        /* Scrolling changes both endpoints while keeping the span fixed. The source image is still identical;
         * only the per-vertex UV transform changes. Keeping the current texture bound lets independent actors
         * and animated surfaces share a GU batch. A size change still selects/imports the matching cache entry. */
        if ((oldSpanS != newSpanS) || (oldSpanT != newSpanT)) {
            rdp.textures_changed[renderSlot] = true;
        }
        gfx_mark_tri_pipeline_dirty();
    }
}

#if GFX_PSP_GE
static bool gfx_loaded_texture_matches_static_cache(int loadSlot, const uint8_t* sourceAddr,
                                                    uint32_t sizeBytes, uint32_t sourceSizeBytes,
                                                    uint32_t rowStrideBytes, uint8_t sourceNibbleOffset) {
    const struct TextureHashmapNode* node = rendering_state.textures[loadSlot];
    const bool usesPalette = rdp.texture_to_load.fmt == G_IM_FMT_CI;

    /* Reject mismatched state before the comparatively expensive asset-range
     * serial lookup. Most load commands that genuinely change a texture fail
     * one of these cheap comparisons. */
    if (rdp.textures_changed[loadSlot] || (node == NULL) ||
        (node->texture_addr != sourceAddr) || (node->fmt != rdp.texture_to_load.fmt) ||
        /* A block may be transferred as 16-bit words but rendered as 4/8-bit
         * texels. The render tile specifies the format of the cached image.
         * A later descriptor or span change still marks it for reimport. */
        (node->siz != gfx_get_texture_tile(loadSlot)->siz) ||
        (rdp.loaded_texture[loadSlot].addr != sourceAddr) ||
        (rdp.loaded_texture[loadSlot].size_bytes != sizeBytes) ||
        (rdp.loaded_texture[loadSlot].source_size_bytes != sourceSizeBytes) ||
        (rdp.loaded_texture[loadSlot].row_stride_bytes != rowStrideBytes) ||
        (rdp.loaded_texture[loadSlot].source_nibble_offset != sourceNibbleOffset)) {
        return false;
    }

    const uint32_t sourceKey = OotPsp_GetExternalAssetRangeSerial(sourceAddr, sourceSizeBytes);

    if ((sourceKey == 0) || (node->source_key != sourceKey)) {
        return false;
    }

    /* CI palettes can change in place. Suppress the load only while the
     * current serial/content key still matches the converted cache entry. */
    return !usesPalette || ((node->palette_key != 0) && (node->palette_addr == rdp.palette) &&
                            (node->palette_key == rdp.palette_key));
}
#endif

static void gfx_dp_load_tlut(UNUSED uint8_t tile, uint32_t high_index) {

#if GFX_PSP_GE
    int loadSlot;

    if (tile != G_TX_LOADTILE || rdp.texture_to_load.siz != G_IM_SIZ_16b ||
        !gfx_texture_load_slot("load-tlut-slot", &loadSlot)) {
        gfx_log_bad_texture_source(-1, "load-tlut-command", rdp.texture_to_load.addr, GFX_TLUT_SIZE_BYTES);
        return;
    }
#else
    SUPPORT_CHECK(tile == G_TX_LOADTILE);
    SUPPORT_CHECK(rdp.texture_to_load.siz == G_IM_SIZ_16b);
#endif
#if GFX_PSP_GE
    const uint32_t paletteSize = (high_index + 1) * sizeof(uint16_t);
    const uint32_t paletteKey = gfx_texture_palette_key(rdp.texture_to_load.addr, paletteSize);
    const bool paletteChanged = (rdp.palette != rdp.texture_to_load.addr) ||
                                (rdp.palette_key != paletteKey);
#else
    _UNUSED(high_index);
    const bool paletteChanged = rdp.palette != rdp.texture_to_load.addr;
#endif

    rdp.palette = rdp.texture_to_load.addr;
#if GFX_PSP_GE
    rdp.palette_key = paletteKey;
    GFX_CAPTURE_CMD(rdp.loaded_texture[loadSlot].image_cmd, rdp.texture_to_load.image_cmd);
    GFX_CAPTURE_CMD(rdp.loaded_texture[loadSlot].load_cmd, sCurrentCmd);
    if (paletteChanged) {
        rdp.textures_changed[loadSlot] = true;
        gfx_mark_tri_pipeline_dirty();
    }
#endif
}

static void gfx_dp_load_block(uint8_t tile, uint32_t uls, uint32_t ult, uint32_t lrs, uint32_t dxt) {
    _UNUSED(dxt);

    if (tile == 1) return;
#if GFX_PSP_GE
    int loadSlot;

    if (tile != G_TX_LOADTILE || uls != 0 || ult != 0 ||
        !gfx_texture_load_slot("load-block-slot", &loadSlot)) {
        gfx_log_bad_texture_source(-1, "load-block-command", rdp.texture_to_load.addr, 1);
        return;
    }
#else
    int loadSlot = rdp.texture_to_load.tile_number;

    SUPPORT_CHECK(tile == G_TX_LOADTILE);
    SUPPORT_CHECK(uls == 0);
    SUPPORT_CHECK(ult == 0);
#endif
    
    // The lrs field rather seems to be number of pixels to load
    uint32_t word_size_shift = 0;
    switch (rdp.texture_to_load.siz) {
        case G_IM_SIZ_4b:
            word_size_shift = 0; // Or -1? It's unused in SM64 anyway.
            break;
        case G_IM_SIZ_8b:
            word_size_shift = 0;
            break;
        case G_IM_SIZ_16b:
            word_size_shift = 1;
            break;
        case G_IM_SIZ_32b:
            word_size_shift = 2;
            break;
    }
    uint32_t size_bytes = (lrs + 1) << word_size_shift;
#if GFX_PSP_GE
    const bool sameStaticTexture =
        (size_bytes <= 4096U) &&
        gfx_loaded_texture_matches_static_cache(loadSlot, rdp.texture_to_load.addr, size_bytes,
                                                size_bytes, 0, 0);
#endif
    rdp.loaded_texture[loadSlot].size_bytes = size_bytes;
    rdp.loaded_texture[loadSlot].shadow = rdp.texture_to_load.shadow;
    rdp.loaded_texture[loadSlot].source_size_bytes = size_bytes;
    rdp.loaded_texture[loadSlot].row_stride_bytes = 0;
    rdp.loaded_texture[loadSlot].source_nibble_offset = 0;
#if GFX_PSP_GE
    GFX_CAPTURE_CMD(rdp.loaded_texture[loadSlot].image_cmd, rdp.texture_to_load.image_cmd);
    GFX_CAPTURE_CMD(rdp.loaded_texture[loadSlot].load_cmd, sCurrentCmd);
    if (size_bytes > 4096U) {
        gfx_log_bad_texture_source(loadSlot, "load-block-size", rdp.texture_to_load.addr, size_bytes);
        gfx_set_invalid_loaded_texture(loadSlot);
        gfx_set_invalid_texture_tile(loadSlot);
    } else {
        rdp.loaded_texture[loadSlot].addr = rdp.texture_to_load.addr;
    }
#else
    assert(size_bytes <= 4096 && "bug: too big texture");
    rdp.loaded_texture[loadSlot].addr = rdp.texture_to_load.addr;
#endif
    
#if GFX_PSP_GE
    if (!sameStaticTexture) {
        rdp.textures_changed[loadSlot] = true;
        gfx_mark_tri_pipeline_dirty();
    }
#else
    rdp.textures_changed[loadSlot] = true;
    gfx_mark_tri_pipeline_dirty();
#endif
}

static void gfx_dp_load_tile(uint8_t tile, uint32_t uls, uint32_t ult, uint32_t lrs, uint32_t lrt) {
    if (tile == 1) return;
#if GFX_PSP_GE
    int loadSlot;

    if (tile != G_TX_LOADTILE || !gfx_texture_load_slot("load-tile-slot", &loadSlot)) {
        gfx_log_bad_texture_source(-1, "load-tile-command", rdp.texture_to_load.addr, 1);
        return;
    }
#else
    int loadSlot = rdp.texture_to_load.tile_number;

    SUPPORT_CHECK(tile == G_TX_LOADTILE);
#endif

    uint32_t source_uls = uls >> G_TEXTURE_IMAGE_FRAC;
    uint32_t source_ult = ult >> G_TEXTURE_IMAGE_FRAC;
    uint32_t source_lrs = lrs >> G_TEXTURE_IMAGE_FRAC;
    uint32_t source_lrt = lrt >> G_TEXTURE_IMAGE_FRAC;
#if GFX_PSP_GE
    if (source_lrs < source_uls || source_lrt < source_ult) {
        gfx_log_bad_texture_source(loadSlot, "load-tile-bounds", rdp.texture_to_load.addr, 1);
        gfx_set_invalid_loaded_texture(loadSlot);
        gfx_set_invalid_texture_tile(loadSlot);
        rdp.textures_changed[loadSlot] = true;
        gfx_mark_tri_pipeline_dirty();
        return;
    }
#endif
    uint32_t width = source_lrs - source_uls + 1;
    uint32_t height = source_lrt - source_ult + 1;
    uint32_t source_width = rdp.texture_to_load.width;

    if (source_width == 0 || source_width < source_lrs + 1) {
        source_width = source_lrs + 1;
    }

    uint32_t source_stride = gfx_texture_row_bytes(source_width, rdp.texture_to_load.siz);
    uint32_t source_x_offset = gfx_texture_byte_offset(source_uls, rdp.texture_to_load.siz);
    uint32_t row_bytes = gfx_texture_row_bytes(width + (rdp.texture_to_load.siz == G_IM_SIZ_4b ? (source_uls & 1) : 0),
                                               rdp.texture_to_load.siz);
    uint32_t size_bytes = row_bytes * height;
    rdp.loaded_texture[loadSlot].shadow = NULL;
    uint32_t source_size_bytes = height > 0 ? ((height - 1) * source_stride) + row_bytes : 0;
    const uint8_t* source_addr = rdp.texture_to_load.addr + (size_t)source_ult * source_stride + source_x_offset;
#if GFX_PSP_GE
    const uint8_t sourceNibbleOffset = rdp.texture_to_load.siz == G_IM_SIZ_4b ? (source_uls & 1) : 0;
    const bool sameStaticTexture =
        (size_bytes <= 4096U) &&
        gfx_loaded_texture_matches_static_cache(loadSlot, source_addr, size_bytes, source_size_bytes,
                                                source_stride, sourceNibbleOffset);
#endif

    rdp.loaded_texture[loadSlot].size_bytes = size_bytes;
    rdp.loaded_texture[loadSlot].source_size_bytes = source_size_bytes;
    rdp.loaded_texture[loadSlot].row_stride_bytes = source_stride;
    rdp.loaded_texture[loadSlot].source_nibble_offset =
        rdp.texture_to_load.siz == G_IM_SIZ_4b ? (source_uls & 1) : 0;
#if GFX_PSP_GE
    GFX_CAPTURE_CMD(rdp.loaded_texture[loadSlot].image_cmd, rdp.texture_to_load.image_cmd);
    GFX_CAPTURE_CMD(rdp.loaded_texture[loadSlot].load_cmd, sCurrentCmd);
#endif

#if GFX_PSP_GE
    if (size_bytes > 4096U) {
        gfx_log_bad_texture_source(loadSlot, "load-tile-size", source_addr, size_bytes);
        gfx_set_invalid_loaded_texture(loadSlot);
        gfx_set_invalid_texture_tile(loadSlot);
    } else {
        rdp.loaded_texture[loadSlot].addr = source_addr;
        gfx_get_texture_tile(loadSlot)->uls = uls;
        gfx_get_texture_tile(loadSlot)->ult = ult;
        gfx_get_texture_tile(loadSlot)->lrs = lrs;
        gfx_get_texture_tile(loadSlot)->lrt = lrt;
    }
#else
    assert(size_bytes <= 4096 && "bug: too big texture");
    rdp.loaded_texture[loadSlot].addr = source_addr;
    gfx_get_texture_tile(loadSlot)->uls = uls;
    gfx_get_texture_tile(loadSlot)->ult = ult;
    gfx_get_texture_tile(loadSlot)->lrs = lrs;
    gfx_get_texture_tile(loadSlot)->lrt = lrt;
#endif

#if GFX_PSP_GE
    if (!sameStaticTexture) {
        rdp.textures_changed[loadSlot] = true;
        gfx_mark_tri_pipeline_dirty();
    }
#else
    rdp.textures_changed[loadSlot] = true;
    gfx_mark_tri_pipeline_dirty();
#endif
}


static uint8_t color_comb_component(uint32_t v) {
    switch (v) {
        case G_CCMUX_TEXEL0:
            return CC_TEXEL0;
        case G_CCMUX_TEXEL1:
            return CC_TEXEL1;
        case G_CCMUX_PRIMITIVE:
            return CC_PRIM;
        case G_CCMUX_SHADE:
            return CC_SHADE;
        case G_CCMUX_ENVIRONMENT:
            return CC_ENV;
        case G_CCMUX_TEXEL0_ALPHA:
            return CC_TEXEL0A;
        case G_CCMUX_LOD_FRACTION:
            return CC_LOD;
        default:
            return CC_0;
    }
}

static inline uint32_t color_comb(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    return color_comb_component(a) |
           (color_comb_component(b) << 3) |
           (color_comb_component(c) << 6) |
           (color_comb_component(d) << 9);
}

static bool gfx_cc_is_two_cycle_texture_tint(uint32_t a0, uint32_t b0, uint32_t c0, uint32_t d0, uint32_t a1,
                                             uint32_t b1, uint32_t c1, uint32_t d1) {
    return ((a0 == G_CCMUX_TEXEL0) || (a0 == G_CCMUX_TEXEL1)) &&
           ((b0 == G_CCMUX_PRIMITIVE) || (b0 == G_CCMUX_TEXEL0)) &&
           ((c0 == G_CCMUX_ENV_ALPHA) || (c0 == G_CCMUX_PRIM_LOD_FRAC)) && (d0 == G_CCMUX_TEXEL0) &&
           (a1 == G_CCMUX_PRIMITIVE) && (b1 == G_CCMUX_ENVIRONMENT) && (c1 == G_CCMUX_COMBINED) &&
           (d1 == G_CCMUX_ENVIRONMENT);
}

static bool gfx_cc_is_two_cycle_texture_shade_prim_tint(uint32_t a0, uint32_t b0, uint32_t c0, uint32_t d0,
                                                        uint32_t a1, uint32_t b1, uint32_t c1, uint32_t d1) {
    return (a0 == G_CCMUX_TEXEL1) && (b0 == G_CCMUX_TEXEL0) && (c0 == G_CCMUX_PRIM_LOD_FRAC) &&
           (d0 == G_CCMUX_TEXEL0) && (a1 == G_CCMUX_SHADE) && (b1 == G_CCMUX_PRIMITIVE) &&
           (c1 == G_CCMUX_COMBINED) && (d1 == G_CCMUX_PRIMITIVE);
}

static bool gfx_cc_is_two_cycle_texture_blend_mul_color(uint32_t a0, uint32_t b0, uint32_t c0, uint32_t d0,
                                                        uint32_t a1, uint32_t b1, uint32_t c1, uint32_t d1,
                                                        uint32_t mixSource) {
    return (a0 == G_CCMUX_TEXEL1) && (b0 == G_CCMUX_TEXEL0) && (c0 == mixSource) &&
           (d0 == G_CCMUX_TEXEL0) && (a1 == G_CCMUX_COMBINED) && (b1 == (G_CCMUX_0 & 0xF)) &&
           ((c1 == G_CCMUX_SHADE) || (c1 == G_CCMUX_PRIMITIVE)) && (d1 == (G_CCMUX_0 & 0x7));
}

static bool gfx_cc_is_alpha_two_texture_blend(uint32_t a, uint32_t b, uint32_t c, uint32_t d,
                                               uint32_t mixSource) {
    return (a == G_ACMUX_TEXEL1) && (b == G_ACMUX_TEXEL0) && (c == mixSource) &&
           (d == G_ACMUX_TEXEL0);
}

static bool gfx_cc_is_texture_prim_env_blend(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    if (c != G_CCMUX_TEXEL0) {
        return false;
    }

    return ((a == G_CCMUX_PRIMITIVE) && (b == G_CCMUX_ENVIRONMENT) && (d == G_CCMUX_ENVIRONMENT)) ||
           ((a == G_CCMUX_ENVIRONMENT) && (b == G_CCMUX_PRIMITIVE) && (d == G_CCMUX_PRIMITIVE));
}

static bool gfx_cc_is_color_mul(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t lhs, uint32_t rhs) {
    return (b == (G_CCMUX_0 & 0xF)) && (d == (G_CCMUX_0 & 0x7)) &&
           (((a == lhs) && (c == rhs)) || ((a == rhs) && (c == lhs)));
}

static bool gfx_cc_is_one(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    return (a == G_ACMUX_0) && (b == G_ACMUX_0) && (c == G_ACMUX_0) && (d == G_ACMUX_1);
}

static bool gfx_cc_is_combined_mul_primitive(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    return (a == G_ACMUX_COMBINED) && (b == G_ACMUX_0) && (c == G_ACMUX_PRIMITIVE) &&
           (d == G_ACMUX_0);
}

static bool gfx_cc_is_combined_mul_shade(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    return (a == G_ACMUX_COMBINED) && (b == G_ACMUX_0) && (c == G_ACMUX_SHADE) &&
           (d == G_ACMUX_0);
}

static bool gfx_cc_is_combined_mul_environment(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    return (a == G_ACMUX_COMBINED) && (b == G_ACMUX_0) && (c == G_ACMUX_ENVIRONMENT) &&
           (d == G_ACMUX_0);
}

static bool gfx_cc_is_two_texture_prim_lod_tint(uint32_t rgbA0, uint32_t rgbB0, uint32_t rgbC0,
                                                uint32_t rgbD0, uint32_t alphaA0, uint32_t alphaB0,
                                                uint32_t alphaC0, uint32_t alphaD0, uint32_t rgbA1,
                                                uint32_t rgbB1, uint32_t rgbC1, uint32_t rgbD1,
                                                uint32_t alphaA1, uint32_t alphaB1, uint32_t alphaC1,
                                                uint32_t alphaD1) {
    return (rgbA0 == G_CCMUX_TEXEL1) && (rgbB0 == G_CCMUX_PRIMITIVE) &&
           (rgbC0 == G_CCMUX_PRIM_LOD_FRAC) && (rgbD0 == G_CCMUX_TEXEL0) &&
           (alphaA0 == G_ACMUX_TEXEL1) && (alphaB0 == G_ACMUX_TEXEL0) &&
           (alphaC0 == G_ACMUX_PRIM_LOD_FRAC) && (alphaD0 == G_ACMUX_TEXEL0) &&
           (rgbA1 == G_CCMUX_PRIMITIVE) && (rgbB1 == G_CCMUX_ENVIRONMENT) &&
           (rgbC1 == G_CCMUX_COMBINED) && (rgbD1 == G_CCMUX_ENVIRONMENT) &&
           gfx_cc_is_combined_mul_primitive(alphaA1, alphaB1, alphaC1, alphaD1);
}

static bool gfx_cc_is_weather_crossfade_tint(uint32_t rgbA0, uint32_t rgbB0, uint32_t rgbC0,
                                              uint32_t rgbD0, uint32_t alphaA0, uint32_t alphaB0,
                                              uint32_t alphaC0, uint32_t alphaD0, uint32_t rgbA1,
                                              uint32_t rgbB1, uint32_t rgbC1, uint32_t rgbD1,
                                              uint32_t alphaA1, uint32_t alphaB1, uint32_t alphaC1,
                                              uint32_t alphaD1) {
    return (rgbA0 == G_CCMUX_TEXEL1) && (rgbB0 == G_CCMUX_TEXEL0) &&
           (rgbC0 == G_CCMUX_PRIM_LOD_FRAC) && (rgbD0 == G_CCMUX_TEXEL0) &&
           (alphaA0 == G_ACMUX_TEXEL1) && (alphaB0 == G_ACMUX_TEXEL0) &&
           ((alphaC0 == G_ACMUX_ENVIRONMENT) || (alphaC0 == G_ACMUX_PRIM_LOD_FRAC)) &&
           (alphaD0 == G_ACMUX_TEXEL0) &&
           (rgbA1 == G_CCMUX_PRIMITIVE) && (rgbB1 == G_CCMUX_ENVIRONMENT) &&
           (rgbC1 == G_CCMUX_COMBINED) && (rgbD1 == G_CCMUX_ENVIRONMENT) &&
           gfx_cc_is_combined_mul_primitive(alphaA1, alphaB1, alphaC1, alphaD1);
}

static bool gfx_cc_is_two_texture_self_modulated_tint(uint32_t rgbA0, uint32_t rgbB0, uint32_t rgbC0,
                                                       uint32_t rgbD0, uint32_t alphaA0, uint32_t alphaB0,
                                                       uint32_t alphaC0, uint32_t alphaD0, uint32_t rgbA1,
                                                       uint32_t rgbB1, uint32_t rgbC1, uint32_t rgbD1,
                                                       uint32_t alphaA1, uint32_t alphaB1, uint32_t alphaC1,
                                                       uint32_t alphaD1) {
    return (rgbA0 == G_CCMUX_TEXEL1) && (rgbB0 == G_CCMUX_PRIMITIVE) &&
           (rgbC0 == G_CCMUX_TEXEL0) && (rgbD0 == G_CCMUX_TEXEL0) &&
           gfx_cc_is_alpha_two_texture_blend(alphaA0, alphaB0, alphaC0, alphaD0,
                                              G_ACMUX_PRIM_LOD_FRAC) &&
           (rgbA1 == G_CCMUX_PRIMITIVE) && (rgbB1 == G_CCMUX_ENVIRONMENT) &&
           (rgbC1 == G_CCMUX_COMBINED) && (rgbD1 == G_CCMUX_ENVIRONMENT) &&
           gfx_cc_is_combined_mul_primitive(alphaA1, alphaB1, alphaC1, alphaD1);
}

static bool gfx_cc_is_two_texture_lod_tint(uint32_t rgbA0, uint32_t rgbB0, uint32_t rgbC0,
                                           uint32_t rgbD0, uint32_t alphaA0, uint32_t alphaB0,
                                           uint32_t alphaC0, uint32_t alphaD0, uint32_t rgbA1,
                                           uint32_t rgbB1, uint32_t rgbC1, uint32_t rgbD1,
                                           uint32_t alphaA1, uint32_t alphaB1, uint32_t alphaC1,
                                           uint32_t alphaD1) {
    return (rgbA0 == G_CCMUX_TEXEL1) && (rgbB0 == G_CCMUX_TEXEL0) &&
           (rgbC0 == G_CCMUX_LOD_FRACTION) && (rgbD0 == G_CCMUX_TEXEL0) &&
           gfx_cc_is_alpha_two_texture_blend(alphaA0, alphaB0, alphaC0, alphaD0,
                                              G_ACMUX_LOD_FRACTION) &&
           (rgbA1 == G_CCMUX_PRIMITIVE) && (rgbB1 == G_CCMUX_ENVIRONMENT) &&
           (rgbC1 == G_CCMUX_COMBINED) && (rgbD1 == G_CCMUX_ENVIRONMENT) &&
           gfx_cc_is_combined_mul_primitive(alphaA1, alphaB1, alphaC1, alphaD1);
}

static bool gfx_cc_is_single_texture_prim_lod_tint(uint32_t rgbA0, uint32_t rgbB0, uint32_t rgbC0,
                                                   uint32_t rgbD0, uint32_t rgbA1, uint32_t rgbB1,
                                                   uint32_t rgbC1, uint32_t rgbD1) {
    return (rgbA0 == G_CCMUX_TEXEL0) && (rgbB0 == G_CCMUX_PRIMITIVE) &&
           (rgbC0 == G_CCMUX_PRIM_LOD_FRAC) && (rgbD0 == G_CCMUX_TEXEL0) &&
           (rgbA1 == G_CCMUX_PRIMITIVE) && (rgbB1 == G_CCMUX_ENVIRONMENT) &&
           (rgbC1 == G_CCMUX_COMBINED) && (rgbD1 == G_CCMUX_ENVIRONMENT);
}

static bool gfx_cc_is_standalone_heart_tint(uint32_t rgbA0, uint32_t rgbB0, uint32_t rgbC0,
                                            uint32_t rgbD0, uint32_t alphaA0, uint32_t alphaB0,
                                            uint32_t alphaC0, uint32_t alphaD0, uint32_t rgbA1,
                                            uint32_t rgbB1, uint32_t rgbC1, uint32_t rgbD1,
                                            uint32_t alphaA1, uint32_t alphaB1, uint32_t alphaC1,
                                            uint32_t alphaD1) {
    return (alphaA0 == G_ACMUX_0) && (alphaB0 == G_ACMUX_0) &&
           (alphaC0 == G_ACMUX_0) && (alphaD0 == G_ACMUX_TEXEL0) &&
           (alphaA1 == G_ACMUX_0) && (alphaB1 == G_ACMUX_0) &&
           (alphaC1 == G_ACMUX_0) && (alphaD1 == G_ACMUX_COMBINED) &&
           (rgbA0 == G_CCMUX_TEXEL0) && (rgbB0 == G_CCMUX_PRIMITIVE) &&
           (rgbC0 == G_CCMUX_ENV_ALPHA) && (rgbD0 == G_CCMUX_TEXEL0) &&
           (rgbA1 == G_CCMUX_PRIMITIVE) && (rgbB1 == G_CCMUX_ENVIRONMENT) &&
           (rgbC1 == G_CCMUX_COMBINED) && (rgbD1 == G_CCMUX_ENVIRONMENT);
}

static void gfx_dp_set_combine_mode(uint32_t rgb, uint32_t alpha, bool color_mul_env, bool color_mul_prim,
                                    bool texture_blend, bool texture_blend_shade, bool two_texture_blend,
                                    bool two_texture_blend_uses_prim_lod, bool two_texture_alpha_blend,
                                    bool alpha_mul_env, bool flame_texture_atlas,
                                    bool texture_tint_uses_prim_lod,
                                    bool texture_tint_uses_env_alpha, bool arrow_glow, bool texture_add) {
    uint32_t combineMode = rgb | (alpha << 12);

    if (texture_add) {
        combineMode |= SHADER_OPT_TEXTURE_ADD;
    } else if (texture_blend) {
        combineMode |= texture_blend_shade ? SHADER_OPT_TEXTURE_BLEND_SHADE : SHADER_OPT_TEXTURE_BLEND;
    }
    if ((rdp.combine_mode == combineMode) && (rdp.combine_color_mul_env == color_mul_env) &&
        (rdp.combine_color_mul_prim == color_mul_prim) &&
        (rdp.combine_two_texture_blend == two_texture_blend) &&
        (rdp.combine_two_texture_blend_uses_prim_lod == two_texture_blend_uses_prim_lod) &&
        (rdp.combine_two_texture_alpha_blend == two_texture_alpha_blend) &&
        (rdp.combine_arrow_glow == arrow_glow) &&
        (rdp.combine_alpha_mul_env == alpha_mul_env) &&
        (rdp.combine_flame_texture_atlas == flame_texture_atlas) &&
        (rdp.combine_texture_tint_uses_prim_lod == texture_tint_uses_prim_lod) &&
        (rdp.combine_texture_tint_uses_env_alpha == texture_tint_uses_env_alpha)) {
        return;
    }
    rdp.combine_mode = combineMode;
    rdp.combine_color_mul_env = color_mul_env;
    rdp.combine_color_mul_prim = color_mul_prim;
    rdp.combine_two_texture_blend = two_texture_blend;
    rdp.combine_two_texture_blend_uses_prim_lod = two_texture_blend_uses_prim_lod;
    rdp.combine_two_texture_alpha_blend = two_texture_alpha_blend;
    rdp.combine_arrow_glow = arrow_glow;
    rdp.combine_alpha_mul_env = alpha_mul_env;
    rdp.combine_flame_texture_atlas = flame_texture_atlas;
    rdp.combine_texture_tint_uses_prim_lod = texture_tint_uses_prim_lod;
    rdp.combine_texture_tint_uses_env_alpha = texture_tint_uses_env_alpha;
    gfx_mark_tri_pipeline_dirty();
}

/* Decoded form of one SETCOMBINE command. The decoder below depends only on the
 * two command words and the RDP cycle type, so its result can be memoized. */
struct GfxCombineDecode {
    uint32_t rgb, alpha;
    bool color_mul_env, color_mul_prim, texture_blend, texture_blend_shade, two_texture_blend,
        two_texture_blend_uses_prim_lod, two_texture_alpha_blend, alpha_mul_env, flame_texture_atlas,
        texture_tint_uses_prim_lod, texture_tint_uses_env_alpha, arrow_glow, texture_add;
};

static GFX_DL_HANDLER void gfx_dp_decode_combine(uint32_t w0, uint32_t w1, struct GfxCombineDecode* out) {
#define COMB_FIELD(word, pos, width) (((word) >> (pos)) & ((1U << (width)) - 1))
    uint32_t rgbA0 = COMB_FIELD(w0, 20, 4);
    uint32_t rgbB0 = COMB_FIELD(w1, 28, 4);
    uint32_t rgbC0 = COMB_FIELD(w0, 15, 5);
    uint32_t rgbD0 = COMB_FIELD(w1, 15, 3);
    uint32_t alphaA0 = COMB_FIELD(w0, 12, 3);
    uint32_t alphaB0 = COMB_FIELD(w1, 12, 3);
    uint32_t alphaC0 = COMB_FIELD(w0, 9, 3);
    uint32_t alphaD0 = COMB_FIELD(w1, 9, 3);
    uint32_t rgbA1 = COMB_FIELD(w0, 5, 4);
    uint32_t rgbB1 = COMB_FIELD(w1, 24, 4);
    uint32_t rgbC1 = COMB_FIELD(w0, 0, 5);
    uint32_t rgbD1 = COMB_FIELD(w1, 6, 3);
    uint32_t alphaA1 = COMB_FIELD(w1, 21, 3);
    uint32_t alphaB1 = COMB_FIELD(w1, 3, 3);
    uint32_t alphaC1 = COMB_FIELD(w1, 18, 3);
    uint32_t alphaD1 = COMB_FIELD(w1, 0, 3);
    bool colorMulTexelShade =
        gfx_cc_is_color_mul(rgbA0, rgbB0, rgbC0, rgbD0, G_CCMUX_TEXEL0, G_CCMUX_SHADE);
    bool colorMulEnv = colorMulTexelShade &&
                       gfx_cc_is_color_mul(rgbA1, rgbB1, rgbC1, rgbD1, G_CCMUX_ENVIRONMENT,
                                           G_CCMUX_COMBINED);
    bool colorMulPrim = colorMulTexelShade &&
                        gfx_cc_is_color_mul(rgbA1, rgbB1, rgbC1, rgbD1, G_CCMUX_COMBINED,
                                            G_CCMUX_PRIMITIVE);
    bool colorMulShadePrim =
        gfx_cc_is_color_mul(rgbA0, rgbB0, rgbC0, rgbD0, G_CCMUX_SHADE, G_CCMUX_PRIMITIVE);
    bool textureBlend = gfx_cc_is_texture_prim_env_blend(rgbA0, rgbB0, rgbC0, rgbD0);
    bool textureBlendShade = false;
    bool twoTextureBlend = false;
    bool twoTextureBlendUsesPrimLod = false;
    bool twoTextureAlphaBlend = false;
    bool arrowGlow = false;
    bool textureAdd = false;
    bool alphaMulEnv = false;
    bool flameTextureAtlas = false;
    bool textureTintUsesPrimLod = false;
    bool singleTexturePrimLodTint = false;
    bool singleTextureEnvAlphaTint = false;
    uint32_t rgbComb = color_comb(rgbA0, rgbB0, rgbC0, rgbD0);
    uint32_t alphaComb = color_comb(alphaA0, alphaB0, alphaC0, alphaD0);

#if GFX_PSP_GE
    if ((rgbA0 == G_CCMUX_1) && (rgbB0 == (G_CCMUX_0 & 0xF)) &&
        (rgbC0 == G_CCMUX_PRIMITIVE) && (rgbD0 == G_CCMUX_TEXEL0) &&
        (alphaA0 == G_ACMUX_0) && (alphaB0 == G_ACMUX_0) &&
        (alphaC0 == G_ACMUX_0) && (alphaD0 == G_ACMUX_TEXEL0) &&
        (((rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_1CYCLE) ||
         ((rgbA1 == (G_CCMUX_0 & 0xF)) && (rgbB1 == (G_CCMUX_0 & 0xF)) &&
          (rgbC1 == G_CCMUX_0) && (rgbD1 == G_CCMUX_COMBINED) &&
          (alphaA1 == G_ACMUX_0) && (alphaB1 == G_ACMUX_0) &&
          (alphaC1 == G_ACMUX_0) && (alphaD1 == G_ACMUX_COMBINED)))) {
        /* A regular bomb adds its animated PRIMITIVE red to the IA8 body
         * texture. GU implements that addition directly, including RGB
         * saturation and the texture's independent alpha silhouette. */
        rgbComb = color_comb(G_CCMUX_TEXEL0, G_CCMUX_0, G_CCMUX_PRIMITIVE, G_CCMUX_0);
        textureAdd = true;
    }

    /*
     * The compact PSP combiner has no representation for the constant-one input. Canonicalize
     * (1 - 0) * source + 0 to source before that input is discarded. UI masks such as the ocarina
     * treble clef use this form to take their RGB directly from PRIMITIVE.
     */
    if ((rgbA0 == G_CCMUX_1) && (rgbB0 == (G_CCMUX_0 & 0xF)) && (rgbD0 == (G_CCMUX_0 & 0x7))) {
        rgbComb = color_comb(G_CCMUX_0, G_CCMUX_0, G_CCMUX_0, rgbC0);
    }
    if ((alphaA0 == G_ACMUX_1) && (alphaB0 == G_ACMUX_0) && (alphaD0 == G_ACMUX_0)) {
        alphaComb = color_comb(G_ACMUX_0, G_ACMUX_0, G_ACMUX_0, alphaC0);
    }

    if (colorMulShadePrim) {
        /* The GU has one vertex-color input. Keep SHADE as that input and
         * apply the constant PRIMITIVE tint on the CPU. */
        rgbComb = color_comb(G_CCMUX_0, G_CCMUX_0, G_CCMUX_0, G_CCMUX_SHADE);
        colorMulPrim = true;
    }

    if (((rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_2CYCLE) &&
        gfx_cc_is_one(alphaA0, alphaB0, alphaC0, alphaD0)) {
        if (gfx_cc_is_combined_mul_primitive(alphaA1, alphaB1, alphaC1, alphaD1)) {
            alphaComb = color_comb(G_ACMUX_0, G_ACMUX_0, G_ACMUX_0, G_ACMUX_PRIMITIVE);
        } else if (gfx_cc_is_combined_mul_shade(alphaA1, alphaB1, alphaC1, alphaD1)) {
            // Zora's Domain waterfall foam fades to transparent at the outer vertices.
            alphaComb = color_comb(G_ACMUX_0, G_ACMUX_0, G_ACMUX_0, G_ACMUX_SHADE);
        }
    }

    if (gfx_cc_is_two_cycle_texture_blend_mul_color(rgbA0, rgbB0, rgbC0, rgbD0, rgbA1, rgbB1, rgbC1,
                                                    rgbD1, G_CCMUX_ENV_ALPHA) ||
        gfx_cc_is_two_cycle_texture_blend_mul_color(rgbA0, rgbB0, rgbC0, rgbD0, rgbA1, rgbB1, rgbC1,
                                                    rgbD1, G_CCMUX_LOD_FRACTION)) {
        twoTextureBlend = true;
        /* The PSP has no RDP LOD/tile combiner. OoT's fixed two-tile materials
         * program prim_lod_frac alongside LOD_FRACTION, so use that value as
         * the blend factor for the two GU passes. */
        twoTextureBlendUsesPrimLod = rgbC0 == G_CCMUX_LOD_FRACTION;
        /* Temple of Time floors use both SHADE and PRIMITIVE variants of
         * this crossfade. Preserve the multiplier instead of losing the
         * second texture (or replacing its blue lighting with vertex RGB). */
        rgbComb = color_comb(G_CCMUX_TEXEL0, G_CCMUX_0, rgbC1, G_CCMUX_0);
        if (gfx_cc_is_combined_mul_primitive(alphaA1, alphaB1, alphaC1, alphaD1)) {
            alphaComb = color_comb(G_ACMUX_0, G_ACMUX_0, G_ACMUX_0, G_ACMUX_PRIMITIVE);
        }
    }

    if (((rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_2CYCLE) &&
        gfx_cc_is_combined_mul_environment(alphaA1, alphaB1, alphaC1, alphaD1)) {
        /* Cycle two modulates the first cycle's alpha by ENVIRONMENT. The GU only evaluates the
         * compacted first-cycle combiner, so apply that multiplier to the emitted vertex alpha.
         * Among other uses, the Gerudo Training Ground eye statues set ENVIRONMENT alpha to zero
         * until they have been hit. */
        alphaMulEnv = true;
    }

    if (twoTextureBlend &&
        gfx_cc_is_alpha_two_texture_blend(alphaA0, alphaB0, alphaC0, alphaD0,
                                          twoTextureBlendUsesPrimLod ? G_ACMUX_LOD_FRACTION
                                                                     : G_ACMUX_ENVIRONMENT)) {
        /* The GU pass samples TEXEL0 first and TEXEL1 second. Canonicalize the
         * alpha combiner so each pass takes alpha from its currently-bound texture. Preserve cycle-two
         * PRIMITIVE or SHADE opacity here; the CPU separately supplies an ENVIRONMENT multiplier. */
        if (gfx_cc_is_combined_mul_primitive(alphaA1, alphaB1, alphaC1, alphaD1)) {
            alphaComb = color_comb(G_ACMUX_TEXEL0, G_ACMUX_0, G_ACMUX_PRIMITIVE, G_ACMUX_0);
        } else if (gfx_cc_is_combined_mul_shade(alphaA1, alphaB1, alphaC1, alphaD1)) {
            alphaComb = color_comb(G_ACMUX_TEXEL0, G_ACMUX_0, G_ACMUX_SHADE, G_ACMUX_0);
        } else {
            alphaComb = color_comb(G_ACMUX_0, G_ACMUX_0, G_ACMUX_0, G_ACMUX_TEXEL0);
        }
        twoTextureAlphaBlend = true;
    }

    if (gfx_cc_is_two_cycle_texture_tint(rgbA0, rgbB0, rgbC0, rgbD0, rgbA1, rgbB1, rgbC1, rgbD1)) {
        rgbComb = color_comb(G_CCMUX_TEXEL0, G_CCMUX_0, G_CCMUX_PRIMITIVE, G_CCMUX_0);
        if (gfx_cc_is_combined_mul_primitive(alphaA1, alphaB1, alphaC1, alphaD1) &&
            !gfx_cc_is_one(alphaA0, alphaB0, alphaC0, alphaD0)) {
            alphaComb = color_comb(G_ACMUX_TEXEL0, G_ACMUX_0, G_ACMUX_PRIMITIVE, G_ACMUX_0);
        } else if (gfx_cc_is_one(alphaA1, alphaB1, alphaC1, alphaD1)) {
            alphaComb = color_comb(G_ACMUX_0, G_ACMUX_0, G_ACMUX_0, G_ACMUX_1);
        }
        textureBlend = true;

        if (((rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_2CYCLE) &&
            (rgbA0 == G_CCMUX_TEXEL1) && (rgbB0 == G_CCMUX_PRIMITIVE) &&
            (rgbC0 == G_CCMUX_ENV_ALPHA) &&
            (alphaA0 == G_ACMUX_TEXEL1) &&
            ((alphaB0 == G_ACMUX_1) || (alphaB0 == G_ACMUX_0)) &&
            (alphaC0 == G_ACMUX_ENVIRONMENT) && (alphaD0 == G_ACMUX_TEXEL0) &&
            gfx_cc_is_combined_mul_primitive(alphaA1, alphaB1, alphaC1, alphaD1)) {
            /* Fire, ice and light arrows add two independently scrolling
             * intensity masks before tinting them. Approximate that coverage
             * with the GU's two translucent passes, retaining both masks and
             * the animated primitive opacity. The single-map fallback loses
             * the surrounding shimmer, especially on the ice arrow. */
            twoTextureBlend = true;
            twoTextureAlphaBlend = true;
            arrowGlow = true;
        }
    }

    if (((rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_2CYCLE) &&
        (rgbA0 == G_CCMUX_TEXEL0) && (rgbB0 == G_CCMUX_SHADE) &&
        (rgbC0 == G_CCMUX_PRIM_LOD_FRAC) && (rgbD0 == G_CCMUX_ENVIRONMENT) &&
        (rgbA1 == G_CCMUX_PRIMITIVE) && (rgbB1 == G_CCMUX_ENVIRONMENT) &&
        (rgbC1 == G_CCMUX_COMBINED) && (rgbD1 == G_CCMUX_ENVIRONMENT) &&
        gfx_cc_is_one(alphaA0, alphaB0, alphaC0, alphaD0) &&
        gfx_cc_is_one(alphaA1, alphaB1, alphaC1, alphaD1)) {
        /* Odd Mushroom/Potion shells use (TEXEL0-SHADE)*PRIM_LOD_FRAC+ENV,
         * then tint that result between ENV and PRIM. The compact combiner
         * has no PRIM_LOD_FRAC input: it otherwise discards TEXEL0 entirely
         * and renders a flat ENV color. Retain the generated reflection map
         * with a GU tint approximation. The subtractive lighting equation
         * cannot be expressed by GU's single texture/color operation. */
        rgbComb = color_comb(G_CCMUX_TEXEL0, G_CCMUX_0, G_CCMUX_PRIMITIVE, G_CCMUX_0);
        /* Both item display lists set primitive alpha to 255. Keep the I8
         * reflection out of alpha, including in their texture-edge mode. */
        alphaComb = color_comb(G_ACMUX_0, G_ACMUX_0, G_ACMUX_0, G_ACMUX_PRIMITIVE);
        textureBlend = true;
    }

    if (((rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_2CYCLE) &&
        (rgbA0 == G_CCMUX_TEXEL0) && (rgbB0 == (G_CCMUX_0 & 0xF)) &&
        (rgbC0 == G_CCMUX_ENV_ALPHA) && (rgbD0 == G_CCMUX_TEXEL1) &&
        (rgbA1 == G_CCMUX_PRIMITIVE) && (rgbB1 == G_CCMUX_ENVIRONMENT) &&
        (rgbC1 == G_CCMUX_COMBINED) && (rgbD1 == G_CCMUX_ENVIRONMENT) &&
        (alphaA0 == G_ACMUX_TEXEL0) && (alphaB0 == G_ACMUX_1) &&
        (alphaC0 == G_ACMUX_ENVIRONMENT) && (alphaD0 == G_ACMUX_TEXEL1) &&
        gfx_cc_is_combined_mul_primitive(alphaA1, alphaB1, alphaC1, alphaD1)) {
        /* Freezard breath uses TEXEL1 as the soft cloud silhouette. The
         * compact combiner drops its subtractive coverage equation and
         * exposes the billboard triangle. Use that silhouette directly on
         * GU, retaining tint and per-particle fade instead of adding the
         * scrolling TEXEL0 noise outside the cloud. */
        rgbComb = color_comb(G_CCMUX_TEXEL1, G_CCMUX_0, G_CCMUX_PRIMITIVE, G_CCMUX_0);
        alphaComb = color_comb(G_ACMUX_TEXEL1, G_ACMUX_0, G_ACMUX_PRIMITIVE, G_ACMUX_0);
        textureBlend = true;
    }

    textureTintUsesPrimLod =
        gfx_cc_is_two_texture_prim_lod_tint(rgbA0, rgbB0, rgbC0, rgbD0, alphaA0, alphaB0, alphaC0,
                                            alphaD0, rgbA1, rgbB1, rgbC1, rgbD1, alphaA1, alphaB1,
                                            alphaC1, alphaD1);

    if (textureTintUsesPrimLod) {
        /* Both intensity maps contribute RGB and alpha. Weight each directly by PRIM_LOD_FRAC; the generic
         * two-pass compensation assumes an opaque TEXEL0 and makes translucent intensity pairs too bright. */
        twoTextureBlend = true;
        twoTextureBlendUsesPrimLod = true;
        twoTextureAlphaBlend = true;
    }

    if (gfx_cc_is_weather_crossfade_tint(rgbA0, rgbB0, rgbC0, rgbD0, alphaA0, alphaB0,
                                         alphaC0, alphaD0, rgbA1, rgbB1, rgbC1, rgbD1,
                                         alphaA1, alphaB1, alphaC1, alphaD1)) {
        /* The desert sandstorm and Song of Storms fullscreen overlay both crossfade independently scrolling
         * maps with PRIM_LOD_FRAC. ENV_ALPHA-driven silhouettes such as the sun remain on the single-pass
         * texture-alpha path instead of becoming rectangular framebuffer layers. */
        rgbComb = color_comb(G_CCMUX_TEXEL0, G_CCMUX_0, G_CCMUX_PRIMITIVE, G_CCMUX_0);
        alphaComb = color_comb(G_ACMUX_TEXEL0, G_ACMUX_0, G_ACMUX_PRIMITIVE, G_ACMUX_0);
        textureBlend = true;
        twoTextureBlend = true;
        twoTextureBlendUsesPrimLod = true;
        /* Desert TEXEL1 is fully opaque; Song of Storms crossfades alpha from both intensity maps. */
        twoTextureAlphaBlend = alphaC0 == G_ACMUX_PRIM_LOD_FRAC;
    }

    if (gfx_cc_is_two_texture_self_modulated_tint(rgbA0, rgbB0, rgbC0, rgbD0, alphaA0, alphaB0,
                                                   alphaC0, alphaD0, rgbA1, rgbB1, rgbC1, rgbD1,
                                                   alphaA1, alphaB1, alphaC1, alphaD1)) {
        /* Effects such as the treasure-chest light rays use two intensity maps for coverage and multiply the
         * interpolated result by the animated PRIMITIVE alpha. Preserve both maps with the two GU passes; the
         * compact one-texture fallback otherwise turns the fading glow into a solid sheet. */
        rgbComb = color_comb(G_CCMUX_TEXEL0, G_CCMUX_0, G_CCMUX_PRIMITIVE, G_CCMUX_0);
        alphaComb = color_comb(G_ACMUX_TEXEL0, G_ACMUX_0, G_ACMUX_PRIMITIVE, G_ACMUX_0);
        textureBlend = true;
        twoTextureBlend = true;
        twoTextureBlendUsesPrimLod = true;
        twoTextureAlphaBlend = true;
    }

    if (gfx_cc_is_two_texture_lod_tint(rgbA0, rgbB0, rgbC0, rgbD0, alphaA0, alphaB0, alphaC0,
                                       alphaD0, rgbA1, rgbB1, rgbC1, rgbD1, alphaA1, alphaB1,
                                       alphaC1, alphaD1)) {
        /* Fixed-LOD portal materials program PRIM_LOD_FRAC as the two-tile blend factor. Leaving LOD_FRACTION
         * in the compact PSP combiner incorrectly turns it into distance shading, making nearby glows black. */
        rgbComb = color_comb(G_CCMUX_TEXEL0, G_CCMUX_0, G_CCMUX_PRIMITIVE, G_CCMUX_0);
        alphaComb = color_comb(G_ACMUX_TEXEL0, G_ACMUX_0, G_ACMUX_PRIMITIVE, G_ACMUX_0);
        textureBlend = true;
        twoTextureBlend = true;
        twoTextureBlendUsesPrimLod = true;
        twoTextureAlphaBlend = true;
    }

    singleTexturePrimLodTint =
        gfx_cc_is_single_texture_prim_lod_tint(rgbA0, rgbB0, rgbC0, rgbD0, rgbA1, rgbB1, rgbC1,
                                               rgbD1);
    /* The freestanding Piece of Heart crystal uses ENV_ALPHA for the equivalent single-texture first cycle.
     * Include its alpha cycles in the match: several unrelated I8 materials share the RGB cycles, and running
     * their textures through the statistical tint correction adds avoidable work to the display-list hot path. */
    singleTextureEnvAlphaTint =
        gfx_cc_is_standalone_heart_tint(rgbA0, rgbB0, rgbC0, rgbD0, alphaA0, alphaB0, alphaC0,
                                        alphaD0, rgbA1, rgbB1, rgbC1, rgbD1, alphaA1, alphaB1,
                                        alphaC1, alphaD1);

    flameTextureAtlas =
        ((rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_2CYCLE) &&
        (rgbA0 == G_CCMUX_TEXEL1) && (rgbB0 == G_CCMUX_PRIMITIVE) &&
        (rgbC0 == G_CCMUX_PRIM_LOD_FRAC) && (rgbD0 == G_CCMUX_TEXEL0) &&
        (rgbA1 == G_CCMUX_PRIMITIVE) && (rgbB1 == G_CCMUX_ENVIRONMENT) &&
        (rgbC1 == G_CCMUX_COMBINED) && (rgbD1 == G_CCMUX_ENVIRONMENT) &&
        (alphaA0 == G_ACMUX_TEXEL1) && (alphaB0 == G_ACMUX_1) &&
        (alphaC0 == G_ACMUX_PRIM_LOD_FRAC) && (alphaD0 == G_ACMUX_TEXEL0) &&
        gfx_cc_is_combined_mul_primitive(alphaA1, alphaB1, alphaC1, alphaD1);

    if (gfx_cc_is_two_cycle_texture_shade_prim_tint(rgbA0, rgbB0, rgbC0, rgbD0, rgbA1, rgbB1, rgbC1,
                                                     rgbD1)) {
        rgbComb = color_comb(G_CCMUX_TEXEL0, G_CCMUX_0, G_CCMUX_SHADE, G_CCMUX_0);
        textureBlend = true;
        textureBlendShade = true;
    }
#endif

    out->rgb = rgbComb;
    out->alpha = alphaComb;
    out->color_mul_env = colorMulEnv;
    out->color_mul_prim = colorMulPrim;
    out->texture_blend = textureBlend;
    out->texture_blend_shade = textureBlendShade;
    out->two_texture_blend = twoTextureBlend;
    out->two_texture_blend_uses_prim_lod = twoTextureBlendUsesPrimLod;
    out->two_texture_alpha_blend = twoTextureAlphaBlend;
    out->alpha_mul_env = alphaMulEnv;
    out->flame_texture_atlas = flameTextureAtlas;
    out->texture_tint_uses_prim_lod = textureTintUsesPrimLod || singleTexturePrimLodTint;
    out->texture_tint_uses_env_alpha = singleTextureEnvAlphaTint;
    out->arrow_glow = arrowGlow;
    out->texture_add = textureAdd;
#undef COMB_FIELD
}

/* Character display lists reissue a handful of combiners for every limb and
 * material (about 265 commands per frame in a busy Gerudo Fortress scene).
 * The full decoder is ~8 KB of pattern matching; running it each time evicts
 * the rest of the hot renderer from Allegrex's 16 KB instruction cache. */
/* Set-associative: a direct-mapped table already collides among the ten
 * combiners used by Gerudo guards, Link and common effects. */
#define GFX_COMBINE_MEMO_SETS 16
#define GFX_COMBINE_MEMO_WAYS 4
struct GfxCombineMemoEntry {
    uint32_t w0, w1, cycle;
    bool valid;
    struct GfxCombineDecode decode;
};
static struct GfxCombineMemoEntry sCombineMemo[GFX_COMBINE_MEMO_SETS][GFX_COMBINE_MEMO_WAYS];
static uint8_t sCombineMemoNext[GFX_COMBINE_MEMO_SETS];

static inline uint32_t gfx_combine_memo_set(uint32_t w0, uint32_t w1, uint32_t cycle) {
    return (((w0 ^ (w1 * 0x9E3779B1U) ^ cycle) * 0x85EBCA6BU) >> 28) & (GFX_COMBINE_MEMO_SETS - 1);
}

static inline const struct GfxCombineDecode* gfx_combine_memo_find(uint32_t w0, uint32_t w1, uint32_t cycle) {
    const struct GfxCombineMemoEntry* set = sCombineMemo[gfx_combine_memo_set(w0, w1, cycle)];

    for (uint32_t way = 0; way < GFX_COMBINE_MEMO_WAYS; way++) {
        if (set[way].valid && set[way].w0 == w0 && set[way].w1 == w1 && set[way].cycle == cycle) {
            return &set[way].decode;
        }
    }
    return NULL;
}

static void gfx_dp_set_combine(uint32_t w0, uint32_t w1) {
    const uint32_t cycle = rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE);
    const struct GfxCombineDecode* d = gfx_combine_memo_find(w0, w1, cycle);

    if (d == NULL) {
        const uint32_t setIndex = gfx_combine_memo_set(w0, w1, cycle);
        const uint32_t way = sCombineMemoNext[setIndex];
        struct GfxCombineMemoEntry* entry = &sCombineMemo[setIndex][way];

        sCombineMemoNext[setIndex] = (way + 1) & (GFX_COMBINE_MEMO_WAYS - 1);
        gfx_dp_decode_combine(w0, w1, &entry->decode);
        entry->w0 = w0;
        entry->w1 = w1;
        entry->cycle = cycle;
        entry->valid = true;
        d = &entry->decode;
    }

    gfx_dp_set_combine_mode(d->rgb, d->alpha, d->color_mul_env, d->color_mul_prim, d->texture_blend,
                            d->texture_blend_shade, d->two_texture_blend, d->two_texture_blend_uses_prim_lod,
                            d->two_texture_alpha_blend, d->alpha_mul_env, d->flame_texture_atlas,
                            d->texture_tint_uses_prim_lod, d->texture_tint_uses_env_alpha, d->arrow_glow,
                            d->texture_add);
}

static void gfx_dp_set_env_color(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if ((rdp.env_color.r == r) && (rdp.env_color.g == g) && (rdp.env_color.b == b) &&
        (rdp.env_color.a == a)) {
        return;
    }

    rdp.env_color.r = r;
    rdp.env_color.g = g;
    rdp.env_color.b = b;
    rdp.env_color.a = a;
    if (rdp.combine_texture_tint_uses_prim_lod || rdp.combine_texture_tint_uses_env_alpha ||
        rdp.combine_color_mul_env || rdp.combine_alpha_mul_env) {
        gfx_mark_tri_pipeline_dirty();
    }
}

static void gfx_dp_set_prim_color(uint8_t lod_frac, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if ((rdp.prim_color.r == r) && (rdp.prim_color.g == g) && (rdp.prim_color.b == b) &&
        (rdp.prim_color.a == a) && (rdp.prim_lod_frac == lod_frac)) {
        return;
    }

    rdp.prim_lod_frac = lod_frac;
    rdp.prim_color.r = r;
    rdp.prim_color.g = g;
    rdp.prim_color.b = b;
    rdp.prim_color.a = a;
    gfx_mark_tri_pipeline_dirty();
}

static void gfx_dp_set_fog_color(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if ((rdp.fog_color.r == r) && (rdp.fog_color.g == g) && (rdp.fog_color.b == b) &&
        (rdp.fog_color.a == a)) {
        return;
    }
    if (rendering_state.tri_pipeline.use_fog) {
        gfx_flush();
    }
    rdp.fog_color.r = r;
    rdp.fog_color.g = g;
    rdp.fog_color.b = b;
    rdp.fog_color.a = a;
}

static void gfx_dp_set_fill_color(uint32_t packed_color) {
    uint16_t col16 = (uint16_t)packed_color;
    uint32_t r = col16 >> 11;
    uint32_t g = (col16 >> 6) & 0x1f;
    uint32_t b = (col16 >> 1) & 0x1f;
    uint32_t a = col16 & 1;
    rdp.fill_color.r = SCALE_5_8(r);
    rdp.fill_color.g = SCALE_5_8(g);
    rdp.fill_color.b = SCALE_5_8(b);
    rdp.fill_color.a = a * 255;
}

static void gfx_dp_set_prim_depth(uint16_t z) {
    rdp.prim_depth = z;
}

static bool gfx_rectangle_covers_width(int32_t ulx, int32_t lrx) {
    return (ulx <= 0) && (lrx >= ((SCREEN_WIDTH - 1) << 2));
}

static bool gfx_rectangle_covers_screen(int32_t ulx, int32_t uly, int32_t lrx, int32_t lry) {
    return gfx_rectangle_covers_width(ulx, lrx) && (uly <= 0) && (lry >= ((SCREEN_HEIGHT - 1) << 2));
}

static void gfx_draw_rectangle(int32_t ulx, int32_t uly, int32_t lrx, int32_t lry, bool force_fullscreen,
                               bool force_full_width) {
    uint32_t saved_other_mode_h = rdp.other_mode_h;
    uint32_t cycle_type = (rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE));
    
    if (cycle_type == G_CYC_COPY) {
        rdp.other_mode_h = (rdp.other_mode_h & ~(3U << G_MDSFT_TEXTFILT)) | G_TF_POINT;
        gfx_mark_tri_pipeline_dirty();
    }
    
    // U10.2 coordinates
    float ulxf = ulx;
    float ulyf = uly;
    float lrxf = lrx;
    float lryf = lry;

    if (force_fullscreen) {
        ulxf = 0.0f;
        ulyf = 0.0f;
        lrxf = gfx_current_dimensions.width;
        lryf = gfx_current_dimensions.height;
    } else if (force_full_width) {
        ulxf = 0.0f;
        lrxf = gfx_current_dimensions.width;
        ulyf = gfx_screen_edge_y(uly);
        lryf = gfx_screen_edge_y(lry);
    } else {
        const float halfWidth = (float)gfx_current_dimensions.width * 0.5f;
        const float halfHeight = (float)gfx_current_dimensions.height * 0.5f;
        const float hudOffset = gfx_hud_anchor_offset_pixels();

        ulyf = (ulyf / (4.0f * HALF_SCREEN_HEIGHT)) - 1.0f;
        lryf = (lryf / (4.0f * HALF_SCREEN_HEIGHT)) - 1.0f;

        ulxf = ulxf / (4.0f * HALF_SCREEN_WIDTH) - 1.0f;
        lrxf = lrxf / (4.0f * HALF_SCREEN_WIDTH) - 1.0f;
        ulxf = gfx_adjust_x_for_aspect_ratio(ulxf);
        lrxf = gfx_adjust_x_for_aspect_ratio(lrxf);
        ulxf = (ulxf * halfWidth) + halfWidth + hudOffset;
        lrxf = (lrxf * halfWidth) + halfWidth + hudOffset;

        ulyf = (ulyf * halfHeight) + halfHeight;
        lryf = (lryf * halfHeight) + halfHeight;
    }
    
    struct VertexColor* ul = &rsp.loaded_vertices_2D[0];
    struct VertexColor* lr = &rsp.loaded_vertices_2D[1];
    
    ul->x = (unsigned short)ulxf;
    ul->y = (unsigned short)ulyf;

    lr->x = (unsigned short)lrxf;
    lr->y = (unsigned short)lryf;

    /* RDP rectangles bypass the RSP viewport, but still obey the RDP scissor.
     * The skybox fog filter uses a screen-sized rectangle with the letterbox
     * scissor active; expanding that scissor colors the edges of the bars. */
    struct XYWidthHeight default_viewport = {0, 0, gfx_current_dimensions.width, gfx_current_dimensions.height};
    struct XYWidthHeight viewport_saved = rdp.viewport;
    uint32_t geometry_mode_saved = rsp.geometry_mode;
    
    rdp.viewport = default_viewport;
    rdp.viewport_or_scissor_changed = true;
    /* RDP rectangles do not use RSP geometry flags, but GU only writes the
     * depth buffer while its depth unit is enabled. Preserve depth processing
     * for rectangles such as the Lens of Truth mask that request Z_UPD. */
    rsp.geometry_mode = (rdp.other_mode_l & (Z_CMP | Z_UPD)) ? G_ZBUFFER : 0;
    gfx_mark_tri_pipeline_dirty();
    
    gfx_sp_tri1_2d(0, 1, 2);
    
    rsp.geometry_mode = geometry_mode_saved;
    rdp.viewport = viewport_saved;
    rdp.viewport_or_scissor_changed = true;
    gfx_mark_tri_pipeline_dirty();
    
    if (cycle_type == G_CYC_COPY) {
        rdp.other_mode_h = saved_other_mode_h;
        gfx_mark_tri_pipeline_dirty();
    }
}

#if GFX_PSP_GE
typedef struct GfxRectAxisSegment {
    int32_t screenStart;
    int32_t screenEnd;
    int16_t texStart;
    int16_t texEnd;
} GfxRectAxisSegment;

static int gfx_split_clamped_mirror_axis(int32_t screenStart, int32_t screenEnd, int16_t texStart,
                                         int16_t texEnd, uint16_t tileOrigin, uint8_t mask,
                                         uint8_t shift, uint8_t cm, GfxRectAxisSegment segments[3]) {
    const bool split = (cm & (G_TX_MIRROR | G_TX_CLAMP)) == (G_TX_MIRROR | G_TX_CLAMP) && mask != G_TX_NOMASK;
    const float shiftScale = gfx_texture_shift_scale(shift);
    const float origin = tileOrigin * 8.0f;
    const float logicalStart = (texStart * shiftScale - origin) / 32.0f;
    const float logicalEnd = (texEnd * shiftScale - origin) / 32.0f;
    const float logicalMax = (float)((2U << mask) - 1U);
    float cuts[4] = { 0.0f, 1.0f };
    int cutCount = 2;

    if (split && logicalEnd > logicalStart) {
        const float boundaries[2] = { 0.0f, logicalMax };

        for (int i = 0; i < 2; i++) {
            const float fraction = (boundaries[i] - logicalStart) / (logicalEnd - logicalStart);

            if (fraction > 0.0f && fraction < 1.0f) {
                cuts[cutCount++] = fraction;
            }
        }
        for (int i = 1; i < cutCount; i++) {
            for (int j = i; j > 0 && cuts[j] < cuts[j - 1]; j--) {
                const float swap = cuts[j];
                cuts[j] = cuts[j - 1];
                cuts[j - 1] = swap;
            }
        }
    }

    for (int i = 0; i < cutCount - 1; i++) {
        const float f0 = cuts[i];
        const float f1 = cuts[i + 1];
        float t0 = logicalStart + (logicalEnd - logicalStart) * f0;
        float t1 = logicalStart + (logicalEnd - logicalStart) * f1;

        if (split) {
            t0 = t0 < 0.0f ? 0.0f : (t0 > logicalMax ? logicalMax : t0);
            t1 = t1 < 0.0f ? 0.0f : (t1 > logicalMax ? logicalMax : t1);
        }
        segments[i].screenStart = lroundf(screenStart + (screenEnd - screenStart) * f0);
        segments[i].screenEnd = lroundf(screenStart + (screenEnd - screenStart) * f1);
        segments[i].texStart = lroundf((origin + t0 * 32.0f) / shiftScale);
        segments[i].texEnd = lroundf((origin + t1 * 32.0f) / shiftScale);
    }

    return cutCount - 1;
}
#endif

static void gfx_dp_texture_rectangle(int32_t ulx, int32_t uly, int32_t lrx, int32_t lry, uint8_t tile, int16_t uls, int16_t ult, int16_t dsdx, int16_t dtdy, bool flip) {
    _UNUSED(tile);

    uint32_t saved_combine_mode = rdp.combine_mode;
    bool saved_combine_color_mul_env = rdp.combine_color_mul_env;
    bool saved_combine_color_mul_prim = rdp.combine_color_mul_prim;
    bool saved_combine_two_texture_blend = rdp.combine_two_texture_blend;
    bool saved_combine_two_texture_blend_uses_prim_lod = rdp.combine_two_texture_blend_uses_prim_lod;
    bool saved_combine_two_texture_alpha_blend = rdp.combine_two_texture_alpha_blend;
    bool saved_combine_arrow_glow = rdp.combine_arrow_glow;
    bool saved_combine_alpha_mul_env = rdp.combine_alpha_mul_env;
    bool saved_combine_flame_texture_atlas = rdp.combine_flame_texture_atlas;
    bool saved_combine_texture_tint_uses_prim_lod = rdp.combine_texture_tint_uses_prim_lod;
    bool saved_combine_texture_tint_uses_env_alpha = rdp.combine_texture_tint_uses_env_alpha;
    if ((rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_COPY) {
        // Per RDP Command Summary Set Tile's shift s and this dsdx should be set to 4 texels
        // Divide by 4 to get 1 instead
        dsdx >>= 2;
        
        // Color combiner is turned off in copy mode
        gfx_dp_set_combine_mode(color_comb(0, 0, 0, G_CCMUX_TEXEL0), color_comb(0, 0, 0, G_ACMUX_TEXEL0),
                                false, false, false, false, false, false, false, false, false, false, false, false, false);
        
        // Per documentation one extra pixel is added in this modes to each edge
        lrx += 1 << 2;
        lry += 1 << 2;
    }
    
    // uls and ult are S10.5
    // dsdx and dtdy are S5.10
    // lrx, lry, ulx, uly are U10.2
    // lrs, lrt are S10.5
    if (flip) {
        dsdx = -dsdx;
        dtdy = -dtdy;
    }
    int16_t width = !flip ? lrx - ulx : lry - uly;
    int16_t height = !flip ? lry - uly : lrx - ulx;
    float lrs = ((uls << 7) + dsdx * width) >> 7;
    float lrt = ((ult << 7) + dtdy * height) >> 7;
    
    struct VertexColor* ul = &rsp.loaded_vertices_2D[0];
    struct VertexColor* lr = &rsp.loaded_vertices_2D[1];
    /*@Note: fix this */
    #if 0
    if (!flip) {
        ll->u = uls;
        ll->v = lrt;
        ur->u = lrs;
        ur->v = ult;
    } else {
        ll->u = lrs;
        ll->v = ult;
        ur->u = uls;
        ur->v = lrt;
    }
    #endif
    
#if GFX_PSP_GE
    if (!flip) {
        const TextureTileState* tileState = gfx_get_texture_tile(0);
        GfxRectAxisSegment xSegments[3];
        GfxRectAxisSegment ySegments[3];
        const int xCount = gfx_split_clamped_mirror_axis(ulx, lrx, uls, lrs, tileState->uls,
                                                         tileState->masks, tileState->shifts,
                                                         tileState->cms, xSegments);
        const int yCount = gfx_split_clamped_mirror_axis(uly, lry, ult, lrt, tileState->ult,
                                                         tileState->maskt, tileState->shiftt,
                                                         tileState->cmt, ySegments);
        const bool coversScreenWidth = (ulx <= 0) && (lrx >= (SCREEN_WIDTH << 2));
        const float screenScale = RATIO_Y != 0.0f ? RATIO_Y : 1.0f;
        const int32_t leftExtension =
            lroundf(4.0f * (gfx_widescreen_margin_pixels() + gfx_hud_anchor_offset_pixels()) / screenScale);
        const int32_t rightExtension =
            lroundf(4.0f * (gfx_widescreen_margin_pixels() - gfx_hud_anchor_offset_pixels()) / screenScale);

        for (int y = 0; y < yCount; y++) {
            for (int x = 0; x < xCount; x++) {
                int32_t segmentStart = xSegments[x].screenStart;
                int32_t segmentEnd = xSegments[x].screenEnd;

                /* The Lens mask clamps to its opaque outer texel. Extend only
                 * those constant edge segments into the widescreen margins;
                 * the mirrored circular window remains at its original size. */
                if (coversScreenWidth && x == 0) {
                    segmentStart -= leftExtension;
                }
                if (coversScreenWidth && x == xCount - 1) {
                    segmentEnd += rightExtension;
                }
                ul->u = xSegments[x].texStart;
                lr->u = xSegments[x].texEnd;
                ul->v = ySegments[y].texStart;
                lr->v = ySegments[y].texEnd;
                gfx_draw_rectangle(segmentStart, ySegments[y].screenStart,
                                   segmentEnd, ySegments[y].screenEnd, false, false);
            }
        }
    } else
#endif
    {
        ul->u = uls;
        ul->v = ult;
        lr->u = lrs;
        lr->v = lrt;
        gfx_draw_rectangle(ulx, uly, lrx, lry, false, false);
    }
    rdp.combine_mode = saved_combine_mode;
    rdp.combine_color_mul_env = saved_combine_color_mul_env;
    rdp.combine_color_mul_prim = saved_combine_color_mul_prim;
    rdp.combine_two_texture_blend = saved_combine_two_texture_blend;
    rdp.combine_two_texture_blend_uses_prim_lod = saved_combine_two_texture_blend_uses_prim_lod;
    rdp.combine_two_texture_alpha_blend = saved_combine_two_texture_alpha_blend;
    rdp.combine_arrow_glow = saved_combine_arrow_glow;
    rdp.combine_alpha_mul_env = saved_combine_alpha_mul_env;
    rdp.combine_flame_texture_atlas = saved_combine_flame_texture_atlas;
    rdp.combine_texture_tint_uses_prim_lod = saved_combine_texture_tint_uses_prim_lod;
    rdp.combine_texture_tint_uses_env_alpha = saved_combine_texture_tint_uses_env_alpha;
    gfx_mark_tri_pipeline_dirty();
}

static void gfx_dp_fill_rectangle(int32_t ulx, int32_t uly, int32_t lrx, int32_t lry) {
    if (rdp.color_image_address == rdp.z_buf_address) {
        // Don't clear Z buffer here since we already did it with glClear
        return;
    }
    uint32_t mode = (rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE));
    bool use_fill_color = (mode == G_CYC_COPY || mode == G_CYC_FILL);
    
    if (use_fill_color) {
        // Per documentation one extra pixel is added in this modes to each edge
        lrx += 1 << 2;
        lry += 1 << 2;
    }
    
    for (int i = 0; i < 2; i++) {
        struct VertexColor* v = &rsp.loaded_vertices_2D[i];
        v->color = use_fill_color ? rdp.fill_color : rdp.prim_color;
    }
    
    uint32_t saved_combine_mode = rdp.combine_mode;
    bool saved_combine_color_mul_env = rdp.combine_color_mul_env;
    bool saved_combine_color_mul_prim = rdp.combine_color_mul_prim;
    bool saved_combine_two_texture_blend = rdp.combine_two_texture_blend;
    bool saved_combine_two_texture_blend_uses_prim_lod = rdp.combine_two_texture_blend_uses_prim_lod;
    bool saved_combine_two_texture_alpha_blend = rdp.combine_two_texture_alpha_blend;
    bool saved_combine_arrow_glow = rdp.combine_arrow_glow;
    bool saved_combine_alpha_mul_env = rdp.combine_alpha_mul_env;
    bool saved_combine_flame_texture_atlas = rdp.combine_flame_texture_atlas;
    bool saved_combine_texture_tint_uses_prim_lod = rdp.combine_texture_tint_uses_prim_lod;
    bool saved_combine_texture_tint_uses_env_alpha = rdp.combine_texture_tint_uses_env_alpha;
    if (use_fill_color) {
        gfx_dp_set_combine_mode(color_comb(0, 0, 0, G_CCMUX_SHADE), color_comb(0, 0, 0, G_ACMUX_SHADE),
                                false, false, false, false, false, false, false, false, false, false, false, false, false);
    }
    gfx_draw_rectangle(ulx, uly, lrx, lry, gfx_rectangle_covers_screen(ulx, uly, lrx, lry),
                       gfx_rectangle_covers_width(ulx, lrx));
    if (use_fill_color) {
        rdp.combine_mode = saved_combine_mode;
        rdp.combine_color_mul_env = saved_combine_color_mul_env;
        rdp.combine_color_mul_prim = saved_combine_color_mul_prim;
        rdp.combine_two_texture_blend = saved_combine_two_texture_blend;
        rdp.combine_two_texture_blend_uses_prim_lod = saved_combine_two_texture_blend_uses_prim_lod;
        rdp.combine_two_texture_alpha_blend = saved_combine_two_texture_alpha_blend;
        rdp.combine_arrow_glow = saved_combine_arrow_glow;
        rdp.combine_alpha_mul_env = saved_combine_alpha_mul_env;
        rdp.combine_flame_texture_atlas = saved_combine_flame_texture_atlas;
        rdp.combine_texture_tint_uses_prim_lod = saved_combine_texture_tint_uses_prim_lod;
        rdp.combine_texture_tint_uses_env_alpha = saved_combine_texture_tint_uses_env_alpha;
        gfx_mark_tri_pipeline_dirty();
    }
}

static void gfx_dp_set_z_image(void *z_buf_address) {
    rdp.z_buf_address = z_buf_address;
}

static void gfx_dp_set_color_image(uint32_t format, uint32_t size, uint32_t width, void* address) {
    _UNUSED(format);
    _UNUSED(size);
    _UNUSED(width);

    rdp.color_image_address = address;
}

static void gfx_sp_set_other_mode(uint32_t shift, uint32_t num_bits, uint64_t mode) {
    uint64_t mask = (((uint64_t)1 << num_bits) - 1) << shift;
    uint64_t om = rdp.other_mode_l | ((uint64_t)rdp.other_mode_h << 32);
    om = (om & ~mask) | mode;
    if ((rdp.other_mode_l == (uint32_t)om) && (rdp.other_mode_h == (uint32_t)(om >> 32))) {
        return;
    }
    rdp.other_mode_l = (uint32_t)om;
    rdp.other_mode_h = (uint32_t)(om >> 32);
    gfx_mark_tri_pipeline_dirty();
}

static void gfx_dp_set_other_mode(uint32_t mode_h, uint32_t mode_l) {
    if ((rdp.other_mode_h == mode_h) && (rdp.other_mode_l == mode_l)) {
        return;
    }
    rdp.other_mode_h = mode_h;
    rdp.other_mode_l = mode_l;
    gfx_mark_tri_pipeline_dirty();
}

static void gfx_set_fog_projection(const OotPspFogProjection* projection) {
    /* Fog is captured at vertex load, like G_MW_FOG. Keep raw N64 factors in
     * rsp so actor/room overrides receive the same projection correction. */
    sFogProjection = projection != NULL ? *projection : (OotPspFogProjection){ 1.0f, 0.0f };
}

static void gfx_dp_noop(uint32_t tag) {
    if (tag == OOT_PSP_VISMONO_TAG) {
        gfx_flush();
        gfx_scegu_apply_vismono(rdp.prim_color.r, rdp.prim_color.g, rdp.prim_color.b,
                                rdp.prim_color.a, rdp.env_color.r, rdp.env_color.g,
                                rdp.env_color.b);
        return;
    }

    if ((tag & 0xFFFFFF00U) == OOT_PSP_HUD_ANCHOR_TAG) {
        OotPspHudAnchor anchor = tag & 0xFF;

        if ((anchor <= OOT_PSP_HUD_ANCHOR_RIGHT) && (anchor != sHudAnchor)) {
            gfx_flush();
            sHudAnchor = anchor;
            gfx_update_screen_metrics();
            gfx_apply_projection_matrix();
        }
    }
}

static inline bool gfx_addr_looks_segmented(uintptr_t addr) {
    uint8_t segment = addr >> 24;
    uintptr_t offset = addr & 0x00FFFFFFU;
    bool segmentMapped;

    if ((segment == 0) || (segment >= NUM_SEGMENTS)) {
        return false;
    }

    if (!gfx_addr_is_native(addr)) {
        return true;
    }

    segmentMapped = rsp.segments[segment] != NULL;
#if GFX_PSP_GE
    segmentMapped = segmentMapped || (gSegments[segment] != 0);
#endif

    /*
     * A zero-offset reference is the canonical dynamic-segment form used by
     * Link's eye and mouth textures (0x08000000 and 0x09000000).  Those exact
     * values can fall inside PSP RAM, but an active matching segment makes the
     * command's intent unambiguous.
     */
    if ((offset == 0) && segmentMapped) {
        return true;
    }

    /*
     * Provenance has to win over the low-offset collision heuristic.  Native
     * pointers allocated near the start of PSP RAM can have values such as
     * 0x0900AAC0; interpreting those as segment 9 first adds the active segment
     * base and sends display-list execution into unrelated graph-pool data.
     */
    if (gfx_is_valid_native_read_range_cached(addr, 1)) {
        return false;
    }

    /*
     * Other small segment offsets also overlap PSP RAM.  Once known native
     * allocations have been excluded, an active matching segment makes the
     * low-offset form explicit.
     */
    if (offset < PSP_SEGMENTED_COLLISION_OFFSET_MAX) {
        if (segmentMapped) {
            return true;
        }
    }

    /*
     * PSP RAM and N64 segments 8-B share the same numeric address window.  A
     * fixed offset cutoff cannot separate them: large room/object offsets are
     * valid segmented addresses.  Treat only ranges with known PSP provenance
     * as native and let every other mapped value use segment translation.
     */
    return true;
}

static void gfx_log_unmapped_segment(uintptr_t addr) {
    static s32 sUnmappedSegmentLogCount = 0;

    if (sUnmappedSegmentLogCount < 16) {
        printf("oot-psp gfx unmapped segment addr=%08lx segment=%lu offset=%06lx\n", (unsigned long)addr,
               (unsigned long)(addr >> 24), (unsigned long)(addr & 0x00FFFFFFU));
    } else if (sUnmappedSegmentLogCount == 16) {
        printf("oot-psp gfx unmapped segment logs suppressed\n");
    }

    sUnmappedSegmentLogCount++;
}

static void gfx_log_segment_translation(uintptr_t addr, void* base, void* translated) {
#if OOT_PSP_GFX_DIAGNOSTICS
    static s32 sSegmentTranslateLogCount = 0;
    uint8_t segment = addr >> 24;

    if ((segment != 0x0C) && (segment != 0x0D)) {
        return;
    }

    if (sSegmentTranslateLogCount < 32) {
        printf("oot-psp gfx segment translate addr=%08lx segment=%u offset=%06lx base=%08lx out=%08lx\n",
               (unsigned long)addr, segment, (unsigned long)(addr & 0x00FFFFFFU), (unsigned long)(uintptr_t)base,
               (unsigned long)(uintptr_t)translated);
    } else if (sSegmentTranslateLogCount == 32) {
        printf("oot-psp gfx segment translate logs suppressed\n");
    }

    sSegmentTranslateLogCount++;
#else
    _UNUSED(addr);
    _UNUSED(base);
    _UNUSED(translated);
#endif
}

static void gfx_log_bad_dl_cursor(const char* reason, uintptr_t raw, uintptr_t translated) {
    static s32 sBadDlCursorLogCount = 0;

    if (sBadDlCursorLogCount < 32) {
        printf("oot-psp gfx bad dl cursor reason=%s raw=%08lx translated=%08lx cur=%08lx/%08lx/%08lx "
               "seg1=%08lx seg2=%08lx seg3=%08lx seg4=%08lx seg6=%08lx seg8=%08lx seg9=%08lx sega=%08lx "
               "segc=%08lx segd=%08lx segacmd=%08lx/%08lx/%08lx\n",
               reason, (unsigned long)raw, (unsigned long)translated, (unsigned long)sCurrentCmd.addr,
               (unsigned long)sCurrentCmd.w0, (unsigned long)sCurrentCmd.w1,
               (unsigned long)(uintptr_t)rsp.segments[1], (unsigned long)(uintptr_t)rsp.segments[2],
               (unsigned long)(uintptr_t)rsp.segments[3], (unsigned long)(uintptr_t)rsp.segments[4],
               (unsigned long)(uintptr_t)rsp.segments[6], (unsigned long)(uintptr_t)rsp.segments[8],
               (unsigned long)(uintptr_t)rsp.segments[9], (unsigned long)(uintptr_t)rsp.segments[10],
               (unsigned long)(uintptr_t)rsp.segments[12], (unsigned long)(uintptr_t)rsp.segments[13],
               (unsigned long)rsp.segment_cmd[10].addr, (unsigned long)rsp.segment_cmd[10].w0,
               (unsigned long)rsp.segment_cmd[10].w1);
    } else if (sBadDlCursorLogCount == 32) {
        printf("oot-psp gfx bad dl cursor logs suppressed\n");
    }

    sBadDlCursorLogCount++;
}

static bool gfx_validate_dl_cursor(uintptr_t raw, Gfx** cmdP) {
    uintptr_t translated = (uintptr_t)*cmdP;
    uintptr_t normalized;
    size_t cacheIndex;

    if (!gfx_normalize_native_range(translated, sizeof(Gfx), &normalized)) {
        gfx_log_bad_dl_cursor("unmapped", raw, translated);
        return false;
    }

    if ((normalized & (_Alignof(Gfx) - 1)) != 0) {
        gfx_log_bad_dl_cursor("unaligned", raw, normalized);
        return false;
    }

    cacheIndex = (normalized >> 3) & (GFX_VALIDATED_DL_CURSOR_CACHE_SIZE - 1);
    if (sValidatedDlCursorCache[cacheIndex] == normalized) {
        *cmdP = (Gfx*)normalized;
        return true;
    }

    if (!gfx_is_valid_native_dl_range(normalized, sizeof(Gfx))) {
        gfx_log_bad_dl_cursor("non-dl-native-range", raw, normalized);
        return false;
    }

    sValidatedDlCursorCache[cacheIndex] = normalized;
    *cmdP = (Gfx*)normalized;
    return true;
}

static inline void* gfx_runtime_symbol_addr(uintptr_t addr) {
    if (addr == (uintptr_t)&D_01000000 && rsp.segments[1] != NULL) {
        return rsp.segments[1];
    }

    switch (addr) {
        case PSP_ASSET_SYMBOL_GIDENTITYMTX:
            return &gIdentityMtx;
        default:
            return NULL;
    }
}

static __attribute__((noinline)) void *gfx_resolve_segmented_address_slow(uintptr_t w1) {
    OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_SEG_ADDR);
    void* runtimeSymbol = gfx_runtime_symbol_addr(w1);

    if (runtimeSymbol != NULL) {
        return runtimeSymbol;
    }

    if (gfx_addr_looks_segmented(w1)) {
        uint8_t segment = w1 >> 24;
        uintptr_t offset = w1 & 0x00FFFFFFU;

        if (rsp.segments[segment] != NULL) {
            uintptr_t baseValue = (uintptr_t)rsp.segments[segment];
            uintptr_t translatedValue = baseValue + offset;
            uintptr_t normalized;
            void* translated;

#if GFX_PSP_GE
            if (!gfx_addr_is_native(baseValue) && gfx_addr_looks_segmented(baseValue) &&
                gfx_addr_looks_segmented(translatedValue) &&
                (translatedValue != w1)) {
                translated = gfx_resolve_segmented_address_slow(translatedValue);
                if (translated != (void*)translatedValue) {
                    gfx_log_segment_translation(w1, rsp.segments[segment], translated);
                    return translated;
                }
            }
#endif

            if (gfx_normalize_native_addr(translatedValue, &normalized)) {
                translatedValue = normalized;
            }

            translated = (void*)translatedValue;

            gfx_log_segment_translation(w1, rsp.segments[segment], translated);
            return translated;
        }

#if GFX_PSP_GE
        if (gSegments[segment] != 0) {
            uintptr_t translatedValue = gSegments[segment] + offset + GFX_GSEGMENT_K0BASE;
            uintptr_t normalized;
            void* translated;

            if (gfx_normalize_native_addr(translatedValue, &normalized)) {
                translatedValue = normalized;
            }

            translated = (void*)translatedValue;
            gfx_log_segment_translation(w1, (void*)(gSegments[segment] + GFX_GSEGMENT_K0BASE), translated);
            return translated;
        }
#endif

        gfx_log_unmapped_segment(w1);
        return NULL;
    }

    {
        uintptr_t normalized;

        if (gfx_normalize_native_addr(w1, &normalized)) {
            return (void*)normalized;
        }
    }

    return NULL;
}

static __attribute__((noinline, no_instrument_function)) void *seg_addr(uintptr_t w1) {
#if GFX_PSP_GE
    uint8_t segment = w1 >> 24;
    uintptr_t rspBase = 0;
    uintptr_t globalBase = 0;
    uintptr_t mappingBase;
    size_t cacheIndex;
    GfxSegmentAddressCacheEntry* entry;
    void* resolved;

#if OOT_PSP_ME_RENDER && !OOT_PSP_GFX_DIAGNOSTICS
    /* Dynamic matrices and display-list calls frequently point straight into
     * a graph pool. Nonzero offsets with known native provenance take priority
     * over segments 8-B even when an eye texture has rebound the segment. */
    if ((w1 & 0x00ffffffU) && gfx_addr_is_native(w1) &&
        w1 != (uintptr_t)&D_01000000 && w1 != PSP_ASSET_SYMBOL_GIDENTITYMTX &&
        (gfx_is_graph_pool_range(w1, 1) || gfx_is_static_prx_range(w1, 1))) {
        return (void*)w1;
    }
#endif

    /* D_01000000 is a native linker symbol used as a stand-in for segment 1,
     * so its result follows segment 1 rather than the pointer's numeric high
     * byte. All other operands depend only on their own possible segment. */
    if (w1 == (uintptr_t)&D_01000000) {
        rspBase = (uintptr_t)rsp.segments[1];
        globalBase = gSegments[1];
    } else if ((segment != 0) && (segment < NUM_SEGMENTS)) {
        rspBase = (uintptr_t)rsp.segments[segment];
        if (rspBase == 0) {
            globalBase = gSegments[segment];
        }
    }

#if OOT_PSP_ME_RENDER && !OOT_PSP_GFX_DIAGNOSTICS
    /* Room and object offsets outside the native window are unambiguous.
     * Adding a direct base is cheaper than probing the address cache. Keep
     * aliases, chained segments and runtime symbols on the normal path. */
    if (rspBase && !gfx_addr_is_native(w1) && gfx_addr_is_native(rspBase) &&
        w1 != PSP_ASSET_SYMBOL_GIDENTITYMTX && w1 != (uintptr_t)&D_01000000) {
        uintptr_t address = rspBase + (w1 & 0x00FFFFFFU);
        if (gfx_addr_is_native(address)) return (void*)address;
    }
#endif

    /* Object display lists reuse small operands such as 0x06000000 with many
     * different segment bases. Hashing only the operand made every object
     * evict the previous object's resolution from the same direct-mapped
     * slot. Include the selected base so those mappings occupy independent
     * cache lines. */
    mappingBase = rspBase != 0 ? rspBase : globalBase;
    cacheIndex = ((w1 >> 3) ^ (w1 >> 13) ^ (mappingBase >> 4) ^ (mappingBase >> 15)) &
                 (GFX_SEGMENT_ADDRESS_CACHE_SIZE - 1);
    entry = &sSegmentAddressCache[cacheIndex];
    if (__builtin_expect((entry->raw == w1) && (entry->rspBase == rspBase) &&
                         (entry->globalBase == globalBase), 1)) {
        return entry->resolved;
    }

    resolved = gfx_resolve_segmented_address_slow(w1);

    /* A segment base may itself be segmented. Those uncommon chained maps
     * depend on another segment too, so leave them to the compatibility path
     * instead of caching an incomplete dependency. Native and direct global
     * mappings are stable until the bases recorded above change. */
    uint8_t rspBaseSegment = rspBase >> 24;
    bool chainedRspBase = (rspBase != 0) && !gfx_addr_is_native(rspBase) &&
                          (rspBaseSegment != 0) && (rspBaseSegment < NUM_SEGMENTS);

    if (!chainedRspBase) {
        entry->raw = w1;
        entry->rspBase = rspBase;
        entry->globalBase = globalBase;
        entry->resolved = resolved;
    }

    return resolved;
#else
    return gfx_resolve_segmented_address_slow(w1);
#endif
}

#if GFX_PSP_GE && defined(F3DEX_GBI_2)
#if defined(TARGET_PC)
/* A 320x240 room fits at native resolution in the 512x256 RGBA16 staging area. */
#define GFX_S2DEX_BG_MAX_UPLOAD_WIDTH 512U
#else
#define GFX_S2DEX_BG_MAX_UPLOAD_WIDTH 256U
#endif
#define GFX_S2DEX_BG_MAX_UPLOAD_HEIGHT 256U

static void gfx_s2dex_bg_compute_upload_size(uint32_t sourceWidth, uint32_t sourceHeight, uint32_t* contentWidth,
                                             uint32_t* contentHeight, uint32_t* uploadWidth,
                                             uint32_t* uploadHeight) {
    *contentWidth = sourceWidth;
    *contentHeight = sourceHeight;

    if ((*contentWidth > GFX_S2DEX_BG_MAX_UPLOAD_WIDTH) || (*contentHeight > GFX_S2DEX_BG_MAX_UPLOAD_HEIGHT)) {
        if ((uint64_t)sourceWidth * GFX_S2DEX_BG_MAX_UPLOAD_HEIGHT >
            (uint64_t)sourceHeight * GFX_S2DEX_BG_MAX_UPLOAD_WIDTH) {
            *contentWidth = GFX_S2DEX_BG_MAX_UPLOAD_WIDTH;
            *contentHeight = ((uint64_t)sourceHeight * GFX_S2DEX_BG_MAX_UPLOAD_WIDTH + (sourceWidth / 2)) /
                             sourceWidth;
        } else {
            *contentHeight = GFX_S2DEX_BG_MAX_UPLOAD_HEIGHT;
            *contentWidth = ((uint64_t)sourceWidth * GFX_S2DEX_BG_MAX_UPLOAD_HEIGHT + (sourceHeight / 2)) /
                            sourceHeight;
        }

        if (*contentWidth == 0) {
            *contentWidth = 1;
        }
        if (*contentHeight == 0) {
            *contentHeight = 1;
        }
    }

    *uploadWidth = gfx_next_power_of_two(*contentWidth);
    *uploadHeight = gfx_next_power_of_two(*contentHeight);
}

static bool gfx_s2dex_bg_upload_rgba16_texture(const uint8_t* source, uint32_t width, uint32_t height,
                                               uint32_t rowBytes, uint32_t sourceSpan, uint32_t contentWidth,
                                               uint32_t contentHeight, uint32_t uploadWidth, uint32_t uploadHeight,
                                               struct TextureHashmapNode* node) {
    const size_t uploadSize = (size_t)uploadWidth * uploadHeight * sizeof(uint16_t);
    uint16_t* dst;

    if (uploadSize > sizeof(psp_texture_stage_buf)) {
        gfx_log_bad_texture_source(0, "s2dex-bg-upload-size", source, sourceSpan);
        return false;
    }

    memset(psp_texture_stage_buf, 0, uploadSize);
    dst = (uint16_t*)psp_texture_stage_buf;

    for (uint32_t y = 0; y < contentHeight; y++) {
        uint32_t sourceY = (uint64_t)y * height / contentHeight;
        const uint8_t* row = source + (size_t)sourceY * rowBytes;
        uint16_t* dstRow = dst + (size_t)y * uploadWidth;

        for (uint32_t x = 0; x < contentWidth; x++) {
            uint32_t sourceX = (uint64_t)x * width / contentWidth;
            uint16_t col16 = gfx_read_texture_source_be16(row, sourceX * sizeof(uint16_t));
            const uint8_t a = col16 & 1;
            const uint8_t r = (col16 >> 11) & 0x1f;
            const uint8_t g = (col16 >> 6) & 0x1f;
            const uint8_t b = (col16 >> 1) & 0x1f;

            dstRow[x] = (a << 15) | (b << 10) | (g << 5) | r;
        }
    }

    texman_upload(uploadWidth, uploadHeight, GU_PSM_5551, psp_texture_stage_buf);
    node->upload_width = uploadWidth;
    node->upload_height = uploadHeight;
    node->mirror_s = false;
    node->mirror_t = false;
    return true;
}

static bool gfx_s2dex_bg_prepare_texture(const uint8_t* source, uint32_t width, uint32_t height, uint8_t fmt,
                                         uint8_t siz, uint32_t* contentWidth, uint32_t* contentHeight) {
    const int tile = 0;
    bool dynamicHit;
    uint32_t rowBytes;
    uint32_t sourceSpan;
    uint32_t uploadWidth;
    uint32_t uploadHeight;
    unsigned int uploadSize;

    if ((source == NULL) || (width == 0) || (height == 0) || (height > (UINT32_MAX / width))) {
        gfx_log_bad_texture_source(tile, "s2dex-bg-dimensions", source, 1);
        return false;
    }

    rowBytes = gfx_texture_row_bytes(width, siz);
    if ((rowBytes == 0) || (height > (UINT32_MAX / rowBytes))) {
        gfx_log_bad_texture_source(tile, "s2dex-bg-rowbytes", source, rowBytes);
        return false;
    }

    sourceSpan = rowBytes * height;
    if ((fmt != G_IM_FMT_RGBA) || (siz != G_IM_SIZ_16b)) {
        gfx_log_bad_texture_source(tile, "s2dex-bg-format", source, sourceSpan);
        return false;
    }

    if (!gfx_normalize_texture_source(&source, sourceSpan)) {
        gfx_log_bad_texture_source(tile, "s2dex-bg-source", source, sourceSpan);
        return false;
    }

    gfx_s2dex_bg_compute_upload_size(width, height, contentWidth, contentHeight, &uploadWidth, &uploadHeight);

    if ((size_t)uploadWidth * uploadHeight * sizeof(uint16_t) > sizeof(psp_texture_stage_buf)) {
        gfx_log_bad_texture_source(tile, "s2dex-bg-too-large", source, sourceSpan);
        return false;
    }

#ifdef TARGET_VITA
    uploadSize = ((uploadWidth + 7U) & ~7U) * uploadHeight * sizeof(uint32_t);
#else
    uploadSize = uploadWidth * uploadHeight * sizeof(uint16_t);
#endif
    if (!texman_vram_space_available(uploadSize) || !texman_texture_slot_available()) {
        gfx_texture_cache_clear();
    }

    gfx_flush();

    rdp.texture_to_load.addr = source;
    rdp.texture_to_load.fmt = fmt;
    rdp.texture_to_load.siz = siz;
    rdp.texture_to_load.width = width;
    rdp.texture_to_load.tile_number = tile;
    GFX_CAPTURE_CMD(rdp.texture_to_load.image_cmd, sCurrentCmd);

    rdp.loaded_texture[tile].addr = source;
    rdp.loaded_texture[tile].size_bytes = sourceSpan;
    rdp.loaded_texture[tile].source_size_bytes = sourceSpan;
    rdp.loaded_texture[tile].row_stride_bytes = rowBytes;
    rdp.loaded_texture[tile].source_nibble_offset = 0;
    GFX_CAPTURE_CMD(rdp.loaded_texture[tile].image_cmd, sCurrentCmd);
    GFX_CAPTURE_CMD(rdp.loaded_texture[tile].load_cmd, sCurrentCmd);

    TextureTileState* tileState = gfx_get_texture_tile(tile);

    tileState->fmt = fmt;
    tileState->siz = siz;
    tileState->cms = G_TX_CLAMP;
    tileState->cmt = G_TX_CLAMP;
    tileState->masks = G_TX_NOMASK;
    tileState->maskt = G_TX_NOMASK;
    tileState->shifts = G_TX_NOLOD;
    tileState->shiftt = G_TX_NOLOD;
    tileState->line_size_bytes = rowBytes;
    tileState->uls = 0;
    tileState->ult = 0;
    tileState->lrs = (width - 1) << G_TEXTURE_IMAGE_FRAC;
    tileState->lrt = (height - 1) << G_TEXTURE_IMAGE_FRAC;

    if (!gfx_texture_cache_lookup(tile, &rendering_state.textures[tile], source, fmt, siz, true, &dynamicHit)) {
        if (!gfx_s2dex_bg_upload_rgba16_texture(source, width, height, rowBytes, sourceSpan, *contentWidth,
                                                *contentHeight, uploadWidth, uploadHeight,
                                                rendering_state.textures[tile])) {
            rendering_state.textures[tile] = NULL;
            rdp.textures_changed[tile] = true;
            return false;
        }

        gfx_rapi->select_texture(tile, rendering_state.textures[tile]->texture_id);
        gfx_rapi->set_sampler_parameters(tile, false, tileState->cms, tileState->cmt,
                                         tileState->masks, tileState->maskt);
        rendering_state.bound_texture_id = rendering_state.textures[tile]->texture_id;
        rendering_state.bound_texture_tile = tile;
    }

    rdp.textures_changed[tile] = false;
    gfx_mark_tri_pipeline_dirty();
    return true;
}

static uint32_t gfx_s2dex_bg_texcoord_span(uint32_t frameSpan, uint16_t scale, bool scaled) {
    if (scaled && (scale != 0)) {
        return (uint32_t)(((uint64_t)frameSpan * scale) >> 7);
    }

    return frameSpan * 8;
}

static GFX_DL_HANDLER void gfx_sp_s2dex_bg_rect(uint32_t opcode, const void* bgAddr) {
    const uObjBg* bg;
    const uint8_t* source;
    uint32_t imageWidth;
    uint32_t imageHeight;
    int32_t frameX;
    int32_t frameY;
    uint32_t frameW;
    uint32_t frameH;
    uint32_t texSpanS;
    uint32_t texSpanT;
    uint32_t texStartS;
    uint32_t texStartT;
    uint32_t contentWidth;
    uint32_t contentHeight;
    struct VertexColor* ul = &rsp.loaded_vertices_2D[0];
    struct VertexColor* lr = &rsp.loaded_vertices_2D[1];
    uint32_t savedCombineMode;
    bool savedColorMulEnv;
    bool savedColorMulPrim;
    bool savedTwoTextureBlend;
    bool savedTwoTextureBlendUsesPrimLod;
    bool savedTwoTextureAlphaBlend;
    bool savedArrowGlow;
    bool savedAlphaMulEnv;
    bool savedFlameTextureAtlas;
    bool savedTextureTintUsesPrimLod;
    bool savedTextureTintUsesEnvAlpha;
    const bool scaled = opcode == G_BG_1CYC;

    /* Command operands are resolved to native PSP addresses by seg_addr(). */
    if (bgAddr == NULL) {
        gfx_log_bad_data_source("s2dex-bg", bgAddr, sizeof(uObjBg));
        return;
    }

    if (((uintptr_t)bgAddr & (sizeof(uint32_t) - 1)) != 0) {
        gfx_log_bad_data_source("s2dex-bg-align", bgAddr, sizeof(uObjBg));
        return;
    }

    bg = (const uObjBg*)bgAddr;
    imageWidth = bg->b.imageW >> 2;
    imageHeight = bg->b.imageH >> 2;
    source = (const uint8_t*)seg_addr((uintptr_t)bg->b.imagePtr);

    if (!gfx_s2dex_bg_prepare_texture(source, imageWidth, imageHeight, bg->b.imageFmt, bg->b.imageSiz, &contentWidth,
                                      &contentHeight)) {
        return;
    }

    frameX = bg->b.frameX;
    frameY = bg->b.frameY;
    frameW = scaled ? bg->s.frameW : bg->b.frameW;
    frameH = scaled ? bg->s.frameH : bg->b.frameH;
    texSpanS = gfx_s2dex_bg_texcoord_span(frameW, bg->s.scaleW, scaled);
    texSpanT = gfx_s2dex_bg_texcoord_span(frameH, bg->s.scaleH, scaled);
    texStartS = (uint64_t)bg->b.imageX * contentWidth / imageWidth;
    texStartT = (uint64_t)bg->b.imageY * contentHeight / imageHeight;
    texSpanS = (uint64_t)texSpanS * contentWidth / imageWidth;
    texSpanT = (uint64_t)texSpanT * contentHeight / imageHeight;

    ul->u = texStartS;
    ul->v = texStartT;
    ul->color = white_color;
    lr->u = texStartS + texSpanS;
    lr->v = texStartT + texSpanT;
    lr->color = white_color;

    savedCombineMode = rdp.combine_mode;
    savedColorMulEnv = rdp.combine_color_mul_env;
    savedColorMulPrim = rdp.combine_color_mul_prim;
    savedTwoTextureBlend = rdp.combine_two_texture_blend;
    savedTwoTextureBlendUsesPrimLod = rdp.combine_two_texture_blend_uses_prim_lod;
    savedTwoTextureAlphaBlend = rdp.combine_two_texture_alpha_blend;
    savedArrowGlow = rdp.combine_arrow_glow;
    savedAlphaMulEnv = rdp.combine_alpha_mul_env;
    savedFlameTextureAtlas = rdp.combine_flame_texture_atlas;
    savedTextureTintUsesPrimLod = rdp.combine_texture_tint_uses_prim_lod;
    savedTextureTintUsesEnvAlpha = rdp.combine_texture_tint_uses_env_alpha;
    if ((rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_COPY) {
        gfx_dp_set_combine_mode(color_comb(0, 0, 0, G_CCMUX_TEXEL0), color_comb(0, 0, 0, G_ACMUX_TEXEL0),
                                false, false, false, false, false, false, false, false, false, false, false, false, false);
    }

    gfx_draw_rectangle(frameX, frameY, frameX + frameW, frameY + frameH, false, false);

    rdp.combine_mode = savedCombineMode;
    rdp.combine_color_mul_env = savedColorMulEnv;
    rdp.combine_color_mul_prim = savedColorMulPrim;
    rdp.combine_two_texture_blend = savedTwoTextureBlend;
    rdp.combine_two_texture_blend_uses_prim_lod = savedTwoTextureBlendUsesPrimLod;
    rdp.combine_two_texture_alpha_blend = savedTwoTextureAlphaBlend;
    rdp.combine_arrow_glow = savedArrowGlow;
    rdp.combine_alpha_mul_env = savedAlphaMulEnv;
    rdp.combine_flame_texture_atlas = savedFlameTextureAtlas;
    rdp.combine_texture_tint_uses_prim_lod = savedTextureTintUsesPrimLod;
    rdp.combine_texture_tint_uses_env_alpha = savedTextureTintUsesEnvAlpha;
    gfx_mark_tri_pipeline_dirty();
}
#endif

static bool gfx_translate_dl_cursor(Gfx** cmdP) {
    uintptr_t raw = (uintptr_t)*cmdP;
    uintptr_t normalized;

    if (gfx_normalize_native_range(raw, sizeof(Gfx), &normalized)) {
        *cmdP = (Gfx*)normalized;
        return gfx_validate_dl_cursor(raw, cmdP);
    }

    if (gfx_addr_looks_segmented(raw)) {
        void* translated = seg_addr(raw);

        if (translated == (void*)raw) {
            gfx_log_bad_dl_cursor("untranslated-segment", raw, (uintptr_t)translated);
            return false;
        }

        *cmdP = (Gfx*)translated;
    } else {
        if (gfx_normalize_native_range(raw, sizeof(Gfx), &normalized)) {
            *cmdP = (Gfx*)normalized;
        }
    }

    return gfx_validate_dl_cursor(raw, cmdP);
}

#define C0(pos, width) ((cmd->words.w0 >> (pos)) & ((1U << width) - 1))
#define C1(pos, width) ((cmd->words.w1 >> (pos)) & ((1U << width) - 1))

/* Native mesh cache deliberately accepts only a state-free F3DEX2 suffix:
 * VTX/TRI1/TRI2/ENDDL, unlit SHADE with at most one texture. Commands and vertex
 * loads are snapshotted and compared on reuse, so CPU-written and generated
 * meshes have the same lifetime rules as loaded objects. Materials continue
 * through the ordinary pipeline and texture cache on every draw. */
#ifndef OOT_PSP_NATIVE_MESH_ENTRIES
#define OOT_PSP_NATIVE_MESH_ENTRIES 8
#endif
#define NATIVE_MESH_VERTICES 128
#define NATIVE_MESH_INDICES 768
#define NATIVE_MESH_COMMANDS 512
#if GFX_PSP_GE && defined(F3DEX_GBI_2) && OOT_PSP_NATIVE_MESH_ENTRIES > 0
extern void gfx_scegu_draw_native_mesh(const void* vertices, const uint16_t* indices,
                                      unsigned int count, const float model[4][4], uint32_t cull);
struct NativeMaterial {
    uint32_t geometry_mode, white_alpha;
    float u_scale, v_scale, u_bias, v_bias;
    uint16_t s, t;
};
struct NativeMesh {
    const Gfx* commands;
    Gfx* end;
    struct NativeMaterial material;
    uintptr_t segments[NUM_SEGMENTS * 2];
    uint64_t written;
    uint16_t final[MAX_VERTICES];
    uint16_t vertex_count, index_count, command_count, load_count;
    bool pinned, valid;
    uint8_t pending_groups;
    float min[3], max[3];
    Vtx source[NATIVE_MESH_VERTICES];
    Gfx command_source[NATIVE_MESH_COMMANDS];
    struct {
        const Vtx* source;
        uint16_t first, count;
    } loads[NATIVE_MESH_VERTICES];
    psp_fast_t vertices[NATIVE_MESH_VERTICES] __attribute__((aligned(16)));
    uint16_t indices[NATIVE_MESH_INDICES] __attribute__((aligned(16)));
};
static struct NativeMesh sNativeMeshes[OOT_PSP_NATIVE_MESH_ENTRIES] __attribute__((aligned(64)));
static unsigned int sNativeMeshVictim;
/* RSP vertex loads have observable effects after ENDDL. Retain only the final
 * slot contents and load-time state, separately from immutable mesh storage.
 * A later VTX discards overwritten slots; only a fallback reader transforms
 * surviving slots. At most 64 disjoint nonempty groups can exist. */
static struct NativePending {
    uint64_t mask;
    struct NativeMesh* mesh;
    float model[4][4], projection[4][4];
    float aspect;
    uint16_t s, t;
} sNativePending[MAX_VERTICES] __attribute__((aligned(16)));
static uint64_t sNativePendingMask;

static void gfx_native_forget(uint64_t mask) {
    if (!(sNativePendingMask & mask)) return;
    sNativePendingMask &= ~mask;
    for (unsigned int i = 0; i < MAX_VERTICES; i++) {
        struct NativePending* p = &sNativePending[i];
        if (!p->mask) continue;
        p->mask &= ~mask;
        if (!p->mask) p->mesh->pending_groups--;
    }
}

static void gfx_native_materialize(uint64_t mask) {
    if (!(sNativePendingMask & mask)) return;
    sNativePendingMask &= ~mask;
    for (unsigned int i = 0; i < MAX_VERTICES; i++) {
        struct NativePending* p = &sNativePending[i];
        uint64_t needed = p->mask & mask;
        if (!needed) continue;
        const struct GfxVfpuTransformState state = { p->model, p->projection, 0, 0, 0, 0 };
        for (unsigned int j = 0; j < MAX_VERTICES; j++) {
            if (!(needed & (UINT64_C(1) << j))) continue;
            struct LoadedVertex* d = &rsp.loaded_vertices[j];
            const Vtx* source = &p->mesh->source[p->mesh->final[j]];
            const Vtx_t* v = &source->v;
            gfx_transform_vertices(d, source, 1, &state);
            d->_x *= p->aspect;
            d->w = d->_w;
            d->u = (int16_t)((v->tc[0] * p->s) >> 16);
            d->v = (int16_t)((v->tc[1] * p->t) >> 16);
            memcpy(&d->color, v->cn, sizeof(d->color));
            d->lighting = 0;
            d->decal_lifted = 0;
            d->clip_rej = 0;
            if (d->_x < -d->_w) d->clip_rej |= X_POS;
            if (d->_x > d->_w) d->clip_rej |= X_NEG;
            if (d->_y < -d->_w) d->clip_rej |= Y_POS;
            if (d->_y > d->_w) d->clip_rej |= Y_NEG;
            if (d->_z < -d->_w) d->clip_rej |= Z_POS;
            if (d->_z > d->_w) d->clip_rej |= Z_NEG;
        }
        p->mask &= ~needed;
        if (!p->mask) p->mesh->pending_groups--;
    }
}

static bool gfx_native_matches(const struct NativeMesh* mesh) {
    size_t size = mesh->command_count * sizeof(Gfx);

    if (!mesh->valid || !gfx_is_valid_native_dl_range((uintptr_t)mesh->commands, size) ||
        memcmp(mesh->commands, mesh->command_source, size) != 0) return false;
    for (unsigned int i = 0; i < mesh->load_count; i++) {
        const Vtx* source = mesh->loads[i].source;
        size = mesh->loads[i].count * sizeof(Vtx);
        if (!gfx_is_valid_native_read_range((uintptr_t)source, size) ||
            memcmp(source, &mesh->source[mesh->loads[i].first], size) != 0) return false;
    }
    return true;
}

/* A material change before ENDDL disqualifies the whole suffix. Check
 * opcodes before evicting a mesh or converting any of its vertices. */
static bool gfx_native_has_mesh_suffix(const Gfx* cmd) {
    for (unsigned int i = 0; i < NATIVE_MESH_COMMANDS; i++, cmd++) {
        if (!gfx_is_valid_native_dl_range((uintptr_t)cmd, sizeof(*cmd))) return false;
        const unsigned int op = cmd->words.w0 >> 24;
        if (op == (uint8_t)G_ENDDL) return true;
        if (op != G_VTX && op != G_TRI1 && op != G_TRI2) return false;
    }
    return false;
}

static bool gfx_native_build(struct NativeMesh* mesh, Gfx* cmd) {
    uint16_t slots[MAX_VERTICES];
    memset(slots, 0xff, sizeof(slots));
    mesh->vertex_count = mesh->index_count = mesh->command_count = mesh->load_count = 0;
    mesh->written = 0;
    for (unsigned int command = 0; command < NATIVE_MESH_COMMANDS; command++, cmd++) {
        if (!gfx_is_valid_native_dl_range((uintptr_t)cmd, sizeof(*cmd))) return false;
        mesh->command_source[mesh->command_count++] = *cmd;
        const uint32_t w0 = cmd->words.w0;
        const unsigned int op = w0 >> 24;
        if (op == G_VTX) {
            uint32_t count, dest;
            uintptr_t raw = cmd->words.w1;
            if (!gfx_decode_vertex_cmd_f3dex2(w0, &count, &dest) ||
                mesh->vertex_count + count > NATIVE_MESH_VERTICES) return false;
            const Vtx* source = seg_addr(raw);
            if (!gfx_is_valid_native_read_range((uintptr_t)source, count * sizeof(Vtx))) return false;
            mesh->loads[mesh->load_count].source = source;
            mesh->loads[mesh->load_count].first = mesh->vertex_count;
            mesh->loads[mesh->load_count++].count = count;
            for (unsigned int j = 0; j < count; j++) {
                unsigned int index = mesh->vertex_count++;
                psp_fast_t* v = &mesh->vertices[index];
                mesh->source[index] = source[j];
                const struct NativeMaterial* m = &mesh->material;
                v->u = (int16_t)((source[j].v.tc[0] * m->s) >> 16) * m->u_scale + m->u_bias;
                v->v = (int16_t)((source[j].v.tc[1] * m->t) >> 16) * m->v_scale + m->v_bias;
                memcpy(&v->color, source[j].v.cn, sizeof(v->color));
                memset(v->normal, 0, sizeof(v->normal));
                if (m->white_alpha) v->color.a = 255;
                v->x = source[j].v.ob[0];
                v->y = source[j].v.ob[1];
                v->z = source[j].v.ob[2];
                for (unsigned int axis = 0; axis < 3; axis++) {
                    float value = source[j].v.ob[axis];
                    if (index == 0 || value < mesh->min[axis]) mesh->min[axis] = value;
                    if (index == 0 || value > mesh->max[axis]) mesh->max[axis] = value;
                }
                slots[dest + j] = index;
                mesh->written |= UINT64_C(1) << (dest + j);
            }
        } else if (op == G_TRI1 || op == G_TRI2) {
            unsigned int count = op == G_TRI2 ? 6 : 3;
            if (mesh->index_count + count > NATIVE_MESH_INDICES) return false;
            for (unsigned int j = 0; j < count; j++) {
                uint32_t packed = j < 3 ? w0 : cmd->words.w1;
                unsigned int raw = (packed >> (16 - (j % 3) * 8)) & 255;
                unsigned int slot = raw / 2;
                if ((raw & 1) || slot >= MAX_VERTICES || slots[slot] == UINT16_MAX) return false;
                mesh->indices[mesh->index_count++] = slots[slot];
            }
        } else if (op == (uint8_t)G_ENDDL && mesh->index_count) {
            memcpy(mesh->final, slots, sizeof(slots));
            mesh->end = cmd;
            sceKernelDcacheWritebackRange(mesh->vertices, sizeof(mesh->vertices));
            sceKernelDcacheWritebackRange(mesh->indices, sizeof(mesh->indices));
            return true;
        } else {
            return false; /* Includes branches, matrices, MODIFYVTX and all state changes. */
        }
    }
    return false;
}

static bool gfx_native_visible(const struct NativeMesh* mesh) {
    /* PSP clipping differs at the near plane and large offscreen primitives.
     * Test eight bounds corners, not every vertex; crossing meshes fall back. */
    for (unsigned int i = 0; i < 8; i++) {
        float v[4], model[4], clip[4];
        for (unsigned int axis = 0; axis < 3; axis++) v[axis] = (i & (1 << axis)) ? mesh->max[axis] : mesh->min[axis];
        v[3] = 1;
        gfx_transform_vec4(model, rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1], v);
        gfx_transform_vec4(clip, sClipProjection, model);
        const float w = clip[3];
        if (!(w > 0.001f && fabsf(clip[0]) < w &&
              fabsf(clip[1]) < w && fabsf(clip[2]) < w)) return false;
    }
    return true;
}

static GFX_DL_HANDLER bool gfx_native_try(Gfx** cursor) {
    const uint32_t allowed = G_ZBUFFER | G_SHADE | G_SHADING_SMOOTH | G_CULL_FRONT | G_CULL_BACK;
    if ((rsp.geometry_mode & ~allowed) || !(rsp.geometry_mode & G_SHADE) || gfx_hud_anchor_enabled()) return false;
    /* Cheap rejection before touching the ordinary state preparer. */
    if (rdp.combine_color_mul_env || rdp.combine_color_mul_prim || rdp.combine_alpha_mul_env ||
        rdp.combine_two_texture_blend || rdp.combine_flame_texture_atlas ||
        (rdp.other_mode_l & ZMODE_DEC) == ZMODE_DEC ||
        (rdp.other_mode_l >> 30) == G_BL_CLR_FOG) return false;
    gfx_prepare_tri_pipeline_state();
    const struct TriPipelineState* state = &rendering_state.tri_pipeline;
    if (state->use_fog || state->texture_tint_colors_corrected ||
        state->comb->vertex_color_source[0] != CC_SHADE ||
        (state->use_alpha && state->comb->vertex_color_source[1] != CC_SHADE &&
         state->comb->vertex_color_source[1] != CC_0) ||
        (rsp.geometry_mode & G_CULL_BOTH) == G_CULL_BOTH) return false;
    if (state->use_texture && (state->comb->used_textures[1] || rdp.texture_tile[0].fmt == G_IM_FMT_CI ||
        !rdp.loaded_texture[0].source_size_bytes)) return false;
    struct NativeMaterial material = {0};
    material.geometry_mode = rsp.geometry_mode;
    material.white_alpha = state->use_alpha && state->comb->vertex_color_source[1] == CC_0;
    if (state->use_texture) {
        material.u_scale = state->tex_u_scale[0];
        material.v_scale = state->tex_v_scale[0];
        material.u_bias = state->tex_u_bias[0];
        material.v_bias = state->tex_v_bias[0];
        material.s = rsp.texture_scaling_factor.s;
        material.t = rsp.texture_scaling_factor.t;
    }
    uintptr_t segments[NUM_SEGMENTS * 2];
    for (unsigned int i = 0; i < NUM_SEGMENTS; i++) {
        segments[i] = (uintptr_t)rsp.segments[i];
        segments[NUM_SEGMENTS + i] = gSegments[i];
    }
    struct NativeMesh* mesh = NULL;
    for (unsigned int i = 0; i < OOT_PSP_NATIVE_MESH_ENTRIES; i++) {
        struct NativeMesh* candidate = &sNativeMeshes[i];
        if (candidate->commands == *cursor &&
            memcmp(candidate->segments, segments, sizeof(segments)) == 0 &&
            memcmp(&candidate->material, &material, sizeof(material)) == 0 && gfx_native_matches(candidate)) {
            mesh = candidate;
            break;
        }
    }
    if (!mesh) {
        if (!gfx_native_has_mesh_suffix(*cursor)) return false;
        for (unsigned int i = 0; i < OOT_PSP_NATIVE_MESH_ENTRIES; i++) {
            struct NativeMesh* candidate = &sNativeMeshes[sNativeMeshVictim++ % OOT_PSP_NATIVE_MESH_ENTRIES];
            if (!candidate->pinned && !candidate->pending_groups) { mesh = candidate; break; }
        }
        if (!mesh) return false;
        /* A changed source gets separate storage while old draws or deferred
         * RSP slots still refer to a previous snapshot. Failed builds are
         * retried next time: a writer may turn a fallback list into a mesh. */
        mesh->commands = *cursor;
        mesh->material = material;
        memcpy(mesh->segments, segments, sizeof(segments));
        mesh->valid = gfx_native_build(mesh, *cursor);
    }
    const float (*model)[4] = rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1];
    if (!mesh->valid || model[0][3] != 0 || model[1][3] != 0 || model[2][3] != 0 ||
        model[3][3] != 1 || !gfx_native_visible(mesh)) return false;
    gfx_flush();
    gfx_apply_projection_matrix();
    gfx_scegu_draw_native_mesh(mesh->vertices, mesh->indices, mesh->index_count,
                              rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1], rsp.geometry_mode & G_CULL_BOTH);
    mesh->pinned = true;
#if defined(OOTDEBUG)
    sPerformanceInputTriangleCount += mesh->index_count / 3;
    sPerformanceOutputTriangleCount += mesh->index_count / 3;
    sPerformanceDrawCallCount++;
    if (rendering_state.alpha_blend) {
        sPerformanceTranslucentDrawCallCount++;
        sPerformanceTranslucentTriangleCount += mesh->index_count / 3;
    } else {
        sPerformanceOpaqueDrawCallCount++;
        sPerformanceOpaqueTriangleCount += mesh->index_count / 3;
    }
    if (mesh->index_count / 3 > sPerformanceMaxBatchTriangles) sPerformanceMaxBatchTriangles = mesh->index_count / 3;
#endif
    gfx_native_forget(mesh->written);
    sNativePendingMask |= mesh->written;
    for (unsigned int i = 0; i < MAX_VERTICES; i++) {
        if (sNativePending[i].mask) continue;
        struct NativePending* p = &sNativePending[i];
        p->mask = mesh->written;
        p->mesh = mesh;
        mesh->pending_groups++;
        memcpy(p->model, rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1], sizeof(p->model));
        memcpy(p->projection, sClipProjection, sizeof(p->projection));
        p->aspect = 1.0f; /* Native meshes use the unadjusted world projection. */
        p->s = rsp.texture_scaling_factor.s;
        p->t = rsp.texture_scaling_factor.t;
        break;
    }
    *cursor = mesh->end; /* Execute ENDDL normally, preserving the return stack. */
    return true;
}
#else
#define gfx_native_try(cursor) false
#endif

#if OOT_PSP_ME_RENDER
static uint32_t sGfxYieldTick;
#endif

static void gfx_run_dl(Gfx* cmd) {
#define GFX_DL_RETURN_STACK_SIZE 64
    Gfx* returnStack[GFX_DL_RETURN_STACK_SIZE];
    uint32_t returnDepth = 0;

    if (!gfx_translate_dl_cursor(&cmd)) {
        return;
    }

    for (;;) {
        uint32_t opcode = cmd->words.w0 >> 24;
#if OOT_PSP_ME_RENDER
        /* An audio job waits at most a few hundred commands for the ME. */
        if ((++sGfxYieldTick & 255U) == 0) {
            OotPspMeRender_Yield();
        }
#endif
#if GFX_PSP_GE && defined(OOTDEBUG)
        sPerformanceCommandCount++;
#endif
#if GFX_PSP_GE && OOT_PSP_GFX_DIAGNOSTICS
        sCurrentCmd.addr = (uintptr_t)cmd;
        sCurrentCmd.w0 = cmd->words.w0;
        sCurrentCmd.w1 = cmd->words.w1;
#endif
        
        switch (opcode) {
            // RSP commands:
            case G_MTX: {
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_MTX);
#ifdef F3DEX_GBI_2
                gfx_sp_matrix(C0(0, 8) ^ G_MTX_PUSH, (const int32_t *) seg_addr(cmd->words.w1));
#else
                gfx_sp_matrix(C0(16, 8), (const int32_t *) seg_addr(cmd->words.w1));
#endif
                break;
            }
            case (uint8_t)G_POPMTX:
#ifdef F3DEX_GBI_2
                gfx_sp_pop_matrix(cmd->words.w1 / 64);
#else
                gfx_sp_pop_matrix(1);
#endif
                break;
            case G_MOVEMEM:
#ifdef F3DEX_GBI_2
                gfx_sp_movemem(C0(0, 8), C0(8, 8) * 8, seg_addr(cmd->words.w1));
#else
                gfx_sp_movemem(C0(16, 8), 0, seg_addr(cmd->words.w1));
#endif
                break;
            case (uint8_t)G_MOVEWORD:
#ifdef F3DEX_GBI_2
                gfx_sp_moveword(C0(16, 8), C0(0, 16), cmd->words.w1);
#else
                gfx_sp_moveword(C0(0, 8), C0(8, 16), cmd->words.w1);
#endif
                break;
            case (uint8_t)G_TEXTURE:
#ifdef F3DEX_GBI_2
                gfx_sp_texture(C1(16, 16), C1(0, 16), C0(11, 3), C0(8, 3), C0(1, 7));
#else
                gfx_sp_texture(C1(16, 16), C1(0, 16), C0(11, 3), C0(8, 3), C0(0, 8));
#endif
                break;
            case (uint8_t)G_RDPHALF_1:
                rsp.rdp_half_1 = cmd->words.w1;
                break;
            case (uint8_t)G_BRANCH_Z:
                /*
                 * The PSP path does not retain the RSP's fixed-point screen Z.
                 * Follow the detailed branch so conditional scene chunks are
                 * rendered instead of falling through to an empty display list.
                 */
                if (rsp.rdp_half_1 != 0) {
                    Gfx* branchTarget = (Gfx*)seg_addr(rsp.rdp_half_1);

                    if (!gfx_translate_dl_cursor(&branchTarget)) {
                        return;
                    }

                    cmd = branchTarget;
                    continue;
                }
                break;
            case G_VTX: {
                bool nativeMesh;
                {
                    OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_NATIVE_MESH);
                    nativeMesh = gfx_native_try(&cmd);
                }
                if (nativeMesh) continue;
            }
            {
#ifdef F3DEX_GBI_2
#if GFX_PSP_GE
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_VTX);
                if (!gfx_sp_vertex_f3dex2(cmd->words.w0, cmd->words.w1)) {
                    return;
                }
#else
                if (!gfx_sp_vertex(C0(12, 8), C0(1, 7) - C0(12, 8), seg_addr(cmd->words.w1))) {
                    return;
                }
#endif
#elif defined(F3DEX_GBI) || defined(F3DLP_GBI)
                if (!gfx_sp_vertex(C0(10, 6), C0(16, 8) / 2, seg_addr(cmd->words.w1))) {
                    return;
                }
#else
                if (!gfx_sp_vertex((C0(0, 16)) / sizeof(Vtx), C0(16, 4), seg_addr(cmd->words.w1))) {
                    return;
                }
#endif
                break;
            }
            case (uint8_t)G_CULLDL:
            {
                uint32_t firstVertex;
                uint32_t lastVertex;

#if defined(F3DEX_GBI_2) || defined(F3DEX_GBI) || defined(F3DLP_GBI)
                firstVertex = C0(0, 16) / 2;
                lastVertex = C1(0, 16) / 2;
#else
                const uint32_t endOffset = C1(0, 16) / 40;

                firstVertex = C0(0, 16) / 40;
                if (endOffset == 0) {
                    break;
                }
                lastVertex = endOffset - 1;
#endif

                if (gfx_sp_cull_display_list(firstVertex, lastVertex)) {
                    if (returnDepth == 0) {
                        return;
                    }
                    cmd = returnStack[--returnDepth];
                    continue;
                }
                break;
            }
            case G_DL:
            {
                Gfx* target = (Gfx*)seg_addr(cmd->words.w1);

                if (!gfx_translate_dl_cursor(&target)) {
                    return;
                }

                if (C0(16, 1) == 0) {
                    if (returnDepth >= GFX_DL_RETURN_STACK_SIZE) {
                        gfx_log_bad_dl_cursor("return-stack-overflow", (uintptr_t)target,
                                              (uintptr_t)target);
                        return;
                    }
                    returnStack[returnDepth++] = cmd + 1;
                }
                cmd = target;
                continue;
            }
#if GFX_PSP_GE && defined(F3DEX_GBI_2)
            case (uint8_t)G_BG_1CYC:
            case (uint8_t)G_BG_COPY:
                gfx_sp_s2dex_bg_rect(opcode, seg_addr(cmd->words.w1));
                break;
#endif
            case (uint8_t)G_ENDDL:
                if (returnDepth == 0) {
                    return;
                }
                cmd = returnStack[--returnDepth];
                continue;
#ifdef F3DEX_GBI_2
            case G_GEOMETRYMODE:
                gfx_sp_geometry_mode(~C0(0, 24), cmd->words.w1);
                break;
#else
            case (uint8_t)G_SETGEOMETRYMODE:
                gfx_sp_geometry_mode(0, cmd->words.w1);
                break;
            case (uint8_t)G_CLEARGEOMETRYMODE:
                gfx_sp_geometry_mode(cmd->words.w1, 0);
                break;
#endif
            case (uint8_t)G_TRI1: {
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_TRI);
#ifdef F3DEX_GBI_2
                gfx_sp_triangles(cmd->words.w0, 0, 1);
#elif defined(F3DEX_GBI) || defined(F3DLP_GBI)
                gfx_sp_triangles(cmd->words.w1, 0, 1);
#else
                gfx_sp_triangles(cmd->words.w1, 0, 1);
#endif
                break;
            }
#if defined(F3DEX_GBI_2) || defined(F3DEX_GBI) || defined(F3DLP_GBI)
            case (uint8_t)G_TRI2: {
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_TRI);
                gfx_sp_triangles(cmd->words.w0, cmd->words.w1, 2);
                break;
            }
#endif
#ifdef F3DEX_GBI_2
            case (uint8_t)G_QUAD: {
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_TRI);
                gfx_sp_triangles(cmd->words.w0, cmd->words.w1, 2);
                break;
            }
#endif
            case (uint8_t)G_SETOTHERMODE_L:
#ifdef F3DEX_GBI_2
                gfx_sp_set_other_mode(31 - C0(8, 8) - C0(0, 8), C0(0, 8) + 1, cmd->words.w1);
#else
                gfx_sp_set_other_mode(C0(8, 8), C0(0, 8), cmd->words.w1);
#endif
                break;
            case (uint8_t)G_SETOTHERMODE_H:
#ifdef F3DEX_GBI_2
                gfx_sp_set_other_mode(63 - C0(8, 8) - C0(0, 8), C0(0, 8) + 1, (uint64_t) cmd->words.w1 << 32);
#else
                gfx_sp_set_other_mode(C0(8, 8) + 32, C0(0, 8), (uint64_t) cmd->words.w1 << 32);
#endif
                break;
            
            // RDP Commands:
            case G_NOOP:
#if OOT_PSP_ME_RENDER
                if ((cmd->words.w0 & 0x00ffff00U) == OOT_PSP_FLEX_BOUNDS_CMD) {
                    if (gfx_flex_outside(cmd->words.w0 & 255, cmd->words.w1)) {
                        cmd += cmd->words.w1 & 255;
                    }
                    break;
                }
#endif
                if ((cmd->words.w0 & 0x00ffffffU) == OOT_PSP_SHADOW_CMD) {
                    gfx_flush();
                    sPendingShadowMask = (const OotPspShadowMask*)seg_addr(cmd->words.w1);
                } else if ((cmd->words.w0 & 0x00ffffffU) == OOT_PSP_FOG_PROJECTION_CMD) {
                    gfx_set_fog_projection((const OotPspFogProjection*)seg_addr(cmd->words.w1));
                } else {
                    gfx_dp_noop(cmd->words.w1);
                }
                break;
            case G_RDPSETOTHERMODE:
                gfx_dp_set_other_mode(cmd->words.w0 & 0x00FFFFFFU, cmd->words.w1);
                break;
            case G_SETTIMG: {
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_TEX_CMDS);
                gfx_dp_set_texture_image(C0(21, 3), C0(19, 2), C0(0, 12) + 1, seg_addr(cmd->words.w1));
                break;
            }
            case G_LOADBLOCK: {
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_TEX_CMDS);
                gfx_dp_load_block(C1(24, 3), C0(12, 12), C0(0, 12), C1(12, 12), C1(0, 12));
                break;
            }
            case G_LOADTILE: {
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_TEX_CMDS);
                gfx_dp_load_tile(C1(24, 3), C0(12, 12), C0(0, 12), C1(12, 12), C1(0, 12));
                break;
            }
            case G_SETTILE: {
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_TEX_CMDS);
                gfx_dp_set_tile(C0(21, 3), C0(19, 2), C0(9, 9), C0(0, 9), C1(24, 3), C1(20, 4), C1(18, 2), C1(14, 4), C1(10, 4), C1(8, 2), C1(4, 4), C1(0, 4));
                break;
            }
            case G_SETTILESIZE: {
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_TEX_CMDS);
                gfx_dp_set_tile_size(C1(24, 3), C0(12, 12), C0(0, 12), C1(12, 12), C1(0, 12));
                break;
            }
            case G_LOADTLUT: {
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_TEX_CMDS);
                gfx_dp_load_tlut(C1(24, 3), C1(14, 10));
                break;
            }
            case G_SETENVCOLOR:
                gfx_dp_set_env_color(C1(24, 8), C1(16, 8), C1(8, 8), C1(0, 8));
                break;
            case G_SETPRIMCOLOR:
                gfx_dp_set_prim_color(C0(0, 8), C1(24, 8), C1(16, 8), C1(8, 8), C1(0, 8));
                break;
            case G_SETFOGCOLOR:
                gfx_dp_set_fog_color(C1(24, 8), C1(16, 8), C1(8, 8), C1(0, 8));
                break;
            case G_SETFILLCOLOR:
                gfx_dp_set_fill_color(cmd->words.w1);
                break;
            case G_SETPRIMDEPTH:
                gfx_dp_set_prim_depth(C1(16, 16));
                break;
            case G_SETCOMBINE: {
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_COMBINE);
                gfx_dp_set_combine(cmd->words.w0, cmd->words.w1);
                break;
            }
            // G_SETPRIMCOLOR, G_CCMUX_PRIMITIVE, G_ACMUX_PRIMITIVE, is used by Goddard
            // G_CCMUX_TEXEL1, LOD_FRACTION is used in Bowser room 1
            case G_TEXRECT:
            case G_TEXRECTFLIP:
            {
                int32_t lrx, lry, tile, ulx, uly;
                uint32_t uls, ult, dsdx, dtdy;
#ifdef F3DEX_GBI_2E
                lrx = (int32_t)(C0(0, 24) << 8) >> 8;
                lry = (int32_t)(C1(0, 24) << 8) >> 8;
                ++cmd;
                ulx = (int32_t)(C0(0, 24) << 8) >> 8;
                uly = (int32_t)(C1(0, 24) << 8) >> 8;
                ++cmd;
                uls = C0(16, 16);
                ult = C0(0, 16);
                dsdx = C1(16, 16);
                dtdy = C1(0, 16);
#else
                lrx = C0(12, 12);
                lry = C0(0, 12);
                tile = C1(24, 3);
                ulx = C1(12, 12);
                uly = C1(0, 12);
                ++cmd;
                uls = C1(16, 16);
                ult = C1(0, 16);
                ++cmd;
                dsdx = C1(16, 16);
                dtdy = C1(0, 16);
#endif
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_RECT);
                gfx_dp_texture_rectangle(ulx, uly, lrx, lry, tile, uls, ult, dsdx, dtdy, opcode == G_TEXRECTFLIP);
                break;
            }
            case G_FILLRECT:
#ifdef F3DEX_GBI_2E
            {
                int32_t lrx, lry, ulx, uly;
                lrx = (int32_t)(C0(0, 24) << 8) >> 8;
                lry = (int32_t)(C1(0, 24) << 8) >> 8;
                ++cmd;
                ulx = (int32_t)(C0(0, 24) << 8) >> 8;
                uly = (int32_t)(C1(0, 24) << 8) >> 8;
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_RECT);
                gfx_dp_fill_rectangle(ulx, uly, lrx, lry);
                break;
            }
#else
            {
                OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_RECT);
                gfx_dp_fill_rectangle(C1(12, 12), C1(0, 12), C0(12, 12), C0(0, 12));
                break;
            }
#endif
            case G_SETSCISSOR:
                gfx_dp_set_scissor(C1(24, 2), C0(12, 12), C0(0, 12), C1(12, 12), C1(0, 12));
                break;
            case G_SETZIMG:
                gfx_dp_set_z_image(seg_addr(cmd->words.w1));
                break;
            case G_SETCIMG:
                gfx_dp_set_color_image(C0(21, 3), C0(19, 2), C0(0, 11), seg_addr(cmd->words.w1));
                break;
        }
        ++cmd;
    }
#undef GFX_DL_RETURN_STACK_SIZE
}

static void gfx_sp_reset() {
    sPendingShadowMask = NULL;
    gfx_set_fog_projection(NULL);
#if GFX_PSP_GE && defined(F3DEX_GBI_2) && OOT_PSP_NATIVE_MESH_ENTRIES > 0
    /* Preserve the renderer's cross-run slot semantics before resetting RSP state. */
    gfx_native_materialize(UINT64_MAX);
#endif
    rsp.modelview_matrix_stack_size = 1;
    rsp.current_num_lights = 2;
    sLightingStateDirty = true;
    rsp.lights_changed = true;
    rsp.rdp_half_1 = 0;
    sHudAnchor = OOT_PSP_HUD_ANCHOR_NONE;
    sHudViewportFullscreen = true;
    gfx_update_screen_metrics();
    memset(rsp.segments, 0, sizeof(rsp.segments));
#if GFX_PSP_GE
#if OOT_PSP_GFX_DIAGNOSTICS
    memset(rsp.segment_cmd, 0, sizeof(rsp.segment_cmd));
    memset(&sCurrentCmd, 0, sizeof(sCurrentCmd));
#endif
#endif
}

void gfx_get_dimensions(uint32_t *width, uint32_t *height) {
    gfx_wapi->get_dimensions(width, height);
}

void gfx_set_dimensions(uint32_t width, uint32_t height) {
    if ((width == 0) || (height == 0) ||
        ((gfx_current_dimensions.width == width) && (gfx_current_dimensions.height == height))) {
        return;
    }

    gfx_current_dimensions.width = width;
    gfx_current_dimensions.height = height;
    gfx_update_screen_metrics();
    gfx_rapi->on_resize();
}


float times[30];
float time_avg;
float time_first_200;
int total_frame_counter;
int frame_counter;

void gfx_init(struct GfxWindowManagerAPI *wapi, struct GfxRenderingAPI *rapi, const char *game_name, bool start_in_fullscreen) {
    gfx_wapi = wapi;
    gfx_rapi = rapi;
    gfx_wapi->init(game_name, start_in_fullscreen);
    gfx_rapi->init();
    rendering_state.color_combiner_valid = false;
    rendering_state.tri_pipeline_dirty = true;
    rendering_state.backend_state_dirty = true;

    int i;
    for(i=0;i<30;i++){
        times[i] = 0.0f;
    }
    frame_counter = 0;
    time_avg = 0.0f;
    time_first_200 = 0;
    total_frame_counter = 0;

    // Used in the 120 star TAS
    static uint32_t precomp_shaders[] = {
        0x01200200,
        0x00000045,
        0x00000200,
        0x01200a00,
        0x00000a00,
        0x01a00045,
        0x00000551,
        0x01045045,
        0x05a00a00,
        0x01200045,
        0x05045045,
        0x01045a00,
        0x01a00a00,
        0x0000038d,
        0x01081081,
        0x0120038d,
        0x03200045,
        0x03200a00,
        0x01a00a6f,
        0x01141045,
        0x07a00a00,
        0x05200200,
        0x03200200,
        0x09200200,
        0x0920038d,
        0x09200045
    };
    for (size_t i = 0; i < sizeof(precomp_shaders) / sizeof(uint32_t); i++) {
        gfx_lookup_or_create_shader_program(precomp_shaders[i]);
    }

    memcpy(rsp.P_matrix, identity_matrix, sizeof(identity_matrix));
    memcpy(rsp.modelview_matrix_stack[0], identity_matrix, sizeof(identity_matrix));

    gfx_wapi->get_dimensions(&gfx_current_dimensions.width, &gfx_current_dimensions.height);
    if (gfx_current_dimensions.height == 0) {
        // Avoid division by zero
        gfx_current_dimensions.height = 1;
    }
    gfx_update_screen_metrics();
}

struct GfxRenderingAPI *gfx_get_current_rendering_api(void) {
    return gfx_rapi;
}

void gfx_start_frame(void) {
    OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_FRAME);
    //sceIoWrite(1, "----START FRAME!\n", 18);
#if GFX_PSP_GE
    /* The previous tick's GE/presentation waits ran on the video thread while
     * game logic built this display list. Fence before recycling render data. */
    OotPspVideoThread_Wait();
#if defined(F3DEX_GBI_2) && OOT_PSP_NATIVE_MESH_ENTRIES > 0
    for (unsigned int i = 0; i < OOT_PSP_NATIVE_MESH_ENTRIES; i++) {
        sNativeMeshes[i].pinned = false;
    }
#endif
    sTextureCacheFrameSerial++;
    if (sTextureCacheFrameSerial == 0) {
        sTextureCacheFrameSerial = 1;
    }
#if defined(OOTDEBUG)
    sPerformanceCommandCount = 0;
    sPerformanceInputTriangleCount = 0;
    sPerformanceOutputTriangleCount = 0;
    sPerformanceFlushCount = 0;
    sPerformanceDrawCallCount = 0;
    sPerformanceOpaqueDrawCallCount = 0;
    sPerformanceOpaqueTriangleCount = 0;
    sPerformanceTranslucentDrawCallCount = 0;
    sPerformanceTranslucentTriangleCount = 0;
    sPerformanceMaxBatchTriangles = 0;
    sPerformanceTextureUploadCount = 0;
#endif
    memset(sValidatedDlCursorCache, 0, sizeof(sValidatedDlCursorCache));
    memset(sValidatedReadCache, 0, sizeof(sValidatedReadCache));
#endif
    gfx_wapi->handle_events();
}

/* Interpret one display list into the open GU list. Allegrex starts and
 * finishes the frame around it (gfx_run); with PSP_ME_RENDER this body runs
 * on the Media Engine (oot_psp_me_render.c). */
void gfx_run_body(void* commands) {
    OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_DL);
    gfx_run_dl((Gfx*)commands);
    gfx_flush();
}

void gfx_run(Gfx *commands) {
    OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_FRAME);
#if GFX_PSP_GE && defined(OOTDEBUG)
    uint64_t displayListStartUsec;
    uint64_t displayListEndUsec;
    uint64_t submitEndUsec;
#endif

    gfx_sp_reset();
    
    //INFO_MSG("New frame");
    
    if (!gfx_wapi->start_frame()) {
        dropped_frame = true;
        return;
    }
    dropped_frame = false;
    gfx_rapi->start_frame();
#if defined(TARGET_PSP)
    sFullDisplay = gfx_scegu_uses_full_display();
#endif
    /* The GU backend invalidates its texture binding at frame start because callback rendering may have changed
     * it. Mirror that here so the first material rebinds once, while later materials can use the cross-draw
     * binding cache. */
    rendering_state.bound_texture_id = 0;
    rendering_state.bound_texture_tile = -1;
    gfx_mark_tri_pipeline_dirty();
    sUploadedProjectionValid = false;
#if GFX_PSP_GE && defined(OOTDEBUG)
    displayListStartUsec = OotPspPerformance_Now();
#endif
    OotPspMeRender_ExecuteBody(commands);
#if GFX_PSP_GE && defined(OOTDEBUG)
    displayListEndUsec = OotPspPerformance_Now();
#endif
    gfx_rapi->end_frame();
    gfx_wapi->swap_buffers_begin();
#if GFX_PSP_GE && defined(OOTDEBUG)
    submitEndUsec = OotPspPerformance_Now();
    OotPspPerformance_RecordGfx(
        displayListEndUsec - displayListStartUsec, submitEndUsec - displayListEndUsec, sPerformanceCommandCount,
        sPerformanceInputTriangleCount, sPerformanceOutputTriangleCount, sPerformanceFlushCount,
        sPerformanceDrawCallCount, sPerformanceOpaqueDrawCallCount, sPerformanceOpaqueTriangleCount,
        sPerformanceTranslucentDrawCallCount, sPerformanceTranslucentTriangleCount,
        sPerformanceMaxBatchTriangles, sPerformanceTextureUploadCount);
#endif
    //double t1 = gfx_wapi->get_time();

}

void gfx_end_frame(void) {
    OOT_PSP_ZONE(OOT_PSP_ZONE_RENDER_FRAME);
    OotPspZoneProfile_FrameRendered();
    //sceIoWrite(1, "----END FRAME!\n", 16);
    if (!dropped_frame) {
        gfx_rapi->finish_render();
        gfx_wapi->swap_buffers_end();
    }

}

void gfx_invalidate_render_state(void) {
#if GFX_PSP_GE
    OotPspVideoThread_Wait();
#endif
    gfx_flush();

    if (gfx_rapi != NULL) {
        gfx_rapi->unload_shader(NULL);
    }

    rendering_state.shader_program = NULL;
    rendering_state.color_combiner_valid = false;
    rendering_state.tri_pipeline_dirty = true;
    rendering_state.backend_state_dirty = true;
    sUploadedProjectionValid = false;
}

void gfx_render_callback_frame(void (*draw_callback)(void *arg), void *arg) {
    gfx_start_frame();

    if (!gfx_wapi->start_frame()) {
        dropped_frame = true;
        return;
    }

    dropped_frame = false;
    gfx_rapi->start_frame();
#if defined(TARGET_PSP)
    sFullDisplay = gfx_scegu_uses_full_display();
#endif
    sUploadedProjectionValid = false;

    if (draw_callback != NULL) {
        draw_callback(arg);
    }

    gfx_rapi->end_frame();
    gfx_wapi->swap_buffers_begin();
    gfx_end_frame();
    gfx_invalidate_render_state();
}
