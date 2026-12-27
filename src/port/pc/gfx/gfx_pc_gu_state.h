#pragma once
#include "gfx_pc_gu.h"

typedef struct PcGuVertex {
    /* Match Fast3D's psp_fast_t so ordinary triangles can be uploaded directly. */
    float u, v;
    uint8_t color[4];
    float nx, ny, nz;
    float x, y, z;
} PcGuVertex;
_Static_assert(sizeof(PcGuVertex) == 36 && offsetof(PcGuVertex, color) == 8 &&
               offsetof(PcGuVertex, nx) == 12 && offsetof(PcGuVertex, x) == 24, "Fast3D vertex layout");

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
