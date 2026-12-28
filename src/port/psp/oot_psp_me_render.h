#ifndef OOT_PSP_ME_RENDER_H
#define OOT_PSP_ME_RENDER_H

/* Media Engine display-list rendering (make psp-port PSP_ME_RENDER=1).
 *
 * The ME takes the RSP's place: it interprets frame N's display list while
 * Allegrex runs game logic for frame N+1, as on the N64. Allegrex keeps
 * everything that needs the kernel: GE list start/finish/sync, presentation,
 * pacing and the display. Design and constraints: docs/psp-me-render.md.
 * The structure follows mupen-psp's ME renderer and mcidclan's
 * gu-shared-list sample (MIT, copyright (c) 2026 mcidclan). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef OOT_PSP_ME_RENDER
#define OOT_PSP_ME_RENDER 0
#endif

#if OOT_PSP_ME_RENDER
#include "oot_psp_me_context.h"
/* True while the calling code runs on the Media Engine. */
static inline int OotPspMeRender_OnMe(void) {
    return OotPspMe_IsWorker();
}
#else
static inline int OotPspMeRender_OnMe(void) {
    return 0;
}
#endif

/* --- Renderer-side helpers. Every one is a plain call on Allegrex. --- */

/* Run fn(data) on Allegrex. On the ME this blocks until Allegrex has run it,
 * with both data caches published around the call. The ME stack is local to
 * the ME, so `size` bytes of `data` travel through shared memory both ways
 * (at most OOT_PSP_ME_RENDER_SERVICE_BYTES). */
#define OOT_PSP_ME_RENDER_SERVICE_BYTES 256
void OotPspMeRender_CallMain(void (*fn)(void* data), void* data, size_t size);
/* Let the GE execute up to `cursor`. On the ME, Allegrex applies it. */
int OotPspMeRender_UpdateStall(int listId, void* cursor);
/* Data-cache maintenance for the calling processor. Invalidation on the ME
 * also writes back, so it can never discard another owner's dirty bytes. */
void OotPspMeRender_DcacheWritebackRange(const void* address, unsigned int size);
void OotPspMeRender_DcacheInvalidateRange(const void* address, unsigned int size);
void OotPspMeRender_DcacheWritebackInvalidateRange(const void* address, unsigned int size);
/* ME only: run a pending audio job between display-list commands. */
void OotPspMeRender_Yield(void);
/* Logging and failure inside renderer code. On the ME, messages are dropped
 * (counted) and failures stop the ME frame for Allegrex to report. */
int OotPspMeRender_Printf(const char* format, ...) __attribute__((format(printf, 1, 2)));
int OotPspMeRender_Puts(const char* text);
void OotPspMeRender_Abort(const char* file, int line) __attribute__((noreturn));
void OotPspMeRender_AssertFail(const char* expression, const char* file, int line) __attribute__((noreturn));

/* --- Allegrex side. --- */

typedef struct OotPspMeRenderTaskState {
    uintptr_t segments[16];
    unsigned int interpolationCurrent;
    unsigned int interpolationPrevious;
    int interpolationValid;
} OotPspMeRenderTaskState;

/* Start the render driver thread (renderer initialization, game thread). */
void OotPspMeRender_Init(void);
/* True when graphics tasks go to the render driver thread (the ME worker is
 * online and has not faulted). Always false without PSP_ME_RENDER. */
bool OotPspMeRender_IsActive(void);
/* Queue a scheduler task behind any in-flight frame. Returns false if the
 * caller must process it synchronously instead. */
bool OotPspMeRender_Enqueue(void* task, const OotPspMeRenderTaskState* state);
/* Wait until every queued task has completed and the ME is idle. Call before
 * touching renderer state from any thread other than the driver. */
void OotPspMeRender_WaitIdle(void);
/* Run the display-list body for one pass (gfx_run_body), on the ME when
 * active, otherwise directly. Called between gfx_run_begin/_end. */
void OotPspMeRender_ExecuteBody(void* commands);

/* --- ME worker loop (oot_psp_audio_backend.c). --- */
#if OOT_PSP_ME_RENDER
/* Backing storage belongs to the ME worker for its entire lifetime. */
#define OOT_PSP_ME_CODE_BYTES (192U * 1024U)
void OotPspMeRender_LoadCode(uint32_t* destination, uint32_t capacity);
#endif
void OotPspMeRender_MeOnline(void);
void OotPspMeRender_MeOffline(void);
/* Runs one queued ME frame if there is one; returns nonzero if it did. */
int OotPspMeRender_MePoll(void);

/* Statistics for the performance overlay/log. */
typedef struct OotPspMeRenderStats {
    uint32_t frames;
    uint32_t meUsec;        /* Allegrex-observed ME body time, summed */
    uint32_t serviceCalls;  /* CallMain round trips */
    uint32_t stallUpdates;  /* publications applied for the ME */
    uint32_t droppedLogs;   /* renderer messages suppressed on the ME */
    uint32_t audioYields;   /* audio jobs run inside ME frames */
} OotPspMeRenderStats;
void OotPspMeRender_GetStats(OotPspMeRenderStats* out);

#endif
