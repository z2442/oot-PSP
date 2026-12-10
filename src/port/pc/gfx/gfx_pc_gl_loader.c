#define PC_GL_LOADER_IMPLEMENTATION
#include "gfx_pc_gl_loader.h"

#include <SDL2/SDL.h>
#include <stdio.h>

#define PC_GL_DEFINE(type, name) type pc_##name;
PC_GL_FUNCTIONS(PC_GL_DEFINE)
#undef PC_GL_DEFINE

bool PcGl_Load(void) {
#define PC_GL_LOAD(type, name)                                              \
    pc_##name = (type)SDL_GL_GetProcAddress(#name);                         \
    if (pc_##name == NULL) {                                                \
        fprintf(stderr, "oot-pc OpenGL entry point %s is missing\n", #name); \
        return false;                                                       \
    }
    PC_GL_FUNCTIONS(PC_GL_LOAD)
#undef PC_GL_LOAD
    return true;
}
