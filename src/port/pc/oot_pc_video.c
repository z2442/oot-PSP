/* Window settings (see oot_pc_video.h). */

#include "oot_pc_video.h"

#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "oot_pc_platform.h"
#include "oot_pc_renderer.h"

typedef struct OotPcWindowSize {
    int width;
    int height;
} OotPcWindowSize;

/* Window presets for each aspect ratio (4:3 ones are multiples of 320x240). */
static const OotPcWindowSize sWindowSizes4x3[] = {
    { 640, 480 }, { 960, 720 }, { 1280, 960 }, { 1440, 1080 }, { 1920, 1440 }, { 2560, 1920 },
};
static const OotPcWindowSize sWindowSizes16x9[] = {
    { 854, 480 }, { 1280, 720 }, { 1600, 900 }, { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 },
};
#define OOT_PC_PRESET_COUNT ((int)(sizeof(sWindowSizes4x3) / sizeof(sWindowSizes4x3[0])))
#define OOT_PC_DEFAULT_WINDOW_SIZE 1

static int sWindowWidth;
static int sWindowHeight;
static bool sFullscreen;
static bool sVSync;
static OotPcVideoAspect sAspect;
static int sFrameRate;
static const char* const sAspectNames[OOT_PC_VIDEO_ASPECT_COUNT] = {
    [OOT_PC_VIDEO_ASPECT_4_3] = "4:3",
    [OOT_PC_VIDEO_ASPECT_16_9] = "16:9",
    [OOT_PC_VIDEO_ASPECT_16_9_STRETCH] = "16:9 Stretch",
};

static const OotPcWindowSize* OotPcVideo_Presets(void) {
    return (sAspect == OOT_PC_VIDEO_ASPECT_4_3) ? sWindowSizes4x3 : sWindowSizes16x9;
}

/* Same defaults as the PSP: 16:9 at the original 20 FPS. */
void OotPcVideo_ResetDefaults(void) {
    sAspect = OOT_PC_VIDEO_ASPECT_16_9;
    sFrameRate = 20;
    sWindowWidth = OotPcVideo_Presets()[OOT_PC_DEFAULT_WINDOW_SIZE].width;
    sWindowHeight = OotPcVideo_Presets()[OOT_PC_DEFAULT_WINDOW_SIZE].height;
    sFullscreen = false;
    sVSync = false;
}

void OotPcVideo_Load(void) {
    char path[1024];
    char line[128];
    FILE* file;

    OotPcVideo_ResetDefaults();
    file = fopen(OotPc_ResolvePath("video.ini", path, sizeof(path)), "r");
    if (file == NULL) {
        return;
    }
    while (fgets(line, sizeof(line), file) != NULL) {
        int width;
        int height;
        int value;
        char text[16];

        if (sscanf(line, " aspect = %15[^\r\n#]", text) == 1) {
            size_t len = strlen(text);
            while (len && (text[len - 1] == ' ' || text[len - 1] == '\t')) {
                text[--len] = 0;
            }
            for (int i = 0; i < OOT_PC_VIDEO_ASPECT_COUNT; i++) {
                if (strcmp(text, sAspectNames[i]) == 0) {
                    sAspect = i;
                    break;
                }
            }
        } else if (sscanf(line, " fps = %d", &value) == 1) {
            sFrameRate = (value == 60) ? 60 : 20;
        } else if (sscanf(line, " window_size = %d x %d", &width, &height) == 2) {
            if (width >= 320 && height >= 240 && width <= 16384 && height <= 16384) {
                sWindowWidth = width;
                sWindowHeight = height;
            }
        } else if (sscanf(line, " fullscreen = %d", &value) == 1) {
            sFullscreen = value != 0;
        } else if (sscanf(line, " vsync = %d", &value) == 1) {
            sVSync = value != 0;
        }
    }
    fclose(file);
}

int OotPcVideo_Save(void) {
    char path[1024];
    FILE* file = fopen(OotPc_ResolvePath("video.ini", path, sizeof(path)), "w");

    if (file == NULL) {
        return -1;
    }
    fprintf(file, "# Ocarina of Time PC video settings. Edit here or in the Esc menu.\n");
    fprintf(file, "window_size = %dx%d\n", sWindowWidth, sWindowHeight);
    fprintf(file, "fullscreen = %d\n", sFullscreen ? 1 : 0);
    fprintf(file, "vsync = %d\n", sVSync ? 1 : 0);
    fprintf(file, "aspect = %s\n", OotPcVideo_GetAspectName());
    fprintf(file, "fps = %d\n", sFrameRate);
    return (fclose(file) == 0) ? 0 : -1;
}

static void OotPcVideo_ApplyWindowSize(void) {
#ifdef TARGET_VITA
    return;
#endif
    SDL_Window* window = OotPcRenderer_GetWindow();

    if (window == NULL || sFullscreen) {
        return;
    }
    SDL_SetWindowSize(window, sWindowWidth, sWindowHeight);
    SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
}

void OotPcVideo_Apply(void) {
#ifdef TARGET_VITA
    return;
#endif
    SDL_Window* window = OotPcRenderer_GetWindow();

    if (window == NULL) {
        return;
    }
    SDL_SetWindowFullscreen(window, sFullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    OotPcVideo_ApplyWindowSize();
    SDL_GL_SetSwapInterval(sVSync ? 1 : 0);
}

void OotPcVideo_GetWindowSize(int* width, int* height) {
    *width = sWindowWidth;
    *height = sWindowHeight;
}

bool OotPcVideo_IsFullscreen(void) {
    return sFullscreen;
}

void OotPcVideo_SetFullscreen(bool fullscreen) {
    SDL_Window* window = OotPcRenderer_GetWindow();

    sFullscreen = fullscreen;
    if (window != NULL) {
        SDL_SetWindowFullscreen(window, sFullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
        if (!sFullscreen) {
            OotPcVideo_ApplyWindowSize();
        }
    }
}

/* The window's current size when windowed (the user may have dragged it). */
static void OotPcVideo_GetCurrentSize(int* width, int* height) {
    SDL_Window* window = OotPcRenderer_GetWindow();

    *width = sWindowWidth;
    *height = sWindowHeight;
    if (window != NULL && !sFullscreen) {
        SDL_GetWindowSize(window, width, height);
    }
}

void OotPcVideo_CycleWindowSize(int direction) {
    const OotPcWindowSize* sWindowSizes = OotPcVideo_Presets();
    const int count = OOT_PC_PRESET_COUNT;
    int width;
    int height;
    int index = -1;
    int i;

    OotPcVideo_GetCurrentSize(&width, &height);
    for (i = 0; i < count; i++) {
        if (sWindowSizes[i].width == width && sWindowSizes[i].height == height) {
            index = i;
            break;
        }
    }
    if (index < 0) {
        /* A custom size: step to the nearest preset in that direction. */
        index = (direction > 0) ? count - 1 : 0;
        for (i = 0; i < count; i++) {
            if (direction > 0 && sWindowSizes[i].height > height) {
                index = i;
                break;
            }
            if (direction < 0 && sWindowSizes[i].height < height) {
                index = i;
            }
        }
    } else {
        index = (index + direction + count) % count;
    }
    sWindowWidth = sWindowSizes[index].width;
    sWindowHeight = sWindowSizes[index].height;
    OotPcVideo_ApplyWindowSize();
}

void OotPcVideo_GetWindowSizeText(char* buffer, int bufferSize) {
    int width;
    int height;

    OotPcVideo_GetCurrentSize(&width, &height);
    snprintf(buffer, (size_t)bufferSize, "%d x %d%s", width, height, sFullscreen ? " (windowed)" : "");
}

bool OotPcVideo_IsVSyncEnabled(void) {
    return sVSync;
}

OotPcVideoAspect OotPcVideo_GetAspect(void) {
    return sAspect;
}

const char* OotPcVideo_GetAspectName(void) {
    return sAspectNames[sAspect];
}

int OotPspVideo_IsStretchActive(void) {
    return sAspect == OOT_PC_VIDEO_ASPECT_16_9_STRETCH;
}

void OotPcVideo_CycleAspect(int direction) {
    int width;
    int height;

    bool wasNarrow = sAspect == OOT_PC_VIDEO_ASPECT_4_3;
    sAspect = ((int)sAspect + (direction < 0 ? -1 : 1) + OOT_PC_VIDEO_ASPECT_COUNT) % OOT_PC_VIDEO_ASPECT_COUNT;
    if (wasNarrow == (sAspect == OOT_PC_VIDEO_ASPECT_4_3)) {
        return;
    }
    /* Keep the window's height and give it the new shape. */
    OotPcVideo_GetCurrentSize(&width, &height);
    sWindowHeight = height;
    sWindowWidth = (sAspect == OOT_PC_VIDEO_ASPECT_4_3) ? (height * 4 + 1) / 3 : (height * 16 + 8) / 9;
    OotPcVideo_ApplyWindowSize();
}

void OotPcVideo_SetFrameRate(int fps) {
    sFrameRate = (fps == 60) ? 60 : 20;
}

/* oot_psp_video.h: read by graph.c (interpolation recording) and sched_pc.c. */
int OotPspVideo_GetFrameRate(void) {
    return sFrameRate != 0 ? sFrameRate : 20;
}

void OotPcVideo_SetVSyncEnabled(bool enabled) {
    sVSync = enabled;
    if (OotPcRenderer_GetWindow() != NULL) {
        SDL_GL_SetSwapInterval(sVSync ? 1 : 0);
    }
}
