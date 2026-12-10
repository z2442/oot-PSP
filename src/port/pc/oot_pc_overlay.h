#ifndef OOT_PC_OVERLAY_H
#define OOT_PC_OVERLAY_H

/* Immediate-mode 2D drawing over the window (home menu): solid rectangles,
 * anti-aliased text rasterized from a Windows system font, and a blurred copy
 * of the last game frame. Coordinates are window pixels, y down. */

#include <stdbool.h>
#include <stdint.h>

#define OOT_PC_OVERLAY_ALIGN_LEFT 0
#define OOT_PC_OVERLAY_ALIGN_CENTER 1
#define OOT_PC_OVERLAY_ALIGN_RIGHT 2

#define OOT_PC_RGBA(r, g, b, a) \
    ((uint32_t)(r) | ((uint32_t)(g) << 8) | ((uint32_t)(b) << 16) | ((uint32_t)(a) << 24))

/* Copies a blurred version of the render target for DrawBackground. */
void OotPcOverlay_CaptureBackground(void);
void OotPcOverlay_ReleaseBackground(void);

/* Starts drawing into the window's back buffer (cleared to black). */
void OotPcOverlay_Begin(int windowWidth, int windowHeight);
/* The captured frame, aspect-correct and centered like the game image. */
void OotPcOverlay_DrawBackground(uint32_t tint);
void OotPcOverlay_DrawRect(float x, float y, float width, float height, uint32_t color);
/* y is the text baseline; pixelSize is the font's em height. */
void OotPcOverlay_DrawText(float x, float y, const char* text, float pixelSize, uint32_t color, int align);
float OotPcOverlay_MeasureText(const char* text, float pixelSize);
/* Flushes pending draws; GL state belongs to the renderer again. */
void OotPcOverlay_End(void);

#endif
