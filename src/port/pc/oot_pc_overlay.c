/* 2D overlay drawing for the PC home menu (see oot_pc_overlay.h).
 *
 * Text comes from the system font rasterized with GDI or Core Text into
 * one glyph atlas per pixel size, so it stays sharp at any window size. */

#include "oot_pc_overlay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <CoreText/CoreText.h>
#elif defined(TARGET_VITA)
#include <SDL2/SDL.h>
#include <SDL2/SDL2_gfxPrimitives.h>
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#ifdef TARGET_VITA
#include "port/vita/gxm.h"
#else
#include "gfx_pc_gl_loader.h"
#endif
#include "gfx_pc_gu.h"

#define OVERLAY_FIRST_GLYPH 32
#define OVERLAY_LAST_GLYPH 126
#define OVERLAY_GLYPH_COUNT (OVERLAY_LAST_GLYPH - OVERLAY_FIRST_GLYPH + 1)
#define OVERLAY_MAX_ATLASES 8
#define OVERLAY_MAX_VERTICES 6000

#define OVERLAY_MODE_SOLID 0
#define OVERLAY_MODE_GLYPH 1
#define OVERLAY_MODE_BLUR 2

typedef struct OverlayGlyph {
    float u0, v0, u1, v1;
    int width;
    int height;
    int originX; /* left edge relative to the pen */
    int originY; /* top edge above the baseline */
    int advance;
} OverlayGlyph;

typedef struct OverlayAtlas {
    int pixelSize;
    unsigned int texture;
    unsigned int lastUse;
    OverlayGlyph glyphs[OVERLAY_GLYPH_COUNT];
} OverlayAtlas;

#ifndef TARGET_VITA
typedef struct OverlayVertex {
    float x, y, u, v;
    uint32_t color;
} OverlayVertex;

#endif
static bool sInitialized;
#ifndef TARGET_VITA
static bool sFailed;
static unsigned int sProgram;
static unsigned int sVao;
static unsigned int sVbo;
static GLint uScreen;
static GLint uMode;
static GLint uTexel;
static GLint uTex;
#endif
static OverlayAtlas sAtlases[OVERLAY_MAX_ATLASES];
#ifndef TARGET_VITA
static unsigned int sUseCounter;
#endif
static OverlayVertex sVertices[OVERLAY_MAX_VERTICES];
static int sVertexCount;
static int sBatchMode = -1;
static unsigned int sBatchTexture;
static int sWindowWidth;
static int sWindowHeight;

/* Blurred background: the render target downsampled twice. */
#ifndef TARGET_VITA
static unsigned int sBgFramebuffers[2];
static unsigned int sBgTextures[2];
static int sBgWidth[2];
static int sBgHeight[2];
#endif
static bool sBgValid;

#ifdef TARGET_VITA
static bool Overlay_Init(void) {
    sInitialized = true;
    return true;
}
#else
static const char* sVertexShader = "#version 330 core\n"
                                   "layout(location = 0) in vec2 aPos;\n"
                                   "layout(location = 1) in vec2 aUv;\n"
                                   "layout(location = 2) in vec4 aColor;\n"
                                   "uniform vec2 uScreen;\n"
                                   "out vec2 vUv;\n"
                                   "out vec4 vColor;\n"
                                   "void main() {\n"
                                   "    vec2 p = aPos / uScreen * 2.0 - 1.0;\n"
                                   "    gl_Position = vec4(p.x, -p.y, 0.0, 1.0);\n"
                                   "    vUv = aUv;\n"
                                   "    vColor = aColor;\n"
                                   "}\n";

static const char* sFragmentShader =
    "#version 330 core\n"
    "in vec2 vUv;\n"
    "in vec4 vColor;\n"
    "uniform sampler2D uTex;\n"
    "uniform int uMode;\n"
    "uniform vec2 uTexel;\n"
    "out vec4 fragColor;\n"
    "void main() {\n"
    "    if (uMode == 0) {\n"
    "        fragColor = vColor;\n"
    "    } else if (uMode == 1) {\n"
    "        fragColor = vec4(vColor.rgb, vColor.a * texture(uTex, vUv).r);\n"
    "    } else {\n"
    "        vec3 sum = vec3(0.0);\n"
    "        float weight = 0.0;\n"
    "        for (int y = -2; y <= 2; y++) {\n"
    "            for (int x = -2; x <= 2; x++) {\n"
    "                float w = (3.0 - abs(float(x))) * (3.0 - abs(float(y)));\n"
    "                sum += texture(uTex, vUv + vec2(x, y) * uTexel * 1.5).rgb * w;\n"
    "                weight += w;\n"
    "            }\n"
    "        }\n"
    "        fragColor = vec4(sum / weight, 1.0) * vColor;\n"
    "    }\n"
    "}\n";

static unsigned int Overlay_CompileShader(GLenum type, const char* source) {
    unsigned int shader = glCreateShader(type);
    GLint ok = 0;

    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = { 0 };

        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        fprintf(stderr, "oot-pc overlay shader compile failed:\n%s\n", log);
        return 0;
    }
    return shader;
}

static bool Overlay_Init(void) {
    unsigned int vs;
    unsigned int fs;
    GLint ok = 0;

    if (sInitialized || sFailed) {
        return sInitialized;
    }
    vs = Overlay_CompileShader(GL_VERTEX_SHADER, sVertexShader);
    fs = Overlay_CompileShader(GL_FRAGMENT_SHADER, sFragmentShader);
    if (vs == 0 || fs == 0) {
        sFailed = true;
        return false;
    }
    sProgram = glCreateProgram();
    glAttachShader(sProgram, vs);
    glAttachShader(sProgram, fs);
    glLinkProgram(sProgram);
    glGetProgramiv(sProgram, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = { 0 };

        glGetProgramInfoLog(sProgram, sizeof(log), NULL, log);
        fprintf(stderr, "oot-pc overlay shader link failed:\n%s\n", log);
        sFailed = true;
        return false;
    }
    uScreen = glGetUniformLocation(sProgram, "uScreen");
    uMode = glGetUniformLocation(sProgram, "uMode");
    uTexel = glGetUniformLocation(sProgram, "uTexel");
    uTex = glGetUniformLocation(sProgram, "uTex");

    glGenVertexArrays(1, &sVao);
    glBindVertexArray(sVao);
    glGenBuffers(1, &sVbo);
    glBindBuffer(GL_ARRAY_BUFFER, sVbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(sVertices), NULL, GL_STREAM_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(OverlayVertex), (void*)offsetof(OverlayVertex, x));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(OverlayVertex), (void*)offsetof(OverlayVertex, u));
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(OverlayVertex),
                          (void*)offsetof(OverlayVertex, color));
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    sInitialized = true;
    return true;
}
#endif

/* ------------------------------------------------------------------------ */
/* Font atlases */

#ifdef TARGET_VITA
/* SDL2_gfx caches glyphs by character, even across software renderers.
 * Build one bitmap while its renderer is alive and scale only the metrics. */
static void Overlay_BuildAtlas(OverlayAtlas* atlas) {
    SDL_Surface* image = SDL_CreateRGBSurfaceWithFormat(0, 160, 60, 32, SDL_PIXELFORMAT_ABGR8888);
    SDL_Renderer* renderer = image ? SDL_CreateSoftwareRenderer(image) : NULL;
    if (!renderer) {
        SDL_FreeSurface(image);
        return;
    }
    memset(atlas, 0, sizeof(*atlas));
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0);
    SDL_RenderClear(renderer);
    for (int i = 0; i < OVERLAY_GLYPH_COUNT; i++) {
        int x = i % 16 * 10 + 1;
        int y = i / 16 * 10 + 1;
        OverlayGlyph* g = &atlas->glyphs[i];
        characterRGBA(renderer, x, y, OVERLAY_FIRST_GLYPH + i, 255, 255, 255, 255);
        g->u0 = x / 160.f;
        g->u1 = (x + 8) / 160.f;
        g->v0 = y / 60.f;
        g->v1 = (y + 8) / 60.f;
    }
    SDL_RenderPresent(renderer);
    atlas->texture = Gxm_Font(image->pixels);
    SDL_DestroyRenderer(renderer);
    SDL_FreeSurface(image);
}
#else
static void Overlay_BuildAtlas(OverlayAtlas* atlas, int pixelSize) {
#ifdef __APPLE__
    CTFontRef font = CTFontCreateUIFontForLanguage(kCTFontUIFontEmphasizedSystem, pixelSize, NULL);
    CGGlyph glyphIds[OVERLAY_GLYPH_COUNT];
    CGContextRef context = NULL;
#else
    static const MAT2 kIdentity = { { 0, 1 }, { 0, 0 }, { 0, 0 }, { 0, 1 } };
    HDC dc = CreateCompatibleDC(NULL);
    HFONT font = CreateFontW(-pixelSize, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    HGDIOBJ oldFont = SelectObject(dc, font);
#endif
    int atlasWidth = (pixelSize > 40) ? 1024 : 512;
    int atlasHeight;
    int penX = 1;
    int penY = 1;
    int rowHeight = 0;
    int slotX[OVERLAY_GLYPH_COUNT];
    int slotY[OVERLAY_GLYPH_COUNT];
    uint8_t* pixels;
#ifndef __APPLE__
    uint8_t* scratch;
    size_t scratchSize = (size_t)(pixelSize * 3 + 8) * (pixelSize * 3 + 8);
#endif
    int i;

    memset(atlas, 0, sizeof(*atlas));
    atlas->pixelSize = pixelSize;

    /* Pass 1: metrics and shelf packing. */
    for (i = 0; i < OVERLAY_GLYPH_COUNT; i++) {
        OverlayGlyph* glyph = &atlas->glyphs[i];
#ifdef __APPLE__
        UniChar ch = OVERLAY_FIRST_GLYPH + i;
        CGSize advance;
        CGRect bounds;

        if (!CTFontGetGlyphsForCharacters(font, &ch, &glyphIds[i], 1)) {
            glyph->advance = pixelSize / 3;
            continue;
        }
        CTFontGetAdvancesForGlyphs(font, kCTFontOrientationHorizontal, &glyphIds[i], &advance, 1);
        glyph->advance = (int)(advance.width + 0.5);
        bounds = CGRectIntegral(CTFontGetBoundingRectsForGlyphs(font, kCTFontOrientationHorizontal,
                                                               &glyphIds[i], NULL, 1));
        if (CGRectIsEmpty(bounds)) {
            continue;
        }
        glyph->width = bounds.size.width;
        glyph->height = bounds.size.height;
        glyph->originX = CGRectGetMinX(bounds);
        glyph->originY = CGRectGetMaxY(bounds);
#else
        GLYPHMETRICS gm;
        DWORD size = GetGlyphOutlineW(dc, (UINT)(OVERLAY_FIRST_GLYPH + i), GGO_GRAY8_BITMAP, &gm, 0, NULL, &kIdentity);

        if (size == GDI_ERROR) {
            glyph->advance = pixelSize / 3;
            continue;
        }
        glyph->advance = gm.gmCellIncX;
        if (size == 0) {
            continue; /* blank glyph (space) */
        }
        glyph->width = (int)gm.gmBlackBoxX;
        glyph->height = (int)gm.gmBlackBoxY;
        glyph->originX = gm.gmptGlyphOrigin.x;
        glyph->originY = gm.gmptGlyphOrigin.y;
#endif
        if (penX + glyph->width + 1 > atlasWidth) {
            penX = 1;
            penY += rowHeight + 1;
            rowHeight = 0;
        }
        slotX[i] = penX;
        slotY[i] = penY;
        penX += glyph->width + 1;
        if (glyph->height > rowHeight) {
            rowHeight = glyph->height;
        }
    }
    atlasHeight = penY + rowHeight + 1;

    /* Pass 2: draw coverage into the packed atlas. */
    pixels = calloc((size_t)atlasWidth * atlasHeight, 1);
#ifdef __APPLE__
    if (pixels != NULL) {
        context = CGBitmapContextCreate(pixels, atlasWidth, atlasHeight, 8, atlasWidth, NULL, kCGImageAlphaOnly);
    }
    for (i = 0; i < OVERLAY_GLYPH_COUNT && context != NULL; i++) {
        OverlayGlyph* glyph = &atlas->glyphs[i];
        if (glyph->width == 0) {
            continue;
        }
        /* Core Graphics places the origin at the bottom left. */
        CGPoint pen = CGPointMake(slotX[i] - glyph->originX, atlasHeight - slotY[i] - glyph->originY);
        CTFontDrawGlyphs(font, &glyphIds[i], &pen, 1, context);
#else
    scratch = malloc(scratchSize);
    for (i = 0; i < OVERLAY_GLYPH_COUNT && pixels != NULL && scratch != NULL; i++) {
        OverlayGlyph* glyph = &atlas->glyphs[i];
        GLYPHMETRICS gm;
        int pitch = (glyph->width + 3) & ~3;
        int x;
        int y;

        if (glyph->width == 0 || (size_t)pitch * glyph->height > scratchSize) {
            continue;
        }
        if (GetGlyphOutlineW(dc, (UINT)(OVERLAY_FIRST_GLYPH + i), GGO_GRAY8_BITMAP, &gm, (DWORD)scratchSize, scratch,
                             &kIdentity) == GDI_ERROR) {
            glyph->width = 0;
            continue;
        }
        for (y = 0; y < glyph->height; y++) {
            for (x = 0; x < glyph->width; x++) {
                unsigned int level = scratch[y * pitch + x];

                pixels[(size_t)(slotY[i] + y) * atlasWidth + slotX[i] + x] =
                    (uint8_t)((level >= 64) ? 255 : level * 4);
            }
        }
#endif
        glyph->u0 = (float)slotX[i] / atlasWidth;
        glyph->v0 = (float)slotY[i] / atlasHeight;
        glyph->u1 = (float)(slotX[i] + glyph->width) / atlasWidth;
        glyph->v1 = (float)(slotY[i] + glyph->height) / atlasHeight;
    }

    glGenTextures(1, &atlas->texture);
    glBindTexture(GL_TEXTURE_2D, atlas->texture);
    /* The game also uploads tightly packed texture rows. */
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, atlasWidth, atlasHeight, 0, GL_RED, GL_UNSIGNED_BYTE, pixels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

#ifdef __APPLE__
    if (context != NULL) {
        CGContextRelease(context);
    }
    CFRelease(font);
#else
    free(scratch);
    SelectObject(dc, oldFont);
    DeleteObject(font);
    DeleteDC(dc);
#endif
    free(pixels);
}

#endif
static OverlayAtlas* Overlay_GetAtlas(float pixelSize) {
    int size = (int)(pixelSize + 0.5f);
    OverlayAtlas* victim = &sAtlases[0];

    if (size < 6) {
        size = 6;
    } else if (size > 160) {
        size = 160;
    }
#ifdef TARGET_VITA
    if (!victim->texture) {
        Overlay_BuildAtlas(victim);
    }
    if (victim->pixelSize != size) {
        victim->pixelSize = size;
        for (int i = 0; i < OVERLAY_GLYPH_COUNT; i++) {
            OverlayGlyph* g = &victim->glyphs[i];
            g->width = g->advance = (size * 3 + 2) / 5;
            g->height = g->originY = size * 4 / 5;
        }
    }
#else
    for (int i = 0; i < OVERLAY_MAX_ATLASES; i++) {
        if (sAtlases[i].texture != 0 && sAtlases[i].pixelSize == size) {
            sAtlases[i].lastUse = ++sUseCounter;
            return &sAtlases[i];
        }
        if (sAtlases[i].texture == 0 || sAtlases[i].lastUse < victim->lastUse) {
            victim = &sAtlases[i];
        }
    }
    if (victim->texture != 0) {
        glDeleteTextures(1, &victim->texture);
    }
    Overlay_BuildAtlas(victim, size);
    victim->lastUse = ++sUseCounter;
#endif
    return victim;
}

/* ------------------------------------------------------------------------ */
/* Batching */

static void Overlay_Flush(void) {
    if (sVertexCount == 0) {
        return;
    }
#ifdef TARGET_VITA
    Gxm_Overlay(sVertices, sVertexCount, sBatchMode);
#else
    glUniform1i(uMode, sBatchMode);
    if (sBatchMode != OVERLAY_MODE_SOLID) {
        glBindTexture(GL_TEXTURE_2D, sBatchTexture);
    }
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(OverlayVertex) * sVertexCount, sVertices);
    glDrawArrays(GL_TRIANGLES, 0, sVertexCount);
#endif
    sVertexCount = 0;
}

static void Overlay_SetBatch(int mode, unsigned int texture) {
    if (mode != sBatchMode || (mode != OVERLAY_MODE_SOLID && texture != sBatchTexture)) {
        Overlay_Flush();
        sBatchMode = mode;
        sBatchTexture = texture;
    }
}

static void Overlay_Quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
                         uint32_t color) {
    OverlayVertex* v;

    if (sVertexCount + 6 > OVERLAY_MAX_VERTICES) {
        Overlay_Flush();
    }
    v = &sVertices[sVertexCount];
    v[0] = (OverlayVertex){ x0, y0, u0, v0, color };
    v[1] = (OverlayVertex){ x1, y0, u1, v0, color };
    v[2] = (OverlayVertex){ x0, y1, u0, v1, color };
    v[3] = (OverlayVertex){ x1, y0, u1, v0, color };
    v[4] = (OverlayVertex){ x1, y1, u1, v1, color };
    v[5] = (OverlayVertex){ x0, y1, u0, v1, color };
    sVertexCount += 6;
}

/* ------------------------------------------------------------------------ */
/* Background */

#ifdef TARGET_VITA
void OotPcOverlay_CaptureBackground(void) {
    sBgValid = Gxm_Background();
#else
static void Overlay_EnsureBackgroundTarget(int level, int width, int height) {
    if (sBgTextures[level] != 0 && sBgWidth[level] == width && sBgHeight[level] == height) {
        return;
    }
    if (sBgTextures[level] == 0) {
        glGenTextures(1, &sBgTextures[level]);
        glGenFramebuffers(1, &sBgFramebuffers[level]);
    }
    glBindTexture(GL_TEXTURE_2D, sBgTextures[level]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindFramebuffer(GL_FRAMEBUFFER, sBgFramebuffers[level]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sBgTextures[level], 0);
    sBgWidth[level] = width;
    sBgHeight[level] = height;
}

void OotPcOverlay_CaptureBackground(void) {
    int width;
    int height;
    int level;
    unsigned int source;
    int sourceWidth;
    int sourceHeight;

    if (!Overlay_Init()) {
        return;
    }
    PcGu_GetRenderSize(&width, &height);
    if (width < 8 || height < 8) {
        return;
    }
    source = PcGu_GetFramebuffer();
    sourceWidth = width;
    sourceHeight = height;
    for (level = 0; level < 2; level++) {
        int targetWidth = sourceWidth / 2;
        int targetHeight = sourceHeight / 2;

        Overlay_EnsureBackgroundTarget(level, targetWidth, targetHeight);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, source);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, sBgFramebuffers[level]);
        glBlitFramebuffer(0, 0, sourceWidth, sourceHeight, 0, 0, targetWidth, targetHeight, GL_COLOR_BUFFER_BIT,
                          GL_LINEAR);
        source = sBgFramebuffers[level];
        sourceWidth = targetWidth;
        sourceHeight = targetHeight;
    }
    sBgValid = true;
    PcGu_RestoreState();
#endif
}

void OotPcOverlay_ReleaseBackground(void) {
    sBgValid = false;
}

void OotPcOverlay_DrawBackground(uint32_t tint) {
    int targetWidth;
    int targetHeight;
    float dstWidth = (float)sWindowWidth;
    float dstHeight = (float)sWindowHeight;
    float x;
    float y;

    if (!sBgValid) {
        return;
    }
    /* Same placement as PcGu_PresentToWindow. */
    PcGu_GetRenderSize(&targetWidth, &targetHeight);
    if ((int64_t)sWindowWidth * targetHeight > (int64_t)sWindowHeight * targetWidth) {
        dstWidth = (float)sWindowHeight * targetWidth / targetHeight;
    } else {
        dstHeight = (float)sWindowWidth * targetHeight / targetWidth;
    }
    x = (sWindowWidth - dstWidth) * 0.5f;
    y = (sWindowHeight - dstHeight) * 0.5f;
#ifdef TARGET_VITA
    Overlay_SetBatch(OVERLAY_MODE_BLUR, 0);
    Overlay_Quad(x, y, x + dstWidth, y + dstHeight, 0, 0, 1, 1, tint);
#else
    Overlay_SetBatch(OVERLAY_MODE_BLUR, sBgTextures[1]);
    glUniform2f(uTexel, 1.0f / sBgWidth[1], 1.0f / sBgHeight[1]);
    /* The texture is bottom-up (GL convention). */
    Overlay_Quad(x, y, x + dstWidth, y + dstHeight, 0.0f, 1.0f, 1.0f, 0.0f, tint);
#endif
}

/* ------------------------------------------------------------------------ */

void OotPcOverlay_Begin(int windowWidth, int windowHeight) {
    sWindowWidth = windowWidth;
    sWindowHeight = windowHeight;
#ifdef TARGET_VITA
    Overlay_Init();
    Gxm_BeginOverlay();
#else
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, windowWidth, windowHeight);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!Overlay_Init()) {
        return;
    }
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(sProgram);
    glBindVertexArray(sVao);
    glBindBuffer(GL_ARRAY_BUFFER, sVbo);
    glActiveTexture(GL_TEXTURE0);
    glUniform1i(uTex, 0);
    glUniform2f(uScreen, (float)windowWidth, (float)windowHeight);
#endif
    sVertexCount = 0;
    sBatchMode = -1;
}

void OotPcOverlay_DrawRect(float x, float y, float width, float height, uint32_t color) {
    if (!sInitialized || width <= 0.0f || height <= 0.0f) {
        return;
    }
    Overlay_SetBatch(OVERLAY_MODE_SOLID, 0);
    Overlay_Quad(x, y, x + width, y + height, 0.0f, 0.0f, 0.0f, 0.0f, color);
}

float OotPcOverlay_MeasureText(const char* text, float pixelSize) {
    OverlayAtlas* atlas;
    float width = 0.0f;

    if (!sInitialized || text == NULL) {
        return 0.0f;
    }
    atlas = Overlay_GetAtlas(pixelSize);
    for (; *text != '\0'; text++) {
        unsigned char c = (unsigned char)*text;

        if (c >= OVERLAY_FIRST_GLYPH && c <= OVERLAY_LAST_GLYPH) {
            width += atlas->glyphs[c - OVERLAY_FIRST_GLYPH].advance;
        }
    }
    return width;
}

void OotPcOverlay_DrawText(float x, float y, const char* text, float pixelSize, uint32_t color, int align) {
    OverlayAtlas* atlas;
    float penX;
    float baseline;

    if (!sInitialized || text == NULL) {
        return;
    }
    atlas = Overlay_GetAtlas(pixelSize);
    penX = x;
    if (align != OOT_PC_OVERLAY_ALIGN_LEFT) {
        float width = OotPcOverlay_MeasureText(text, pixelSize);

        penX -= (align == OOT_PC_OVERLAY_ALIGN_CENTER) ? width * 0.5f : width;
    }
    /* Whole pixels keep the GDI-hinted glyphs crisp. */
    penX = (float)(int)(penX + 0.5f);
    baseline = (float)(int)(y + 0.5f);
    Overlay_SetBatch(OVERLAY_MODE_GLYPH, atlas->texture);
    for (; *text != '\0'; text++) {
        unsigned char c = (unsigned char)*text;
        const OverlayGlyph* glyph;

        if (c < OVERLAY_FIRST_GLYPH || c > OVERLAY_LAST_GLYPH) {
            continue;
        }
        glyph = &atlas->glyphs[c - OVERLAY_FIRST_GLYPH];
        if (glyph->width > 0) {
            float left = penX + glyph->originX;
            float top = baseline - glyph->originY;

            Overlay_Quad(left, top, left + glyph->width, top + glyph->height, glyph->u0, glyph->v0, glyph->u1,
                         glyph->v1, color);
        }
        penX += glyph->advance;
    }
}

void OotPcOverlay_End(void) {
    if (sInitialized) {
        Overlay_Flush();
    }
#ifndef TARGET_VITA
    glDisable(GL_BLEND);
#endif
}
