/*
 * PC emulation of the PSP GE, at the level of the sceGu calls made by the
 * shared Fast3D interpreter and the PC rendering backend. State is recorded
 * as the GE would hold it and each draw is replayed through GXM or OpenGL with one
 * shader that implements the GE pipeline: 3D/2D transform, directional
 * lighting, texture functions, alpha test, blending, reversed depth.
 */
#ifndef GFX_PC_GU_H
#define GFX_PC_GU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gfx_pc_gu_constants.h"

typedef struct ScePspFVector3 {
    float x, y, z;
} ScePspFVector3;

typedef struct ScePspFVector4 {
    float x, y, z, w;
} __attribute__((aligned(16))) ScePspFVector4;

typedef struct ScePspFMatrix4 {
    ScePspFVector4 x, y, z, w;
} __attribute__((aligned(16))) ScePspFMatrix4;

typedef struct ScePspIMatrix4 {
    int x[4], y[4], z[4], w[4];
} ScePspIMatrix4;

/* GE emulation lifecycle (PC only). */
bool PcGu_Init(void);
void PcGu_SetRenderSize(int width, int height);
void PcGu_GetRenderSize(int* width, int* height);
void PcGu_BeginFrame(void);
/* Draws the finished frame into the window's default framebuffer. */
void PcGu_PresentToWindow(int windowWidth, int windowHeight, bool linearFilter);
/* The render target's GL framebuffer object (read source for overlays). */
unsigned int PcGu_GetFramebuffer(void);
/* Rebinds the GE emulation's GL objects after other code drew with GL. */
void PcGu_RestoreState(void);
/* Synchronous CPU access to the render target, as VRAM gives on the PSP. */
#ifdef TARGET_VITA
void PcGu_Shutdown(void);
bool PcGu_CopyPauseBackground(bool capture);
#endif
void PcGu_ReadColor(uint32_t* rgba, int stride);
void PcGu_WriteColor(const uint32_t* rgba, int stride);
bool PcGu_ReadDepth(int x, int y, uint16_t* depth);

/* Textures: the PC texture manager owns GL texture names. */
void PcGu_InvalidateTextureBinding(void);
void PcGu_BindTexture(unsigned int glTexture, int width, int height);

/* Subset of the sceGu API. */
void sceGuEnable(int state);
void sceGuDisable(int state);
void sceGuSetMatrix(int type, const ScePspFMatrix4* matrix);
void sceGuDrawArray(int prim, int vtype, int count, const void* indices, const void* vertices);
void* sceGuGetMemory(int size);
void sceGuDepthMask(int mask);
void sceGuDepthFunc(int function);
void sceGuDepthRange(int zNear, int zFar);
void sceGuClearColor(unsigned int color);
void sceGuClearDepth(unsigned int depth);
void sceGuClearStencil(unsigned int stencil);
void sceGuClear(int flags);
void sceGuPixelMask(unsigned int mask);
void sceGuScissor(int x, int y, int w, int h);
void sceGuViewport(int cx, int cy, int width, int height);
void sceGuOffset(unsigned int x, unsigned int y);
void sceGuBlendFunc(int op, int src, int dest, unsigned int srcfix, unsigned int destfix);
void sceGuAlphaFunc(int func, int value, int mask);
void sceGuStencilFunc(int func, int ref, int mask);
void sceGuStencilOp(int fail, int zfail, int zpass);
void sceGuFrontFace(int order);
void sceGuShadeModel(int mode);
void sceGuTexFunc(int tfx, int tcc);
void sceGuTexEnvColor(unsigned int color);
void sceGuTexFilter(int min, int mag);
void sceGuTexWrap(int u, int v);
void sceGuTexOffset(float u, float v);
void sceGuTexScale(float u, float v);
void sceGuTexFlush(void);
void sceGuTexSync(void);
void sceGuColor(unsigned int color);
void sceGuFog(float fogNear, float fogFar, unsigned int color);
void sceGuLightMode(int mode);
void sceGuLight(int light, int type, int components, const ScePspFVector3* position);
void sceGuLightColor(int light, int component, unsigned int color);
void sceGuColorMaterial(int components);
void sceGuModelColor(unsigned int emissive, unsigned int ambient, unsigned int diffuse, unsigned int specular);
void sceGuAmbient(unsigned int color);
void sceGuSendCommandf(int cmd, float argument);

/* Depth-bias command used by the backend (GE VIEWPORTZCENTER). */
#define PC_GU_CMD_VIEWPORT_Z_CENTER 0x47

/* PSP kernel calls used by the shared renderer. */
static inline void sceKernelDcacheWritebackRange(const void* address, unsigned int size) {
    (void)address;
    (void)size;
}
static inline void sceKernelDcacheWritebackInvalidateRange(const void* address, unsigned int size) {
    (void)address;
    (void)size;
}
uint64_t sceKernelGetSystemTimeWide(void);

#endif
