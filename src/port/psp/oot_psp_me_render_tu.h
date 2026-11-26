/* Include LAST in renderer translation units (after every system header).
 *
 * With PSP_ME_RENDER, renderer code can run on the Media Engine, which has no
 * kernel: route cache maintenance, logging and failures through helpers that
 * work on both processors (oot_psp_me_render.c). Otherwise this is empty. */
#ifndef OOT_PSP_ME_RENDER_TU_H
#define OOT_PSP_ME_RENDER_TU_H

#include "oot_psp_me_render.h"

#if OOT_PSP_ME_RENDER
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#define sceKernelDcacheWritebackRange(address, size) OotPspMeRender_DcacheWritebackRange((address), (size))
#define sceKernelDcacheInvalidateRange(address, size) OotPspMeRender_DcacheInvalidateRange((address), (size))
#define sceKernelDcacheWritebackInvalidateRange(address, size) \
    OotPspMeRender_DcacheWritebackInvalidateRange((address), (size))
#define sceGeListUpdateStallAddr(listId, cursor) OotPspMeRender_UpdateStall((listId), (cursor))
#define printf(...) OotPspMeRender_Printf(__VA_ARGS__)
#define puts(text) OotPspMeRender_Puts(text)
#define abort() OotPspMeRender_Abort(__FILE__, __LINE__)
#undef assert
#define assert(expression) \
    ((expression) ? (void)0 : OotPspMeRender_AssertFail(#expression, __FILE__, __LINE__))
#endif

#endif
