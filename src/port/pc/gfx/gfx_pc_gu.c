/*
 * GE emulation over OpenGL 3.3 core for the PC port. See gfx_pc_gu.h.
 *
 * Coordinates follow the GE: the screen is y-down in pixels of the render
 * target, the viewport maps NDC as  screen = center + scale * ndc - offset,
 * and depth is a 0..65535 value (ZSCALE * z/w + ZCENTER) compared with the
 * GE depth function. GL receives those screen positions converted back to
 * clip space, so perspective-correct interpolation and depth match the GE.
 */
#include "gfx_pc_gu.h"
#ifdef TARGET_VITA
#include "port/vita/render_queue.h"
#endif
#include "gfx_pc_gl_loader.h"

#include <SDL2/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct PcGuVertex {
    /* Match Fast3D's psp_fast_t so ordinary triangles can be uploaded directly. */
    float u, v;
    uint8_t color[4];
    float nx, ny, nz;
    float x, y, z;
} PcGuVertex;
_Static_assert(sizeof(PcGuVertex) == 36 && offsetof(PcGuVertex, color) == 8 &&
               offsetof(PcGuVertex, nx) == 12 && offsetof(PcGuVertex, x) == 24, "Fast3D vertex layout");

#ifdef TARGET_VITA
/* Keep the draw's first vertex within the GXM 16-bit index range. */
#define PC_GU_VBO_VERTICES 65535
#else
#define PC_GU_VBO_VERTICES (256 * 1024)
#endif
#define PC_GU_SCRATCH_VERTICES (64 * 1024)
#define PC_GU_LIST_MEMORY_BYTES (16 * 1024 * 1024)

typedef struct PcGuLight {
    int type;
    int components;
    float position[3];
    float diffuse[4];
    float ambient[4];
} PcGuLight;

typedef struct PcGuState {
    bool enabled[GU_MAX_STATUS];
    float model[16];
    float view[16];
    float projection[16];
    float viewportScale[2];
    float viewportCenter[2];
    float zScale;
    float zCenter;
    float offset[2];
    int scissor[4]; /* x0, y0, x1, y1 (exclusive), y-down */
    int depthFunc;
    bool depthWriteMasked;
    unsigned int pixelMask;
    int blendOp, blendSrc, blendDst;
    unsigned int blendSrcFix, blendDstFix;
    int alphaFunc, alphaRef, alphaMask;
    int frontFace;
    int texFunc, texComponents;
    unsigned int texEnvColor;
    int texMin, texMag;
    int texWrapU, texWrapV;
    float texScale[2];
    float texOffset[2];
    unsigned int texture;
    int textureWidth, textureHeight;
    unsigned int clearColor;
    unsigned int clearDepth;
    unsigned int ambient;
    unsigned int materialEmissive, materialAmbient, materialDiffuse;
    int colorMaterial;
    PcGuLight lights[4];
} PcGuState;

static PcGuState sState;
static int sTargetWidth;
static int sTargetHeight;
static GLuint sFramebuffer;
static GLuint sColorTexture;
static GLuint sDepthRenderbuffer;
static GLuint sVao;
static GLuint sVbo;
static size_t sVboCursor;
static PcGuVertex* sScratch;
static uint8_t* sListMemory;
static size_t sListMemoryCursor;
/* Changing a texture or projection does not change the light vectors. */
static bool sLightingDirty = true;
static bool sUniformsDirty = true;
#ifdef TARGET_VITA
static int sAppliedScissor = -1;
static int sAppliedBounds[4];
#endif

/* Uniform locations are local to a linked program. */
typedef struct PcGuProgram {
    GLuint id;
    GLint uThrough, uModel, uView, uProj, uViewport, uZ, uOffset, uTarget, uTexTransform;
    GLint uLighting, uAmbient, uMatEmissive, uMatAmbient, uMatDiffuse, uColorMaterial;
    GLint uLightEnabled, uLightDir, uLightDiffuse, uLightAmbient;
    GLint uTexEnabled, uTex, uTfx, uTcc, uEnvColor;
#ifdef TARGET_VITA
    GLint uAlphaCutoff;
    /* Uniform values persist on the linked program across shader switches. */
    bool valid, through, textured, lighting;
    int width, height, tcc, tfx, cutoff;
    unsigned int envColor;
    float model[16], projection[16], viewport[4], texTransform[4], offset[2], z[2];
#else
    GLint uAlphaTest, uAlphaFunc, uAlphaRef, uAlphaMask;
#endif
} PcGuProgram;

static PcGuProgram sGeneral;
static PcGuProgram* sActive = &sGeneral;
#ifdef TARGET_VITA
static PcGuProgram sModulate;
#endif

/* Last GL state applied, to avoid redundant calls. */
static GLuint sAppliedTexture = ~0U;
static int sAppliedTexMin = -1, sAppliedTexMag = -1, sAppliedWrapU = -1, sAppliedWrapV = -1;

#ifdef TARGET_VITA
#include "port/vita/game_shaders.h"
#else
static const char* sVertexShader =
    "#version 330 core\n"
    "layout(location = 0) in vec3 aPos;\n"
    "layout(location = 1) in vec2 aUv;\n"
    "layout(location = 2) in vec4 aColor;\n"
    "layout(location = 3) in vec3 aNormal;\n"
    "uniform int uThrough;\n"
    "uniform mat4 uModel, uView, uProj;\n"
    "uniform vec4 uViewport;\n" /* xscale, yscale, xcenter, ycenter */
    "uniform vec2 uZ;\n"        /* zscale, zcenter */
    "uniform vec2 uOffset;\n"
    "uniform vec2 uTarget;\n"
    "uniform vec4 uTexTransform;\n"
    "uniform int uLighting;\n"
    "uniform vec4 uAmbient, uMatEmissive, uMatAmbient, uMatDiffuse;\n"
    "uniform int uColorMaterial;\n"
    "uniform int uLightEnabled[4];\n"
    "uniform vec3 uLightDir[4];\n"
    "uniform vec4 uLightDiffuse[4];\n"
    "uniform vec4 uLightAmbient[4];\n"
    "out vec4 vColor;\n"
    "out vec2 vUv;\n"
    "void main() {\n"
    "    vec3 screen;\n"
    "    float w = 1.0;\n"
    "    if (uThrough != 0) {\n"
    "        screen = aPos;\n"
    "        vUv = aUv;\n"
    "        vColor = aColor;\n"
    "    } else {\n"
    "        vec4 clip = uProj * (uView * (uModel * vec4(aPos, 1.0)));\n"
    "        w = clip.w;\n"
    "        vec3 ndc = clip.xyz / clip.w;\n"
    "        screen.x = uViewport.z + uViewport.x * ndc.x - uOffset.x;\n"
    "        screen.y = uViewport.w + uViewport.y * ndc.y - uOffset.y;\n"
    "        screen.z = uZ.y + uZ.x * ndc.z;\n"
    "        vUv = aUv * uTexTransform.xy + uTexTransform.zw;\n"
    "        if (uLighting != 0) {\n"
    "            vec4 matA = (uColorMaterial & 1) != 0 ? aColor : uMatAmbient;\n"
    "            vec4 matD = (uColorMaterial & 2) != 0 ? aColor : uMatDiffuse;\n"
    "            vec3 n = mat3(uModel) * aNormal;\n"
    "            float nn = dot(n, n);\n"
    "            n = nn > 0.0 ? n * inversesqrt(nn) : vec3(0.0);\n"
    "            vec3 c = uMatEmissive.rgb + uAmbient.rgb * matA.rgb;\n"
    "            for (int i = 0; i < 4; i++) {\n"
    "                if (uLightEnabled[i] != 0) {\n"
    "                    vec3 l = normalize(uLightDir[i]);\n"
    "                    c += uLightAmbient[i].rgb * matA.rgb +\n"
    "                         uLightDiffuse[i].rgb * matD.rgb * max(dot(n, l), 0.0);\n"
    "                }\n"
    "            }\n"
    "            vColor = clamp(vec4(c, uAmbient.a * matA.a), 0.0, 1.0);\n"
    "        } else {\n"
    "            vColor = aColor;\n"
    "        }\n"
    "    }\n"
    "    vec2 p = vec2(screen.x / uTarget.x * 2.0 - 1.0, 1.0 - screen.y / uTarget.y * 2.0);\n"
    "    float z = clamp(screen.z, 0.0, 65535.0) / 65535.0 * 2.0 - 1.0;\n"
    "    gl_Position = vec4(p * w, z * w, w);\n"
    "}\n";

static const char* sFragmentShader =
    "#version 330 core\n"
    "in vec4 vColor;\n"
    "in vec2 vUv;\n"
    "uniform int uTexEnabled;\n"
    "uniform sampler2D uTex;\n"
    "uniform int uTfx, uTcc;\n"
    "uniform vec4 uEnvColor;\n"
    "uniform int uAlphaTest, uAlphaFunc, uAlphaRef, uAlphaMask;\n"
    "out vec4 fragColor;\n"
    "void main() {\n"
    "    vec4 v = vColor;\n"
    "    vec4 c = v;\n"
    "    if (uTexEnabled != 0) {\n"
    "        vec4 t = texture(uTex, vUv);\n"
    "        bool rgba = uTcc != 0;\n"
    "        if (uTfx == 0) {\n"        /* MODULATE */
    "            c = vec4(v.rgb * t.rgb, rgba ? v.a * t.a : v.a);\n"
    "        } else if (uTfx == 1) {\n" /* DECAL */
    "            c = vec4(rgba ? mix(v.rgb, t.rgb, t.a) : t.rgb, v.a);\n"
    "        } else if (uTfx == 2) {\n" /* BLEND */
    "            c = vec4(mix(v.rgb, uEnvColor.rgb, t.rgb), rgba ? v.a * t.a : v.a);\n"
    "        } else if (uTfx == 3) {\n" /* REPLACE */
    "            c = vec4(t.rgb, rgba ? t.a : v.a);\n"
    "        } else {\n"                /* ADD */
    "            c = vec4(v.rgb + t.rgb, rgba ? v.a * t.a : v.a);\n"
    "        }\n"
    "        c = clamp(c, 0.0, 1.0);\n"
    "    }\n"
    "    if (uAlphaTest != 0) {\n"
    "        int a = int(c.a * 255.0 + 0.5) & uAlphaMask;\n"
    "        int r = uAlphaRef & uAlphaMask;\n"
    "        bool pass;\n"
    "        if (uAlphaFunc == 0) pass = false;\n"
    "        else if (uAlphaFunc == 1) pass = true;\n"
    "        else if (uAlphaFunc == 2) pass = a == r;\n"
    "        else if (uAlphaFunc == 3) pass = a != r;\n"
    "        else if (uAlphaFunc == 4) pass = a < r;\n"
    "        else if (uAlphaFunc == 5) pass = a <= r;\n"
    "        else if (uAlphaFunc == 6) pass = a > r;\n"
    "        else pass = a >= r;\n"
    "        if (!pass) discard;\n"
    "    }\n"
    "    fragColor = c;\n"
    "}\n";

#endif

static void PcGu_ColorToFloats(unsigned int color, float out[4]) {
    out[0] = (float)(color & 0xFF) / 255.0f;
    out[1] = (float)((color >> 8) & 0xFF) / 255.0f;
    out[2] = (float)((color >> 16) & 0xFF) / 255.0f;
    out[3] = (float)((color >> 24) & 0xFF) / 255.0f;
}

static void PcGu_Identity(float m[16]) {
    memset(m, 0, sizeof(float) * 16);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static GLuint PcGu_CompileShader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    GLint ok = 0;

#ifdef TARGET_VITA
    if (shader == 0) {
        return 0;
    }
    vglCgShaderSource(shader, 1, &source, NULL);
#else
    glShaderSource(shader, 1, &source, NULL);
#endif
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = { 0 };

        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        fprintf(stderr, "oot-pc shader compile failed:\n%s\n", log);
        return 0;
    }
    return shader;
}

static bool PcGu_CreateProgram(PcGuProgram* program, const char* fragmentShader) {
    GLuint vs = PcGu_CompileShader(GL_VERTEX_SHADER, sVertexShader);
    GLuint fs = PcGu_CompileShader(GL_FRAGMENT_SHADER, fragmentShader);
    GLint ok = 0;

    if (vs == 0 || fs == 0) {
        return false;
    }
    program->id = glCreateProgram();
    if (!program->id) {
        return false;
    }
    glAttachShader(program->id, vs);
    glAttachShader(program->id, fs);
#ifdef TARGET_VITA
    glBindAttribLocation(program->id, 0, "aPos");
    glBindAttribLocation(program->id, 1, "aUv");
    glBindAttribLocation(program->id, 2, "aColor");
    glBindAttribLocation(program->id, 3, "aNormal");
#endif
    glLinkProgram(program->id);
    glGetProgramiv(program->id, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048] = { 0 };

        glGetProgramInfoLog(program->id, sizeof(log), NULL, log);
        fprintf(stderr, "oot-pc shader link failed:\n%s\n", log);
        return false;
    }
    glUseProgram(program->id);

#define LOC(var) program->var = glGetUniformLocation(program->id, #var)
    LOC(uThrough);
    LOC(uModel);
#ifndef TARGET_VITA
    LOC(uView);
#endif
    LOC(uProj);
    LOC(uViewport);
    LOC(uZ);
    LOC(uOffset);
    LOC(uTarget);
    LOC(uTexTransform);
    LOC(uLighting);
    LOC(uAmbient);
    LOC(uMatEmissive);
    LOC(uMatAmbient);
    LOC(uMatDiffuse);
    LOC(uColorMaterial);
    LOC(uLightEnabled);
    LOC(uLightDir);
    LOC(uLightDiffuse);
    LOC(uLightAmbient);
    LOC(uTexEnabled);
    LOC(uTex);
    LOC(uTcc);
#ifdef TARGET_VITA
    if (program == &sGeneral) {
        LOC(uTfx);
        LOC(uEnvColor);
        LOC(uAlphaCutoff);
    }
#else
    LOC(uTfx);
    LOC(uEnvColor);
    LOC(uAlphaTest);
    LOC(uAlphaFunc);
    LOC(uAlphaRef);
    LOC(uAlphaMask);
#endif
#undef LOC
    glUniform1i(program->uTex, 0);
    return true;
}

static void PcGu_ResetState(void) {
    sLightingDirty = true;
    memset(&sState, 0, sizeof(sState));
    PcGu_Identity(sState.model);
    PcGu_Identity(sState.view);
    PcGu_Identity(sState.projection);
    sState.zScale = 65535.0f;
    sState.depthFunc = GU_GEQUAL;
    sState.blendOp = GU_ADD;
    sState.blendSrc = GU_SRC_ALPHA;
    sState.blendDst = GU_ONE_MINUS_SRC_ALPHA;
    sState.alphaFunc = GU_ALWAYS;
    sState.alphaMask = 0xFF;
    sState.frontFace = GU_CCW;
    sState.texEnvColor = 0xFFFFFFFFU;
    sState.texScale[0] = sState.texScale[1] = 1.0f;
    sState.texWrapU = sState.texWrapV = GU_REPEAT;
    sState.materialAmbient = sState.materialDiffuse = 0xFFFFFFFFU;
    sState.ambient = 0xFF000000U;
    sState.scissor[2] = sTargetWidth;
    sState.scissor[3] = sTargetHeight;
    sUniformsDirty = true;
}

static void PcGu_CreateTarget(int width, int height) {
    if (sFramebuffer == 0) {
        glGenFramebuffers(1, &sFramebuffer);
        glGenTextures(1, &sColorTexture);
        glGenRenderbuffers(1, &sDepthRenderbuffer);
    }
    glBindTexture(GL_TEXTURE_2D, sColorTexture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindRenderbuffer(GL_RENDERBUFFER, sDepthRenderbuffer);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
    glBindFramebuffer(GL_FRAMEBUFFER, sFramebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sColorTexture, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, sDepthRenderbuffer);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "oot-pc render target %dx%d is incomplete\n", width, height);
    }
    sTargetWidth = width;
    sTargetHeight = height;
    PcGu_InvalidateTextureBinding();
    sUniformsDirty = true;
}

bool PcGu_Init(void) {
    if (!PcGl_Load() || !PcGu_CreateProgram(&sGeneral, sFragmentShader)) {
        return false;
    }
#ifdef TARGET_VITA
    /* An optional shader failure must leave the original path usable. */
    if (!PcGu_CreateProgram(&sModulate, sModulateShader)) {
        sModulate.id = 0;
    }
    sActive = &sGeneral;
    sGeneral.valid = sModulate.valid = false;
    glUseProgram(sGeneral.id);
#endif
    sScratch = malloc(sizeof(PcGuVertex) * PC_GU_SCRATCH_VERTICES);
    sListMemory = malloc(PC_GU_LIST_MEMORY_BYTES);
    if (sScratch == NULL || sListMemory == NULL) {
        return false;
    }

    glGenVertexArrays(1, &sVao);
    glBindVertexArray(sVao);
    glGenBuffers(1, &sVbo);
    glBindBuffer(GL_ARRAY_BUFFER, sVbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(PcGuVertex) * PC_GU_VBO_VERTICES, NULL, GL_STREAM_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(PcGuVertex), (void*)offsetof(PcGuVertex, x));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(PcGuVertex), (void*)offsetof(PcGuVertex, u));
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(PcGuVertex), (void*)offsetof(PcGuVertex, color));
    glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, sizeof(PcGuVertex), (void*)offsetof(PcGuVertex, nx));
    for (GLuint i = 0; i < 4; i++) {
        glEnableVertexAttribArray(i);
    }

    if (sTargetWidth == 0) {
        sTargetWidth = 960;
        sTargetHeight = 720;
    }
    PcGu_CreateTarget(sTargetWidth, sTargetHeight);
    PcGu_ResetState();
#ifndef TARGET_VITA
    glEnable(GL_DEPTH_CLAMP);
#endif
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    return true;
}

void PcGu_SetRenderSize(int width, int height) {
    if (width <= 0 || height <= 0) {
        return;
    }
    if (sFramebuffer == 0) {
        sTargetWidth = width;
        sTargetHeight = height;
        return;
    }
    if (width != sTargetWidth || height != sTargetHeight) {
        PcGu_CreateTarget(width, height);
    }
}

unsigned int PcGu_GetFramebuffer(void) {
    return sFramebuffer;
}

void PcGu_RestoreState(void) {
#ifdef TARGET_VITA
    sAppliedScissor = -1;
#endif
    glBindFramebuffer(GL_FRAMEBUFFER, sFramebuffer);
    glViewport(0, 0, sTargetWidth, sTargetHeight);
    glUseProgram(sActive->id);
    glBindVertexArray(sVao);
    glBindBuffer(GL_ARRAY_BUFFER, sVbo);
    glActiveTexture(GL_TEXTURE0);
    PcGu_InvalidateTextureBinding();
    sUniformsDirty = true;
}

void PcGu_GetRenderSize(int* width, int* height) {
    *width = sTargetWidth;
    *height = sTargetHeight;
}

void PcGu_BeginFrame(void) {
#ifdef TARGET_VITA
    sAppliedScissor = -1;
#endif
    glBindFramebuffer(GL_FRAMEBUFFER, sFramebuffer);
    glViewport(0, 0, sTargetWidth, sTargetHeight);
    glUseProgram(sActive->id);
    glBindVertexArray(sVao);
    glBindBuffer(GL_ARRAY_BUFFER, sVbo);
    glActiveTexture(GL_TEXTURE0);
    sListMemoryCursor = 0;
    PcGu_InvalidateTextureBinding();
    sUniformsDirty = true;
}

void PcGu_PresentToWindow(int windowWidth, int windowHeight, bool linearFilter) {
    int dstWidth = windowWidth;
    int dstHeight = windowHeight;
    int dstX;
    int dstY;

    /* Keep the render target's aspect ratio and center it. */
    if ((int64_t)windowWidth * sTargetHeight > (int64_t)windowHeight * sTargetWidth) {
        dstWidth = (int)((int64_t)windowHeight * sTargetWidth / sTargetHeight);
    } else {
        dstHeight = (int)((int64_t)windowWidth * sTargetHeight / sTargetWidth);
    }
    dstX = (windowWidth - dstWidth) / 2;
    dstY = (windowHeight - dstHeight) / 2;

    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glViewport(0, 0, windowWidth, windowHeight);
    /* A full-target copy replaces every pixel, including the game's bars. */
    if (dstWidth != windowWidth || dstHeight != windowHeight) {
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, sFramebuffer);
#ifdef TARGET_VITA
    /* vitaGL's offscreen and display viewports have opposite Y directions.
     * Both start at the left edge, including for text and HUD sprites. */
    bool scaled = dstWidth != sTargetWidth || dstHeight != sTargetHeight;
    glBlitFramebuffer(0, sTargetHeight, sTargetWidth, 0, dstX, dstY, dstX + dstWidth, dstY + dstHeight,
                      GL_COLOR_BUFFER_BIT, scaled && linearFilter ? GL_LINEAR : GL_NEAREST);
#else
    glBlitFramebuffer(0, 0, sTargetWidth, sTargetHeight, dstX, dstY, dstX + dstWidth, dstY + dstHeight,
                      GL_COLOR_BUFFER_BIT, linearFilter ? GL_LINEAR : GL_NEAREST);
#endif
#if defined(__APPLE__) || defined(TARGET_VITA)
    /* Keep the Cocoa drawable bound through SDL_GL_SwapWindow. */
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
#else
    glBindFramebuffer(GL_FRAMEBUFFER, sFramebuffer);
#endif
}

#ifdef TARGET_VITA
/* Keep the frozen frame on the GPU. Reading each scanline separately
 * forces vitaGL to synchronize repeatedly when the pause menu opens. */
bool PcGu_CopyPauseBackground(bool capture) {
    static GLuint texture;
    static GLuint framebuffer;
    static int width;
    static int height;

    if (width != sTargetWidth || height != sTargetHeight) {
        if (!capture) {
            return false;
        }
        if (!texture) {
            glGenTextures(1, &texture);
        }
        if (!framebuffer) {
            glGenFramebuffers(1, &framebuffer);
        }
        if (!texture || !framebuffer) {
            return false;
        }
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, sTargetWidth, sTargetHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindTexture(GL_TEXTURE_2D, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            width = height = 0;
            PcGu_RestoreState();
            return false;
        }
        width = sTargetWidth;
        height = sTargetHeight;
    }
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, capture ? framebuffer : sFramebuffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, capture ? sFramebuffer : framebuffer);
    glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    PcGu_RestoreState();
    return true;
}
#endif

void PcGu_ReadColor(uint32_t* rgba, int stride) {
    glBindFramebuffer(GL_READ_FRAMEBUFFER, sFramebuffer);
    for (int y = 0; y < sTargetHeight; y++) {
        glReadPixels(0, sTargetHeight - 1 - y, sTargetWidth, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                     rgba + (size_t)y * stride);
    }
}

void PcGu_WriteColor(const uint32_t* rgba, int stride) {
    glBindTexture(GL_TEXTURE_2D, sColorTexture);
    for (int y = 0; y < sTargetHeight; y++) {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, sTargetHeight - 1 - y, sTargetWidth, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                        rgba + (size_t)y * stride);
    }
    PcGu_InvalidateTextureBinding();
}

bool PcGu_ReadDepth(int x, int y, uint16_t* depth) {
    float value = 0.0f;

    if (x < 0 || y < 0 || x >= sTargetWidth || y >= sTargetHeight) {
        return false;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, sFramebuffer);
    glReadPixels(x, sTargetHeight - 1 - y, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &value);
    *depth = (uint16_t)(value * 65535.0f + 0.5f);
    return true;
}

void PcGu_InvalidateTextureBinding(void) {
    sAppliedTexture = ~0U;
}

void PcGu_BindTexture(unsigned int glTexture, int width, int height) {
    sState.texture = glTexture;
    sState.textureWidth = width;
    sState.textureHeight = height;
}

/* ------------------------------------------------------------------------ */
/* State */

static void PcGu_SetEnabled(int state, bool enabled) {
    if (state < 0 || state >= GU_MAX_STATUS || sState.enabled[state] == enabled) {
        return;
    }
    sState.enabled[state] = enabled;
    if (state >= GU_LIGHT0 && state <= GU_LIGHT3) {
        sLightingDirty = sUniformsDirty = true;
    } else if (state == GU_LIGHTING || state == GU_ALPHA_TEST) {
        sUniformsDirty = true;
    }
    /* Texture enable is sent per draw. Other toggles are fixed GL state. */
}

void sceGuEnable(int state) {
    PcGu_SetEnabled(state, true);
}

void sceGuDisable(int state) {
    PcGu_SetEnabled(state, false);
}

void sceGuSetMatrix(int type, const ScePspFMatrix4* matrix) {
    float* dst;

    switch (type) {
        case GU_PROJECTION:
            dst = sState.projection;
            break;
        case GU_VIEW:
            dst = sState.view;
            break;
        case GU_MODEL:
            dst = sState.model;
            break;
        default:
            return;
    }
    memcpy(dst, matrix, sizeof(float) * 16);
    if (type != GU_PROJECTION) {
        /* The GE holds world and view matrices as 4x3. */
        dst[3] = dst[7] = dst[11] = 0.0f;
        dst[15] = 1.0f;
    }
    sUniformsDirty = true;
}

void* sceGuGetMemory(int size) {
    size_t aligned = ((size_t)size + 15) & ~(size_t)15;
    void* result;

    if (sListMemoryCursor + aligned > PC_GU_LIST_MEMORY_BYTES) {
        /* Draws consume their memory immediately, so reuse is safe. */
        sListMemoryCursor = 0;
    }
    result = sListMemory + sListMemoryCursor;
    sListMemoryCursor += aligned;
    return result;
}

void sceGuDepthMask(int mask) {
    sState.depthWriteMasked = mask != 0;
}

void sceGuDepthFunc(int function) {
    sState.depthFunc = function;
}

void sceGuDepthRange(int zNear, int zFar) {
    unsigned int max = (unsigned int)zNear + (unsigned int)zFar;
    int val = (int)((max >> 31) + max);
    float z = (float)(val >> 1);

    sState.zScale = z - (float)zNear;
    sState.zCenter = z;
    sUniformsDirty = true;
}

void sceGuClearColor(unsigned int color) {
    sState.clearColor = color;
}

void sceGuClearDepth(unsigned int depth) {
    sState.clearDepth = depth;
}

void sceGuClearStencil(unsigned int stencil) {
    (void)stencil;
}

void sceGuPixelMask(unsigned int mask) {
    sState.pixelMask = mask;
}

void sceGuScissor(int x, int y, int w, int h) {
    sState.scissor[0] = x;
    sState.scissor[1] = y;
    sState.scissor[2] = w;
    sState.scissor[3] = h;
}

void sceGuViewport(int cx, int cy, int width, int height) {
    sState.viewportScale[0] = (float)(width >> 1);
    sState.viewportScale[1] = (float)((-height) >> 1);
    sState.viewportCenter[0] = (float)cx;
    sState.viewportCenter[1] = (float)cy;
    sUniformsDirty = true;
}

void sceGuOffset(unsigned int x, unsigned int y) {
    sState.offset[0] = (float)x;
    sState.offset[1] = (float)y;
    sUniformsDirty = true;
}

void sceGuBlendFunc(int op, int src, int dest, unsigned int srcfix, unsigned int destfix) {
    sState.blendOp = op;
    sState.blendSrc = src;
    sState.blendDst = dest;
    sState.blendSrcFix = srcfix;
    sState.blendDstFix = destfix;
}

void sceGuAlphaFunc(int func, int value, int mask) {
    if (sState.alphaFunc == func && sState.alphaRef == value && sState.alphaMask == mask) {
        return;
    }
    sState.alphaFunc = func;
    sState.alphaRef = value;
    sState.alphaMask = mask;
    sUniformsDirty = true;
}

void sceGuStencilFunc(int func, int ref, int mask) {
    (void)func;
    (void)ref;
    (void)mask;
}

void sceGuStencilOp(int fail, int zfail, int zpass) {
    (void)fail;
    (void)zfail;
    (void)zpass;
}

void sceGuFrontFace(int order) {
    sState.frontFace = order;
}

void sceGuShadeModel(int mode) {
    (void)mode;
}

void sceGuTexFunc(int tfx, int tcc) {
    if (sState.texFunc == tfx && sState.texComponents == tcc) {
        return;
    }
    sState.texFunc = tfx;
    sState.texComponents = tcc;
    sUniformsDirty = true;
}

void sceGuTexEnvColor(unsigned int color) {
    if (sState.texEnvColor == color) {
        return;
    }
    sState.texEnvColor = color;
    sUniformsDirty = true;
}

void sceGuTexFilter(int min, int mag) {
    sState.texMin = min;
    sState.texMag = mag;
}

void sceGuTexWrap(int u, int v) {
    sState.texWrapU = u;
    sState.texWrapV = v;
}

void sceGuTexOffset(float u, float v) {
    if (sState.texOffset[0] == u && sState.texOffset[1] == v) {
        return;
    }
    sState.texOffset[0] = u;
    sState.texOffset[1] = v;
    sUniformsDirty = true;
}

void sceGuTexScale(float u, float v) {
    if (sState.texScale[0] == u && sState.texScale[1] == v) {
        return;
    }
    sState.texScale[0] = u;
    sState.texScale[1] = v;
    sUniformsDirty = true;
}

void sceGuTexFlush(void) {
}

void sceGuTexSync(void) {
}

void sceGuColor(unsigned int color) {
    sState.materialEmissive = color;
    sState.materialAmbient = color;
    sState.materialDiffuse = color;
    sLightingDirty = sUniformsDirty = true;
}

void sceGuFog(float fogNear, float fogFar, unsigned int color) {
    (void)fogNear;
    (void)fogFar;
    (void)color;
}

void sceGuLightMode(int mode) {
    (void)mode;
}

void sceGuLight(int light, int type, int components, const ScePspFVector3* position) {
    if (light < 0 || light >= 4) {
        return;
    }
    sState.lights[light].type = type;
    sState.lights[light].components = components;
    sState.lights[light].position[0] = position->x;
    sState.lights[light].position[1] = position->y;
    sState.lights[light].position[2] = position->z;
#ifdef TARGET_VITA
    /* Normalize once per light change instead of once per lit vertex. */
    float lengthSq = position->x * position->x + position->y * position->y + position->z * position->z;
    if (lengthSq > 0.0f) {
        float invLength = 1.0f / sqrtf(lengthSq);
        for (int axis = 0; axis < 3; axis++) {
            sState.lights[light].position[axis] *= invLength;
        }
    }
#endif
    sLightingDirty = sUniformsDirty = true;
}

void sceGuLightColor(int light, int component, unsigned int color) {
    if (light < 0 || light >= 4) {
        return;
    }
    if (component & GU_AMBIENT) {
        PcGu_ColorToFloats(color, sState.lights[light].ambient);
    }
    if (component & GU_DIFFUSE) {
        PcGu_ColorToFloats(color, sState.lights[light].diffuse);
    }
    sLightingDirty = sUniformsDirty = true;
}

void sceGuColorMaterial(int components) {
    sState.colorMaterial = components;
    sLightingDirty = sUniformsDirty = true;
}

void sceGuModelColor(unsigned int emissive, unsigned int ambient, unsigned int diffuse, unsigned int specular) {
    (void)specular;
    sState.materialEmissive = emissive;
    sState.materialAmbient = ambient;
    sState.materialDiffuse = diffuse;
    sLightingDirty = sUniformsDirty = true;
}

void sceGuAmbient(unsigned int color) {
    sState.ambient = color;
    sLightingDirty = sUniformsDirty = true;
}

void sceGuSendCommandf(int cmd, float argument) {
    switch (cmd) {
        case 0x42:
            sState.viewportScale[0] = argument;
            break;
        case 0x43:
            sState.viewportScale[1] = argument;
            break;
        case 0x44:
            sState.zScale = argument;
            break;
        case 0x45:
            sState.viewportCenter[0] = argument;
            break;
        case 0x46:
            sState.viewportCenter[1] = argument;
            break;
        case 0x47:
            sState.zCenter = argument;
            break;
        default:
            return;
    }
    sUniformsDirty = true;
}

uint64_t sceKernelGetSystemTimeWide(void) {
    return (uint64_t)SDL_GetPerformanceCounter() * 1000000ULL / SDL_GetPerformanceFrequency();
}

/* ------------------------------------------------------------------------ */
/* Drawing */

static GLenum PcGu_GlCompare(int func) {
    switch (func) {
        case GU_NEVER:
            return GL_NEVER;
        case GU_ALWAYS:
            return GL_ALWAYS;
        case GU_EQUAL:
            return GL_EQUAL;
        case GU_NOTEQUAL:
            return GL_NOTEQUAL;
        case GU_LESS:
            return GL_LESS;
        case GU_LEQUAL:
            return GL_LEQUAL;
        case GU_GREATER:
            return GL_GREATER;
        default:
            return GL_GEQUAL;
    }
}

static GLenum PcGu_GlBlendFactor(int factor, bool source, unsigned int fix) {
    switch (factor) {
        case GU_OTHER_COLOR:
            return source ? GL_DST_COLOR : GL_SRC_COLOR;
        case GU_ONE_MINUS_OTHER_COLOR:
            return source ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR;
        case GU_SRC_ALPHA:
            return GL_SRC_ALPHA;
        case GU_ONE_MINUS_SRC_ALPHA:
            return GL_ONE_MINUS_SRC_ALPHA;
        case GU_DST_ALPHA:
            return GL_DST_ALPHA;
        case GU_ONE_MINUS_DST_ALPHA:
            return GL_ONE_MINUS_DST_ALPHA;
        case GU_FIX:
            if ((fix & 0xFFFFFF) == 0xFFFFFF) {
                return GL_ONE;
            }
            if ((fix & 0xFFFFFF) == 0) {
                return GL_ZERO;
            }
#ifdef TARGET_VITA
            return GL_SRC_ALPHA;
#else
            return GL_CONSTANT_COLOR;
#endif
        default:
            return GL_ONE;
    }
}

static void PcGu_ApplyScissor(const PcGuState* s) {
#ifdef TARGET_VITA
    /* vitaGL implements clipping with a mask. Reuse it until the bounds
     * change or the framebuffer is rebound. */
    int enabled = s->enabled[GU_SCISSOR_TEST];
    if (enabled == sAppliedScissor && (!enabled || !memcmp(sAppliedBounds, s->scissor, sizeof(sAppliedBounds)))) {
        return;
    }
    sAppliedScissor = enabled;
    memcpy(sAppliedBounds, s->scissor, sizeof(sAppliedBounds));
#endif
    if (s->enabled[GU_SCISSOR_TEST]) {
        int x0 = s->scissor[0];
        int y0 = s->scissor[1];
        int x1 = s->scissor[2];
        int y1 = s->scissor[3];

        if (x1 < x0) {
            x1 = x0;
        }
        if (y1 < y0) {
            y1 = y0;
        }
        glEnable(GL_SCISSOR_TEST);
        glScissor(x0, sTargetHeight - y1, x1 - x0, y1 - y0);
    } else {
        glDisable(GL_SCISSOR_TEST);
    }
}

static void PcGu_ApplyFixedState(const PcGuState* s, bool through) {
    PcGu_ApplyScissor(s);
    if (s->enabled[GU_DEPTH_TEST]) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(PcGu_GlCompare(s->depthFunc));
    } else {
        /* The GE writes depth only when the test is enabled. */
        glDisable(GL_DEPTH_TEST);
    }
    glDepthMask(s->depthWriteMasked ? GL_FALSE : GL_TRUE);

    {
        const unsigned int m = s->pixelMask;
        glColorMask((m & 0xFF) != 0xFF, ((m >> 8) & 0xFF) != 0xFF, ((m >> 16) & 0xFF) != 0xFF,
                    (m >> 24) != 0xFF);
    }

    if (s->enabled[GU_BLEND]) {
        GLenum src = PcGu_GlBlendFactor(s->blendSrc, true, s->blendSrcFix);
        GLenum dst = PcGu_GlBlendFactor(s->blendDst, false, s->blendDstFix);
        GLenum eq;

#ifndef TARGET_VITA
        if (src == GL_CONSTANT_COLOR || dst == GL_CONSTANT_COLOR) {
            float c[4];
            PcGu_ColorToFloats((src == GL_CONSTANT_COLOR ? s->blendSrcFix : s->blendDstFix) | 0xFF000000U, c);
            glBlendColor(c[0], c[1], c[2], c[3]);
        }
#endif
        switch (s->blendOp) {
            case GU_SUBTRACT:
                eq = GL_FUNC_SUBTRACT;
                break;
            case GU_REVERSE_SUBTRACT:
                eq = GL_FUNC_REVERSE_SUBTRACT;
                break;
            case GU_MIN:
                eq = GL_MIN;
                break;
            case GU_MAX:
                eq = GL_MAX;
                break;
            default:
                eq = GL_FUNC_ADD;
                break;
        }
        glEnable(GL_BLEND);
        glBlendEquation(eq);
        glBlendFuncSeparate(src, dst, GL_ONE, GL_ZERO);
    } else {
        glDisable(GL_BLEND);
    }

    if (!through && s->enabled[GU_CULL_FACE]) {
        /* GE windings are in y-down screen space; GL's window space is y-up. */
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        glFrontFace(s->frontFace == GU_CCW ? GL_CW : GL_CCW);
    } else {
        glDisable(GL_CULL_FACE);
    }

    if (s->enabled[GU_TEXTURE_2D] && s->texture != 0) {
        if (sAppliedTexture != s->texture) {
            glBindTexture(GL_TEXTURE_2D, s->texture);
            sAppliedTexture = s->texture;
            sAppliedTexMin = sAppliedTexMag = sAppliedWrapU = sAppliedWrapV = -1;
        }
        if (sAppliedTexMin != s->texMin || sAppliedTexMag != s->texMag) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, (s->texMin & 1) ? GL_LINEAR : GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, (s->texMag & 1) ? GL_LINEAR : GL_NEAREST);
            sAppliedTexMin = s->texMin;
            sAppliedTexMag = s->texMag;
        }
        if (sAppliedWrapU != s->texWrapU || sAppliedWrapV != s->texWrapV) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
                            s->texWrapU == GU_CLAMP ? GL_CLAMP_TO_EDGE : GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
                            s->texWrapV == GU_CLAMP ? GL_CLAMP_TO_EDGE : GL_REPEAT);
            sAppliedWrapU = s->texWrapU;
            sAppliedWrapV = s->texWrapV;
        }
    }
}

static void PcGu_ApplyLighting(const PcGuState* s) {
    float color[4];

    PcGu_ColorToFloats(s->ambient, color);
    glUniform4fv(sActive->uAmbient, 1, color);
    PcGu_ColorToFloats(s->materialEmissive, color);
    glUniform4fv(sActive->uMatEmissive, 1, color);
    PcGu_ColorToFloats(s->materialAmbient, color);
    glUniform4fv(sActive->uMatAmbient, 1, color);
    PcGu_ColorToFloats(s->materialDiffuse, color);
    glUniform4fv(sActive->uMatDiffuse, 1, color);
    glUniform1i(sActive->uColorMaterial, s->colorMaterial);
    {
        GLint enabled[4];
        float dirs[12];
        float diffuse[16];
        float ambient[16];

        for (int i = 0; i < 4; i++) {
            const PcGuLight* light = &s->lights[i];

            enabled[i] = s->enabled[GU_LIGHT0 + i] ? 1 : 0;
            memcpy(&dirs[i * 3], light->position, sizeof(light->position));
            memcpy(&diffuse[i * 4], (light->components & GU_DIFFUSE) ? light->diffuse : (const float[4]){ 0 },
                   sizeof(float) * 4);
            memcpy(&ambient[i * 4], (light->components & GU_AMBIENT) ? light->ambient : (const float[4]){ 0 },
                   sizeof(float) * 4);
        }
        glUniform1iv(sActive->uLightEnabled, 4, enabled);
        glUniform3fv(sActive->uLightDir, 4, dirs);
        glUniform4fv(sActive->uLightDiffuse, 4, diffuse);
        glUniform4fv(sActive->uLightAmbient, 4, ambient);
    }
}

#ifdef TARGET_VITA
static inline bool PcGu_UniformChanged(bool valid, float* cached, const float* values, size_t bytes) {
    if (valid && memcmp(cached, values, bytes) == 0) {
        return false;
    }
    memcpy(cached, values, bytes);
    return true;
}

static void PcGu_ApplyVitaUniforms(PcGuProgram* p, const PcGuState* s) {
    const bool valid = p->valid;
    const float viewport[] = { s->viewportScale[0], s->viewportScale[1], s->viewportCenter[0], s->viewportCenter[1] };
    const float texture[] = { s->texScale[0], s->texScale[1], s->texOffset[0], s->texOffset[1] };
    const float z[] = { s->zScale, s->zCenter };

    /* Keep the GE column order explicit across the GLSL/Cg boundary. */
    if (PcGu_UniformChanged(valid, p->model, s->model, sizeof(p->model))) {
        glUniform4fv(p->uModel, 4, p->model);
    }
    if (PcGu_UniformChanged(valid, p->projection, s->projection, sizeof(p->projection))) {
        glUniform4fv(p->uProj, 4, p->projection);
    }
    if (PcGu_UniformChanged(valid, p->z, z, sizeof(z))) {
        glUniform2f(p->uZ, z[0] / 65535.0f, z[1] / 65535.0f);
    }
    if (PcGu_UniformChanged(valid, p->viewport, viewport, sizeof(viewport))) {
        glUniform4f(p->uViewport, viewport[0], viewport[1], viewport[2], viewport[3]);
    }
    if (PcGu_UniformChanged(valid, p->offset, s->offset, sizeof(p->offset))) {
        glUniform2f(p->uOffset, p->offset[0], p->offset[1]);
    }
    if (!valid || p->width != sTargetWidth || p->height != sTargetHeight) {
        p->width = sTargetWidth;
        p->height = sTargetHeight;
        glUniform2f(p->uTarget, (float)p->width, (float)p->height);
    }
    if (PcGu_UniformChanged(valid, p->texTransform, texture, sizeof(texture))) {
        glUniform4f(p->uTexTransform, texture[0], texture[1], texture[2], texture[3]);
    }
    if (!valid || p->lighting != s->enabled[GU_LIGHTING]) {
        p->lighting = s->enabled[GU_LIGHTING];
        glUniform1i(p->uLighting, p->lighting);
    }
    if (!valid || p->tcc != s->texComponents) {
        p->tcc = s->texComponents;
        glUniform1i(p->uTcc, p->tcc);
    }
    if (p == &sGeneral) {
        int cutoff = s->enabled[GU_ALPHA_TEST] ? s->alphaRef : -1;
        if (!valid || p->cutoff != cutoff) {
            p->cutoff = cutoff;
            glUniform1f(p->uAlphaCutoff, cutoff < 0 ? -1.0f : (cutoff + 0.5f) / 255.0f);
        }
        if (!valid || p->tfx != s->texFunc) {
            p->tfx = s->texFunc;
            glUniform1i(p->uTfx, p->tfx);
        }
        if (!valid || p->envColor != s->texEnvColor) {
            float color[4];
            p->envColor = s->texEnvColor;
            PcGu_ColorToFloats(p->envColor, color);
            glUniform4fv(p->uEnvColor, 1, color);
        }
    }
    p->valid = true;
}
#endif

static void PcGu_ApplyUniforms(const PcGuState* s, bool through, bool uniformsDirty, bool lightingDirty) {
    /* The GL thread retains pending light changes across unlit draws. */
    static bool pendingLights = true;
    pendingLights |= lightingDirty;
    const bool textured = s->enabled[GU_TEXTURE_2D] && s->texture != 0;

#ifdef TARGET_VITA
    bool simple = !s->enabled[GU_ALPHA_TEST] && (!textured || s->texFunc == GU_TFX_MODULATE);
    PcGuProgram* next = simple && sModulate.id ? &sModulate : &sGeneral;
    if (next != sActive) {
        sActive = next;
        glUseProgram(next->id);
        uniformsDirty = pendingLights = true;
    }
    if (!sActive->valid || sActive->through != through) {
        sActive->through = through;
        glUniform1i(sActive->uThrough, through);
    }
    if (!sActive->valid || sActive->textured != textured) {
        sActive->textured = textured;
        glUniform1i(sActive->uTexEnabled, textured);
    }
    if (uniformsDirty || !sActive->valid) {
        PcGu_ApplyVitaUniforms(sActive, s);
    }
#else
    float color[4];
    glUniform1i(sActive->uThrough, through ? 1 : 0);
    glUniform1i(sActive->uTexEnabled, textured ? 1 : 0);
    glUniform1i(sActive->uAlphaTest, s->enabled[GU_ALPHA_TEST] ? 1 : 0);
    if (!uniformsDirty) {
        return;
    }
    glUniformMatrix4fv(sActive->uModel, 1, GL_FALSE, s->model);
    glUniformMatrix4fv(sActive->uView, 1, GL_FALSE, s->view);
    glUniformMatrix4fv(sActive->uProj, 1, GL_FALSE, s->projection);
    glUniform2f(sActive->uZ, s->zScale, s->zCenter);
    glUniform4f(sActive->uViewport, s->viewportScale[0], s->viewportScale[1], s->viewportCenter[0], s->viewportCenter[1]);
    glUniform2f(sActive->uOffset, s->offset[0], s->offset[1]);
    glUniform2f(sActive->uTarget, (float)sTargetWidth, (float)sTargetHeight);
    glUniform4f(sActive->uTexTransform, s->texScale[0], s->texScale[1], s->texOffset[0], s->texOffset[1]);

    glUniform1i(sActive->uLighting, s->enabled[GU_LIGHTING] ? 1 : 0);
    glUniform1i(sActive->uTcc, s->texComponents);
    glUniform1i(sActive->uTfx, s->texFunc);
    PcGu_ColorToFloats(s->texEnvColor, color);
    glUniform4fv(sActive->uEnvColor, 1, color);
    glUniform1i(sActive->uAlphaFunc, s->alphaFunc);
    glUniform1i(sActive->uAlphaRef, s->alphaRef);
    glUniform1i(sActive->uAlphaMask, s->alphaMask);
#endif
    if (s->enabled[GU_LIGHTING] && pendingLights) {
        PcGu_ApplyLighting(s);
        pendingLights = false;
    }
}

static size_t PcGu_Align(size_t value, size_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

typedef struct PcGuVertexLayout {
    size_t stride;
    int texOffset, colorOffset, normalOffset, positionOffset;
    int texType, colorType, normalType, positionType;
} PcGuVertexLayout;

static void PcGu_ComputeLayout(int vtype, PcGuVertexLayout* layout) {
    static const uint8_t sizes8_16_32[4] = { 0, 1, 2, 4 };
    size_t offset = 0;
    size_t maxAlign = 1;
    int weightType = (vtype >> 9) & 3;
    int weightCount = ((vtype >> 14) & 7) + 1;

    layout->texType = vtype & 3;
    layout->colorType = (vtype >> 2) & 7;
    layout->normalType = (vtype >> 5) & 3;
    layout->positionType = (vtype >> 7) & 3;
    layout->texOffset = layout->colorOffset = layout->normalOffset = layout->positionOffset = -1;

    if (weightType != 0) {
        size_t size = sizes8_16_32[weightType];
        offset = PcGu_Align(offset, size) + size * weightCount;
        maxAlign = size > maxAlign ? size : maxAlign;
    }
    if (layout->texType != 0) {
        size_t size = sizes8_16_32[layout->texType];
        offset = PcGu_Align(offset, size);
        layout->texOffset = (int)offset;
        offset += size * 2;
        maxAlign = size > maxAlign ? size : maxAlign;
    }
    if (layout->colorType != 0) {
        size_t size = layout->colorType == 7 ? 4 : 2;
        offset = PcGu_Align(offset, size);
        layout->colorOffset = (int)offset;
        offset += size;
        maxAlign = size > maxAlign ? size : maxAlign;
    }
    if (layout->normalType != 0) {
        size_t size = sizes8_16_32[layout->normalType];
        offset = PcGu_Align(offset, size);
        layout->normalOffset = (int)offset;
        offset += size * 3;
        maxAlign = size > maxAlign ? size : maxAlign;
    }
    if (layout->positionType != 0) {
        size_t size = sizes8_16_32[layout->positionType];
        offset = PcGu_Align(offset, size);
        layout->positionOffset = (int)offset;
        offset += size * 3;
        maxAlign = size > maxAlign ? size : maxAlign;
    }
    layout->stride = PcGu_Align(offset, maxAlign);
}

static float PcGu_ReadComponent(const uint8_t* p, int type, int index, bool through, bool isSigned, float scale) {
    switch (type) {
        case 1: {
            int8_t s;
            uint8_t u;
            memcpy(&u, p + index, 1);
            s = (int8_t)u;
            if (through) {
                return isSigned ? (float)s : (float)u;
            }
            return isSigned ? (float)s / 127.0f * scale : (float)u / 128.0f * scale;
        }
        case 2: {
            int16_t s;
            uint16_t u;
            memcpy(&u, p + index * 2, 2);
            s = (int16_t)u;
            if (through) {
                return isSigned ? (float)s : (float)u;
            }
            return isSigned ? (float)s / 32767.0f * scale : (float)u / 32768.0f * scale;
        }
        case 3: {
            float f;
            memcpy(&f, p + index * 4, 4);
            return f;
        }
        default:
            return 0.0f;
    }
}

static void PcGu_ReadColor16(uint16_t c, int type, uint8_t out[4]) {
    switch (type) {
        case 4: /* 5650 */
            out[0] = (uint8_t)(((c & 0x1F) * 255 + 15) / 31);
            out[1] = (uint8_t)((((c >> 5) & 0x3F) * 255 + 31) / 63);
            out[2] = (uint8_t)((((c >> 11) & 0x1F) * 255 + 15) / 31);
            out[3] = 255;
            break;
        case 5: /* 5551 */
            out[0] = (uint8_t)(((c & 0x1F) * 255 + 15) / 31);
            out[1] = (uint8_t)((((c >> 5) & 0x1F) * 255 + 15) / 31);
            out[2] = (uint8_t)((((c >> 10) & 0x1F) * 255 + 15) / 31);
            out[3] = (c & 0x8000) ? 255 : 0;
            break;
        default: /* 4444 */
            out[0] = (uint8_t)((c & 0xF) * 17);
            out[1] = (uint8_t)(((c >> 4) & 0xF) * 17);
            out[2] = (uint8_t)(((c >> 8) & 0xF) * 17);
            out[3] = (uint8_t)(((c >> 12) & 0xF) * 17);
            break;
    }
}

static void PcGu_DecodeVertex(const uint8_t* src, const PcGuVertexLayout* layout, bool through, PcGuVertex* out) {
    if (layout->positionOffset >= 0) {
        const uint8_t* p = src + layout->positionOffset;
        out->x = PcGu_ReadComponent(p, layout->positionType, 0, through, true, 1.0f);
        out->y = PcGu_ReadComponent(p, layout->positionType, 1, through, true, 1.0f);
        out->z = PcGu_ReadComponent(p, layout->positionType, 2, through, false, 1.0f);
    } else {
        out->x = out->y = out->z = 0.0f;
    }
    if (layout->texOffset >= 0) {
        const uint8_t* p = src + layout->texOffset;
        out->u = PcGu_ReadComponent(p, layout->texType, 0, through, false, 1.0f);
        out->v = PcGu_ReadComponent(p, layout->texType, 1, through, false, 1.0f);
        if (through) {
            /* Through-mode texture coordinates are texels. */
            out->u /= (float)(sState.textureWidth > 0 ? sState.textureWidth : 1);
            out->v /= (float)(sState.textureHeight > 0 ? sState.textureHeight : 1);
        }
    } else {
        out->u = out->v = 0.0f;
    }
    if (layout->colorOffset >= 0) {
        if (layout->colorType == 7) {
            memcpy(out->color, src + layout->colorOffset, 4);
        } else {
            uint16_t c;
            memcpy(&c, src + layout->colorOffset, 2);
            PcGu_ReadColor16(c, layout->colorType, out->color);
        }
    } else {
        memset(out->color, 0xFF, 4);
    }
    if (layout->normalOffset >= 0) {
        const uint8_t* p = src + layout->normalOffset;
        out->nx = PcGu_ReadComponent(p, layout->normalType, 0, false, true, 1.0f);
        out->ny = PcGu_ReadComponent(p, layout->normalType, 1, false, true, 1.0f);
        out->nz = PcGu_ReadComponent(p, layout->normalType, 2, false, true, 1.0f);
    } else {
        out->nx = out->ny = out->nz = 0.0f;
    }
}

static void PcGu_Draw(const PcGuState* state, const PcGuVertex* vertices, size_t count, bool through,
                      bool uniformsDirty, bool lightingDirty) {
    if (count == 0) {
        return;
    }
    if (count > PC_GU_VBO_VERTICES) {
        count = PC_GU_VBO_VERTICES - (PC_GU_VBO_VERTICES % 3);
    }
    if (sVboCursor + count > PC_GU_VBO_VERTICES) {
        /* Orphan the buffer so the driver can keep earlier draws in flight. */
        glBufferData(GL_ARRAY_BUFFER, sizeof(PcGuVertex) * PC_GU_VBO_VERTICES, NULL, GL_STREAM_DRAW);
        sVboCursor = 0;
    }
    const size_t offset = sizeof(PcGuVertex) * sVboCursor;
    const size_t bytes = sizeof(PcGuVertex) * count;
#ifdef TARGET_VITA
    /* SubData can clone the whole in-flight buffer on vitaGL. Only map
     * unused vertices. The wrap above orphans storage before reusing it. */
    void* dst = glMapBufferRange(GL_ARRAY_BUFFER, offset, bytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
    if (dst != NULL) {
        memcpy(dst, vertices, bytes);
        glUnmapBuffer(GL_ARRAY_BUFFER);
    } else
#endif
    {
        glBufferSubData(GL_ARRAY_BUFFER, offset, bytes, vertices);
    }
    PcGu_ApplyFixedState(state, through);
    PcGu_ApplyUniforms(state, through, uniformsDirty, lightingDirty);
    glDrawArrays(GL_TRIANGLES, (GLint)sVboCursor, (GLsizei)count);
    sVboCursor += count;
}

#ifdef TARGET_VITA
typedef struct {
    PcGuState state;
    const PcGuVertex* vertices;
    size_t count;
    bool through, uniformsDirty, lightingDirty;
} PcGuDrawJob;

static void PcGu_RunDraw(void* data) {
    const PcGuDrawJob* job = data;
    PcGu_Draw(&job->state, job->vertices, job->count, job->through, job->uniformsDirty, job->lightingDirty);
}

static void PcGu_SetDrawState(PcGuDrawJob* job, size_t count, bool through) {
    job->state = sState;
    job->count = count;
    job->through = through;
    job->uniformsDirty = sUniformsDirty;
    job->lightingDirty = sLightingDirty;
    sUniformsDirty = sLightingDirty = false;
}

/* The queue owns the vertices until the GL thread has consumed this job. */
static PcGuVertex* PcGu_ReserveDraw(size_t count, bool through) {
    PcGuDrawJob* job = OotVitaRender_Reserve(PcGu_RunDraw, sizeof(*job) + count * sizeof(PcGuVertex));
    if (!job) {
        return NULL;
    }
    PcGu_SetDrawState(job, count, through);
    PcGuVertex* vertices = (PcGuVertex*)(job + 1);
    job->vertices = vertices;
    return vertices;
}

static void PcGu_ExpandFog(PcGuVertex* dst, const uint8_t* src, size_t count, bool textured) {
    /* Fast3D fog is [optional UV, RGBA, XYZ]. No normals or integer scaling. */
    for (size_t i = 0; i < count; i++, dst++) {
        if (textured) {
            memcpy(dst, src, 8);
            src += 8;
        } else {
            dst->u = dst->v = 0.0f;
        }
        memcpy(dst->color, src, 4);
        dst->nx = dst->ny = dst->nz = 0.0f;
        memcpy(&dst->x, src + 4, 12);
        src += 16;
    }
}
#endif

static void PcGu_Submit(const PcGuVertex* vertices, size_t count, bool through) {
    if (!count) {
        return;
    }
#ifdef TARGET_VITA
    PcGuVertex* dst = PcGu_ReserveDraw(count, through);
    if (dst) {
        memcpy(dst, vertices, count * sizeof(*vertices));
    } else {
        PcGuDrawJob local;
        PcGu_SetDrawState(&local, count, through);
        local.vertices = vertices;
        OotVitaRender_Call(PcGu_RunDraw, &local);
    }
#else
    PcGu_Draw(&sState, vertices, count, through, sUniformsDirty, sLightingDirty);
    sUniformsDirty = sLightingDirty = false;
#endif
}

void sceGuDrawArray(int prim, int vtype, int count, const void* indices, const void* vertices) {
    PcGuVertexLayout layout;
    const bool through = (vtype & GU_TRANSFORM_2D) != 0;
    const int indexType = (vtype >> 11) & 3;
    const uint8_t* base = vertices;
    size_t outCount = 0;

    if (count <= 0 || vertices == NULL) {
        return;
    }
    if (prim == GU_TRIANGLES && count <= PC_GU_VBO_VERTICES &&
        vtype == (GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_NORMAL_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_3D)) {
        PcGu_Submit(vertices, count, false);
        return;
    }
#ifdef TARGET_VITA
    const int fogFormat = GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D;
    if (prim == GU_TRIANGLES && count <= PC_GU_VBO_VERTICES && count % 3 == 0 &&
        (vtype == fogFormat || vtype == (fogFormat | GU_TEXTURE_32BITF))) {
        PcGuVertex* dst = PcGu_ReserveDraw(count, false);
        PcGu_ExpandFog(dst ? dst : sScratch, base, count, vtype != fogFormat);
        if (!dst) {
            PcGu_Submit(sScratch, count, false);
        }
        return;
    }
#endif
    PcGu_ComputeLayout(vtype, &layout);

#define PC_GU_INDEX(i)                                                                     \
    (indexType == 1   ? ((const uint8_t*)indices)[i]                                      \
     : indexType == 2 ? ((const uint16_t*)indices)[i]                                     \
                      : (size_t)(i))
#define PC_GU_FLUSH_IF_FULL(needed)                    \
    if (outCount + (needed) > PC_GU_SCRATCH_VERTICES) { \
        PcGu_Submit(sScratch, outCount, through);       \
        outCount = 0;                                   \
    }

    switch (prim) {
        case GU_TRIANGLES:
            for (int i = 0; i + 2 < count; i += 3) {
                PC_GU_FLUSH_IF_FULL(3);
                for (int k = 0; k < 3; k++) {
                    PcGu_DecodeVertex(base + PC_GU_INDEX(i + k) * layout.stride, &layout, through,
                                      &sScratch[outCount++]);
                }
            }
            break;
        case GU_TRIANGLE_STRIP:
            for (int i = 0; i + 2 < count; i++) {
                const int a = (i & 1) ? i + 1 : i;
                const int b = (i & 1) ? i : i + 1;

                PC_GU_FLUSH_IF_FULL(3);
                PcGu_DecodeVertex(base + PC_GU_INDEX(a) * layout.stride, &layout, through, &sScratch[outCount++]);
                PcGu_DecodeVertex(base + PC_GU_INDEX(b) * layout.stride, &layout, through, &sScratch[outCount++]);
                PcGu_DecodeVertex(base + PC_GU_INDEX(i + 2) * layout.stride, &layout, through,
                                  &sScratch[outCount++]);
            }
            break;
        case GU_TRIANGLE_FAN:
            for (int i = 1; i + 1 < count; i++) {
                PC_GU_FLUSH_IF_FULL(3);
                PcGu_DecodeVertex(base + PC_GU_INDEX(0) * layout.stride, &layout, through, &sScratch[outCount++]);
                PcGu_DecodeVertex(base + PC_GU_INDEX(i) * layout.stride, &layout, through, &sScratch[outCount++]);
                PcGu_DecodeVertex(base + PC_GU_INDEX(i + 1) * layout.stride, &layout, through,
                                  &sScratch[outCount++]);
            }
            break;
        case GU_SPRITES:
            for (int i = 0; i + 1 < count; i += 2) {
                PcGuVertex a;
                PcGuVertex b;
                PcGuVertex quad[4];

                PcGu_DecodeVertex(base + PC_GU_INDEX(i) * layout.stride, &layout, through, &a);
                PcGu_DecodeVertex(base + PC_GU_INDEX(i + 1) * layout.stride, &layout, through, &b);
                /* Sprites take color and depth from their second vertex. */
                for (int k = 0; k < 4; k++) {
                    quad[k] = b;
                }
                quad[0].x = a.x;
                quad[0].y = a.y;
                quad[0].u = a.u;
                quad[0].v = a.v;
                quad[1].x = b.x;
                quad[1].y = a.y;
                quad[1].u = b.u;
                quad[1].v = a.v;
                quad[2].x = a.x;
                quad[2].y = b.y;
                quad[2].u = a.u;
                quad[2].v = b.v;
                PC_GU_FLUSH_IF_FULL(6);
                sScratch[outCount++] = quad[0];
                sScratch[outCount++] = quad[1];
                sScratch[outCount++] = quad[2];
                sScratch[outCount++] = quad[2];
                sScratch[outCount++] = quad[1];
                sScratch[outCount++] = quad[3];
            }
            break;
        default:
            break;
    }
#undef PC_GU_INDEX
#undef PC_GU_FLUSH_IF_FULL

    PcGu_Submit(sScratch, outCount, through);
}

void sceGuClear(int flags) {
    GLbitfield mask = 0;

    PcGu_ApplyFixedState(&sState, true);
    if (flags & GU_COLOR_BUFFER_BIT) {
        float c[4];

        PcGu_ColorToFloats(sState.clearColor, c);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(c[0], c[1], c[2], c[3]);
        mask |= GL_COLOR_BUFFER_BIT;
    }
    if (flags & GU_DEPTH_BUFFER_BIT) {
        glDepthMask(GL_TRUE);
        glClearDepth((double)sState.clearDepth / 65535.0);
        mask |= GL_DEPTH_BUFFER_BIT;
    }
    if (flags & GU_STENCIL_BUFFER_BIT) {
        mask |= GL_STENCIL_BUFFER_BIT;
    }
    if (mask != 0) {
        glClear(mask);
    }
}
