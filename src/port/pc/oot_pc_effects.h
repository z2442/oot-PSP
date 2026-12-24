#ifndef OOT_PC_EFFECTS_H
#define OOT_PC_EFFECTS_H

#include <stddef.h>

typedef struct {
    enum { EFFECT_TEXTURE, EFFECT_VERTICES, EFFECT_DISPLAY_LIST } type;
    void* destination;
    size_t count;
} OotPcEffectBlock;

#define EFFECT_TEX(a) { EFFECT_TEXTURE, (a), sizeof(a) }
#define EFFECT_VTX(a) { EFFECT_VERTICES, (a), sizeof(a) / sizeof((a)[0]) }
#define EFFECT_DL(a) { EFFECT_DISPLAY_LIST, (a), sizeof(a) / sizeof((a)[0]) }

void OotPc_LoadEffect(const char* name, size_t offset, const OotPcEffectBlock* blocks, size_t count);

#endif
