#ifndef OOT_PC_EFFECTS_H
#define OOT_PC_EFFECTS_H

#include <stddef.h>
#include <stdint.h>

void OotPc_LoadEffects(void);
const uint8_t* OotPc_PatchSource(const char* name, size_t required);
void OotPc_CopyBytes(void* dst, const uint8_t* src, size_t size);
void OotPc_CopyShorts(void* dst, const uint8_t* src, size_t size);
void OotPc_CopyWords(void* dst, const uint8_t* src, size_t size);
void OotPc_CopyVertices(void* dst, const uint8_t* src, size_t size);
void OotPc_CopyCommands(void* dst, const uint8_t* src, size_t size);
void OotPc_CopyKnots(void* dst, const uint8_t* src, size_t size);

#endif
