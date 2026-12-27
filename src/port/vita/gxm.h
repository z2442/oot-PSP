#pragma once
#include "gfx_pc_gu_state.h"

#define GXM_WIDTH 960
#define GXM_HEIGHT 544
#define GXM_CACHE_BYTES (24 * 1024 * 1024)
#define GXM_TEXTURE_SLOTS 2048

typedef struct OverlayVertex {
    float x, y, u, v;
    uint32_t color;
} OverlayVertex;

bool Gxm_Init(void);
void Gxm_Shutdown(void);
void Gxm_ResetTextures(void* unused);
void Gxm_Upload(unsigned name, int width, int height, const void* pixels);
void Gxm_Draw(const PcGuState* state, const PcGuVertex* vertices, size_t count, bool through);
void Gxm_Clear(const PcGuState* state, int flags);
void Gxm_Present(void);
void Gxm_ReadDisplay(uint32_t* pixels, int stride);
unsigned Gxm_Font(const void* pixels);
bool Gxm_Background(void);
void Gxm_BeginOverlay(void);
void Gxm_Overlay(const OverlayVertex* vertices, size_t count, int mode);
