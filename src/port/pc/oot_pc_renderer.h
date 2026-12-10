#ifndef OOT_PC_RENDERER_H
#define OOT_PC_RENDERER_H

#include <stdbool.h>
#include <stdint.h>

struct SDL_Window;

/* Creates the OpenGL context and GE emulation for window. Called on the game
 * thread, which owns the context; false leaves the game running headless. */
bool OotPcRenderer_CreateContext(struct SDL_Window* window);
void OotPcRenderer_DestroyContext(void);
bool OotPcRenderer_IsActive(void);

/* Game viewport within the render target (4:3, centered). */
void OotPcRenderer_GetViewportSize(uint32_t* width, uint32_t* height);
/* Draws the finished frame to the window and swaps. */
void OotPcRenderer_Present(void);

struct SDL_Window* OotPcRenderer_GetWindow(void);
/* Frames presented so far (the numbering --dump-frame uses). */
uint32_t OotPcRenderer_GetPresentedFrames(void);
/* Swaps a frame drawn straight into the window (home menu overlay) and hands
 * GL state back to the GE emulation. */
void OotPcRenderer_PresentOverlayFrame(void);

#endif
