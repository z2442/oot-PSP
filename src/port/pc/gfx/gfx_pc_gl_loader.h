/* OpenGL 3.3 core entry points used by the PC renderer, loaded through SDL. */
#ifndef GFX_PC_GL_LOADER_H
#define GFX_PC_GL_LOADER_H

#include <stdbool.h>

#ifdef TARGET_VITA
#include <vitaGL.h>
static inline bool PcGl_Load(void) { return true; }
#else
#define GL_GLEXT_PROTOTYPES 0
#include <SDL2/SDL_opengl.h>

#define PC_GL_FUNCTIONS(X)                                                            \
    X(PFNGLGENBUFFERSPROC, glGenBuffers)                                              \
    X(PFNGLBINDBUFFERPROC, glBindBuffer)                                              \
    X(PFNGLBUFFERDATAPROC, glBufferData)                                              \
    X(PFNGLBUFFERSUBDATAPROC, glBufferSubData)                                        \
    X(PFNGLGENVERTEXARRAYSPROC, glGenVertexArrays)                                    \
    X(PFNGLBINDVERTEXARRAYPROC, glBindVertexArray)                                    \
    X(PFNGLVERTEXATTRIBPOINTERPROC, glVertexAttribPointer)                            \
    X(PFNGLENABLEVERTEXATTRIBARRAYPROC, glEnableVertexAttribArray)                    \
    X(PFNGLCREATESHADERPROC, glCreateShader)                                          \
    X(PFNGLSHADERSOURCEPROC, glShaderSource)                                          \
    X(PFNGLCOMPILESHADERPROC, glCompileShader)                                        \
    X(PFNGLGETSHADERIVPROC, glGetShaderiv)                                            \
    X(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog)                                  \
    X(PFNGLCREATEPROGRAMPROC, glCreateProgram)                                        \
    X(PFNGLATTACHSHADERPROC, glAttachShader)                                          \
    X(PFNGLBINDATTRIBLOCATIONPROC, glBindAttribLocation)                              \
    X(PFNGLLINKPROGRAMPROC, glLinkProgram)                                            \
    X(PFNGLGETPROGRAMIVPROC, glGetProgramiv)                                          \
    X(PFNGLGETPROGRAMINFOLOGPROC, glGetProgramInfoLog)                                \
    X(PFNGLUSEPROGRAMPROC, glUseProgram)                                              \
    X(PFNGLGETUNIFORMLOCATIONPROC, glGetUniformLocation)                              \
    X(PFNGLUNIFORM1IPROC, glUniform1i)                                                \
    X(PFNGLUNIFORM1FPROC, glUniform1f)                                                \
    X(PFNGLUNIFORM2FPROC, glUniform2f)                                                \
    X(PFNGLUNIFORM4FPROC, glUniform4f)                                                \
    X(PFNGLUNIFORM1IVPROC, glUniform1iv)                                              \
    X(PFNGLUNIFORM3FVPROC, glUniform3fv)                                              \
    X(PFNGLUNIFORM4FVPROC, glUniform4fv)                                              \
    X(PFNGLUNIFORMMATRIX4FVPROC, glUniformMatrix4fv)                                  \
    X(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers)                                    \
    X(PFNGLDELETEFRAMEBUFFERSPROC, glDeleteFramebuffers)                              \
    X(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer)                                    \
    X(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D)                          \
    X(PFNGLFRAMEBUFFERRENDERBUFFERPROC, glFramebufferRenderbuffer)                    \
    X(PFNGLGENRENDERBUFFERSPROC, glGenRenderbuffers)                                  \
    X(PFNGLDELETERENDERBUFFERSPROC, glDeleteRenderbuffers)                            \
    X(PFNGLBINDRENDERBUFFERPROC, glBindRenderbuffer)                                  \
    X(PFNGLRENDERBUFFERSTORAGEPROC, glRenderbufferStorage)                            \
    X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, glCheckFramebufferStatus)                      \
    X(PFNGLBLITFRAMEBUFFERPROC, glBlitFramebuffer)                                    \
    X(PFNGLACTIVETEXTUREPROC, glActiveTexture)                                        \
    X(PFNGLBLENDEQUATIONPROC, glBlendEquation)                                        \
    X(PFNGLBLENDCOLORPROC, glBlendColor)                                              \
    X(PFNGLBLENDFUNCSEPARATEPROC, glBlendFuncSeparate)

#define PC_GL_DECLARE(type, name) extern type pc_##name;
PC_GL_FUNCTIONS(PC_GL_DECLARE)
#undef PC_GL_DECLARE

#ifndef PC_GL_LOADER_IMPLEMENTATION
#define glGenBuffers pc_glGenBuffers
#define glBindBuffer pc_glBindBuffer
#define glBufferData pc_glBufferData
#define glBufferSubData pc_glBufferSubData
#define glGenVertexArrays pc_glGenVertexArrays
#define glBindVertexArray pc_glBindVertexArray
#define glVertexAttribPointer pc_glVertexAttribPointer
#define glEnableVertexAttribArray pc_glEnableVertexAttribArray
#define glCreateShader pc_glCreateShader
#define glShaderSource pc_glShaderSource
#define glCompileShader pc_glCompileShader
#define glGetShaderiv pc_glGetShaderiv
#define glGetShaderInfoLog pc_glGetShaderInfoLog
#define glCreateProgram pc_glCreateProgram
#define glAttachShader pc_glAttachShader
#define glBindAttribLocation pc_glBindAttribLocation
#define glLinkProgram pc_glLinkProgram
#define glGetProgramiv pc_glGetProgramiv
#define glGetProgramInfoLog pc_glGetProgramInfoLog
#define glUseProgram pc_glUseProgram
#define glGetUniformLocation pc_glGetUniformLocation
#define glUniform1i pc_glUniform1i
#define glUniform1f pc_glUniform1f
#define glUniform2f pc_glUniform2f
#define glUniform4f pc_glUniform4f
#define glUniform1iv pc_glUniform1iv
#define glUniform3fv pc_glUniform3fv
#define glUniform4fv pc_glUniform4fv
#define glUniformMatrix4fv pc_glUniformMatrix4fv
#define glGenFramebuffers pc_glGenFramebuffers
#define glDeleteFramebuffers pc_glDeleteFramebuffers
#define glBindFramebuffer pc_glBindFramebuffer
#define glFramebufferTexture2D pc_glFramebufferTexture2D
#define glFramebufferRenderbuffer pc_glFramebufferRenderbuffer
#define glGenRenderbuffers pc_glGenRenderbuffers
#define glDeleteRenderbuffers pc_glDeleteRenderbuffers
#define glBindRenderbuffer pc_glBindRenderbuffer
#define glRenderbufferStorage pc_glRenderbufferStorage
#define glCheckFramebufferStatus pc_glCheckFramebufferStatus
#define glBlitFramebuffer pc_glBlitFramebuffer
#define glActiveTexture pc_glActiveTexture
#define glBlendEquation pc_glBlendEquation
#define glBlendColor pc_glBlendColor
#define glBlendFuncSeparate pc_glBlendFuncSeparate
#endif

/* Loads every entry point; reports the first one that is missing. */
bool PcGl_Load(void);

#endif

#endif
