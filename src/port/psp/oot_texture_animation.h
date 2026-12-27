#ifndef OOT_TEXTURE_ANIMATION_H
#define OOT_TEXTURE_ANIMATION_H

#include <stdint.h>
#include "gfx.h"

void OotTexture_RecordEffectColors(Gfx* first, Gfx* end);
void OotTexture_RecordVertexAlpha(Vtx* vertices, unsigned count);
void OotTexture_RecordScroll(Gfx* command, unsigned period);
int OotTexture_RecordTitleFire(uint8_t* dst, const uint8_t* mask, const uint8_t* flame, int scroll);
#ifdef TARGET_PSP
const uint8_t* OotTexture_GetVertexAlpha(const Vtx* vertices, unsigned count);
#endif
void OotTexture_AnimateTextures(unsigned pass, unsigned passes);

#endif
