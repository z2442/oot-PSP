/*
 * PC implementation of the renderer API the shared game code calls
 * (oot_psp_renderer.h): the Fast3D interpreter with the OpenGL backend.
 * Rendering is synchronous on the game thread, which owns the GL context.
 */
#include <SDL2/SDL.h>
#include <stdio.h>

#include "oot_pc_renderer.h"
#include "oot_psp_renderer.h"
#include "gfx_fast3d.h"
#include "gfx_rendering_api.h"
#include "gfx_window_manager_api.h"
#include "gfx_pc_gu.h"
#ifdef TARGET_VITA
#include "port/vita/render_queue.h"
#endif
#include "gfx_pc_gl_loader.h"
#include "oot_pc_platform.h"
#include "oot_pc_video.h"

extern struct GfxRenderingAPI gfx_pc_gl_api;
extern struct GfxWindowManagerAPI gfx_pc_window_api;
extern void gfx_set_task_segments(const uintptr_t* segments);
extern bool gfx_scegu_depth_is_clear(int32_t x, int32_t y);
extern bool gfx_scegu_depth_test(int32_t x, int32_t y, float projectedZ);
extern void gfx_scegu_request_pause_background(void);
extern void gfx_scegu_set_pause_background_active(bool active);

static SDL_Window* sWindow;
static SDL_GLContext sContext;
static bool sGfxInitialized;
static bool sFixedBackground;

bool OotPcRenderer_CreateContext(SDL_Window* window) {
    int width;
    int height;

#ifdef TARGET_VITA
    width = 960;
    height = 544;
    /* vitaGL returns zero when the requested resolution fits the display.
     * A nonzero result indicates a resolution fallback. */
    vglInitExtended(0, width, height, 16 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE);
    /* Preserve depth precision across the surface and equal-depth fog passes. */
    vglSetupRuntimeShaderCompiler(SHARK_OPT_DEFAULT, 0, 0, 0);
#else
#ifndef __APPLE__
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
#endif
    sContext = SDL_GL_CreateContext(window);
    if (sContext == NULL) {
        fprintf(stderr, "oot-pc OpenGL 3.3 context creation failed: %s\n", SDL_GetError());
        return false;
    }
    SDL_GL_MakeCurrent(window, sContext);
    /* Frame pacing belongs to the scheduler; do not also block on vblank. */
    SDL_GL_SetSwapInterval(0);

    SDL_GL_GetDrawableSize(window, &width, &height);
#endif
    PcGu_SetRenderSize(width, height);
    if (!PcGu_Init()) {
        fprintf(stderr, "oot-pc renderer initialization failed\n");
#ifndef TARGET_VITA
        SDL_GL_DeleteContext(sContext);
        sContext = NULL;
#endif
        return false;
    }
#ifndef TARGET_VITA
    printf("oot-pc OpenGL %s (%s)\n", (const char*)glGetString(GL_VERSION), (const char*)glGetString(GL_RENDERER));
#endif
    sWindow = window;
    return true;
}

void OotPcRenderer_DestroyContext(void) {
#ifdef TARGET_VITA
    OotVitaRender_Shutdown();
#endif
    if (sContext != NULL) {
        SDL_GL_DeleteContext(sContext);
        sContext = NULL;
    }
    sWindow = NULL;
}

bool OotPcRenderer_IsActive(void) {
    return sWindow != NULL;
}

/* The largest 4:3 or 16:9 rectangle (video setting) that fits the target. */
void OotPcRenderer_GetViewportSize(uint32_t* width, uint32_t* height) {
    int targetWidth;
    int targetHeight;
    const bool wide = !sFixedBackground && OotPcVideo_GetAspect() != OOT_PC_VIDEO_ASPECT_4_3;
    const uint64_t aspectX = wide ? 16 : 4;
    const uint64_t aspectY = wide ? 9 : 3;
    uint64_t viewportWidth;
    uint64_t viewportHeight;

    PcGu_GetRenderSize(&targetWidth, &targetHeight);
    viewportWidth = (uint64_t)targetHeight * aspectX / aspectY;
    viewportHeight = (uint64_t)targetHeight;
    if (viewportWidth > (uint64_t)targetWidth) {
        viewportWidth = (uint64_t)targetWidth;
        viewportHeight = (uint64_t)targetWidth * aspectY / aspectX;
    }
    *width = (uint32_t)viewportWidth;
    *height = (uint32_t)viewportHeight;
}

/* --dump-frame: save chosen presented frames as BMP files, from the render
 * target (game frames) or the window's back buffer (menu frames). */
static void OotPcRenderer_DumpFrame(uint32_t frame, bool fromWindow) {
    int width;
    int height;
    SDL_Surface* surface;
    char name[64];
    char path[1024];

    if (fromWindow) {
        SDL_GL_GetDrawableSize(sWindow, &width, &height);
    } else {
        PcGu_GetRenderSize(&width, &height);
    }
    surface = SDL_CreateRGBSurfaceWithFormat(0, width, height, 32, SDL_PIXELFORMAT_ABGR8888);
    if (surface == NULL) {
        return;
    }
    if (fromWindow) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
#ifndef TARGET_VITA
        glReadBuffer(GL_BACK);
#endif
        for (int y = 0; y < height; y++) {
            glReadPixels(0, height - 1 - y, width, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                         (uint8_t*)surface->pixels + (size_t)y * surface->pitch);
        }
    } else {
        PcGu_ReadColor(surface->pixels, surface->pitch / 4);
    }
    snprintf(name, sizeof(name), "oot-pc-frame-%05u.bmp", frame);
    if (SDL_SaveBMP(surface, OotPc_ResolvePath(name, path, sizeof(path))) == 0) {
        printf("oot-pc saved %s\n", path);
    }
    SDL_FreeSurface(surface);
}

static uint32_t sPresentedFrames;

static void OotPcRenderer_DumpIfRequested(bool fromWindow) {
    for (uint32_t i = 0; i < gOotPcOptions.dumpFrameCount; i++) {
        if (gOotPcOptions.dumpFrames[i] == sPresentedFrames) {
            OotPcRenderer_DumpFrame(sPresentedFrames, fromWindow);
        }
    }
    sPresentedFrames++;
}

void OotPcRenderer_Present(void) {
    int width;
    int height;

    if (sWindow == NULL) {
        return;
    }
    OotPcRenderer_DumpIfRequested(false);
#ifdef TARGET_VITA
    SDL_GetWindowSize(sWindow, &width, &height);
#else
    SDL_GL_GetDrawableSize(sWindow, &width, &height);
#endif
    PcGu_PresentToWindow(width, height, true);
#ifdef TARGET_VITA
    vglSwapBuffers(GL_FALSE);
#else
    SDL_GL_SwapWindow(sWindow);
#endif
#ifdef __APPLE__
    glBindFramebuffer(GL_FRAMEBUFFER, PcGu_GetFramebuffer());
#endif
}

uint32_t OotPcRenderer_GetPresentedFrames(void) {
    return sPresentedFrames;
}

struct SDL_Window* OotPcRenderer_GetWindow(void) {
    return sWindow;
}

void OotPcRenderer_PresentOverlayFrame(void) {
    if (sWindow == NULL) {
        return;
    }
    OotPcRenderer_DumpIfRequested(true);
#ifdef TARGET_VITA
    vglSwapBuffers(GL_FALSE);
#else
    SDL_GL_SwapWindow(sWindow);
#endif
    PcGu_RestoreState();
}

/* Follow the window size: the render target matches its drawable area. */
static void OotPcRenderer_UpdateSize(void) {
    int width;
    int height;
    uint32_t viewportWidth;
    uint32_t viewportHeight;

#ifdef TARGET_VITA
    SDL_GetWindowSize(sWindow, &width, &height);
#else
    SDL_GL_GetDrawableSize(sWindow, &width, &height);
#endif
    if (width < 64 || height < 48) {
        return;
    }
    PcGu_SetRenderSize(width, height);
    OotPcRenderer_GetViewportSize(&viewportWidth, &viewportHeight);
    gfx_set_dimensions(viewportWidth, viewportHeight);
}

/* ------------------------------------------------------------------------ */
/* oot_psp_renderer.h */

void OotPspRenderer_Init(void) {
    if (sGfxInitialized || sWindow == NULL) {
        return;
    }
    gfx_init(&gfx_pc_window_api, &gfx_pc_gl_api, "oot-pc", false);
#ifdef TARGET_VITA
    OotVitaRender_Init();
#endif
    sGfxInitialized = true;
}

void OotPspRenderer_WaitIdle(void) {
}

void OotPspRenderer_SetTaskSegments(const uintptr_t* segments) {
    gfx_set_task_segments(segments);
}

void OotPspRenderer_RenderDisplayList(Gfx* dl) {
    OotPspRenderer_Init();
    if (!sGfxInitialized) {
        return;
    }
    OotPcRenderer_UpdateSize();
    gfx_start_frame();
    gfx_run(dl);
    gfx_end_frame();
}

void OotPspRenderer_RenderTask(const OSTask* task) {
    if (task == NULL || task->t.data_ptr == NULL) {
        return;
    }
    OotPspRenderer_RenderDisplayList((Gfx*)task->t.data_ptr);
}

bool OotPspRenderer_IsDepthClear(int32_t x, int32_t y) {
    OotPspRenderer_Init();
    if (!sGfxInitialized) {
        return true;
    }
    return gfx_scegu_depth_is_clear(x, y);
}

bool OotPspRenderer_DepthTest(int32_t x, int32_t y, float projectedZ) {
    OotPspRenderer_Init();
    if (!sGfxInitialized) {
        return false;
    }
    return gfx_scegu_depth_test(x, y, projectedZ);
}

void OotPspRenderer_SetJpegBackgroundResolution(bool active, uint32_t width, uint32_t height) {
    /* Room backdrops only cover 4:3. Keep the full drawable resolution
     * and center the viewport so the depth geometry stays behind the image. */
    sFixedBackground = active;
    (void)width;
    (void)height;
}

void OotPspRenderer_RequestPauseBackground(void) {
    gfx_scegu_request_pause_background();
}

void OotPspRenderer_SetPauseBackgroundActive(bool active) {
    gfx_scegu_set_pause_background_active(active);
}

/* ------------------------------------------------------------------------ */
/* Each display list completes before the game can reuse its storage. */

extern void gfx_run_body(void* commands);

void OotPspMeRender_ExecuteBody(void* commands) {
#ifdef TARGET_VITA
    OotVitaRender_Run(commands);
#else
    gfx_run_body(commands);
#endif
}

void OotPspVideoThread_Wait(void) {
}
