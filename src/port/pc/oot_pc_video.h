#ifndef OOT_PC_VIDEO_H
#define OOT_PC_VIDEO_H

/* Window settings edited in the home menu and saved to video.ini. */

#include <stdbool.h>

/* Reads video.ini (defaults when missing). Call before creating the window. */
void OotPcVideo_Load(void);
int OotPcVideo_Save(void);
void OotPcVideo_ResetDefaults(void);
/* Applies every setting to the renderer's window. */
void OotPcVideo_Apply(void);

/* Size of a new window in windowed mode. */
void OotPcVideo_GetWindowSize(int* width, int* height);
bool OotPcVideo_IsFullscreen(void);
void OotPcVideo_SetFullscreen(bool fullscreen);
void OotPcVideo_CycleWindowSize(int direction);
/* "960 x 720", or the current size when the window was resized by hand. */
void OotPcVideo_GetWindowSizeText(char* buffer, int bufferSize);
bool OotPcVideo_IsVSyncEnabled(void);

/* Game image shape; the window letterboxes or pillarboxes around it.
 * 16:9 widens the 3D view and anchors the HUD (the PSP widescreen path). */
typedef enum OotPcVideoAspect {
    OOT_PC_VIDEO_ASPECT_4_3,
    OOT_PC_VIDEO_ASPECT_16_9,
    OOT_PC_VIDEO_ASPECT_16_9_STRETCH,
    OOT_PC_VIDEO_ASPECT_COUNT
} OotPcVideoAspect;
OotPcVideoAspect OotPcVideo_GetAspect(void);
const char* OotPcVideo_GetAspectName(void);
void OotPcVideo_CycleAspect(int direction);
/* 20 (original) or 60 (interpolated); read with OotPspVideo_GetFrameRate. */
void OotPcVideo_SetFrameRate(int fps);
int OotPspVideo_GetFrameRate(void);
void OotPcVideo_SetVSyncEnabled(bool enabled);

#endif
