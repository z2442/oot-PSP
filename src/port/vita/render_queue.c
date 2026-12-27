/* Fast3D prepares a display list on core 2. The thread owning GXM
 * consumes batches in order and finishes the list before presentation. */
#include "render_queue.h"
#include "thread_affinity.h"
#include <SDL2/SDL.h>
#include <stdbool.h>

extern void gfx_run_body(void* commands);

/* Include the upload header so a 128x128 RGBA texture can stay asynchronous. */
enum { BLOCK_COUNT = 3, JOB_COUNT = 24, BLOCK_BYTES = 64 * 1024 + 16 };

typedef struct {
    OotVitaRenderFn fn;
    void* data;
} RenderJob;

typedef struct {
    RenderJob jobs[JOB_COUNT];
    unsigned count;
    size_t used;
    bool synchronous;
    bool last;
    unsigned char payload[BLOCK_BYTES] __attribute__((aligned(16)));
} RenderBlock;

static RenderBlock sBlocks[BLOCK_COUNT];
static RenderBlock* sWriting;
static unsigned sWriteIndex, sReadIndex;
static SDL_Thread* sWorker;
static SDL_sem *sStart, *sFree, *sReady, *sReply;
static void* sCommands;
static bool sStop;

static void BeginBlock(void) {
    SDL_SemWait(sFree);
    sWriting = &sBlocks[sWriteIndex];
    sWriteIndex = (sWriteIndex + 1) % BLOCK_COUNT;
    sWriting->count = 0;
    sWriting->used = 0;
}

static void Publish(bool synchronous, bool last) {
    sWriting->synchronous = synchronous;
    sWriting->last = last;
    sWriting = NULL;
    SDL_SemPost(sReady);
    if (synchronous) {
        SDL_SemWait(sReply);
    }
    if (!last) {
        BeginBlock();
    }
}

void* OotVitaRender_Reserve(OotVitaRenderFn fn, size_t bytes) {
    if (!sWriting || bytes > BLOCK_BYTES) {
        return NULL;
    }
    size_t aligned = (bytes + 15) & ~(size_t)15;
    if (sWriting->count == JOB_COUNT || sWriting->used + aligned > BLOCK_BYTES) {
        Publish(false, false);
    }
    void* data = sWriting->payload + sWriting->used;
    sWriting->used += aligned;
    sWriting->jobs[sWriting->count++] = (RenderJob){ fn, data };
    return data;
}

void* OotVitaRender_Last(OotVitaRenderFn fn) {
    if (!sWriting || !sWriting->count) {
        return NULL;
    }
    RenderJob* job = &sWriting->jobs[sWriting->count - 1];
    return job->fn == fn ? job->data : NULL;
}

int OotVitaRender_GrowLast(size_t bytes) {
    if (!sWriting || !sWriting->count || bytes > BLOCK_BYTES) {
        return 0;
    }
    unsigned char* data = sWriting->jobs[sWriting->count - 1].data;
    size_t end = (data - sWriting->payload) + ((bytes + 15) & ~(size_t)15);
    if (end < sWriting->used || end > BLOCK_BYTES) {
        return 0;
    }
    sWriting->used = end;
    return 1;
}

void OotVitaRender_Call(OotVitaRenderFn fn, void* data) {
    if (!sWriting) {
        fn(data);
        return;
    }
    if (sWriting->count == JOB_COUNT) {
        Publish(false, false);
    }
    /* The caller keeps its storage alive until the render thread replies. */
    sWriting->jobs[sWriting->count++] = (RenderJob){ fn, data };
    Publish(true, false);
}

static int RenderWorker(void* unused) {
    OotVita_SetThreadCore(SCE_KERNEL_CPU_MASK_USER_2);
    for (;;) {
        SDL_SemWait(sStart);
        if (sStop) {
            return 0;
        }
        BeginBlock();
        gfx_run_body(sCommands);
        Publish(false, true);
    }
}

void OotVitaRender_Run(void* commands) {
    if (!sWorker) {
        gfx_run_body(commands);
        return;
    }
    sCommands = commands;
    SDL_SemPost(sStart);
    for (;;) {
        SDL_SemWait(sReady);
        RenderBlock* block = &sBlocks[sReadIndex];
        sReadIndex = (sReadIndex + 1) % BLOCK_COUNT;
        bool last = block->last;
        bool synchronous = block->synchronous;
        for (unsigned i = 0; i < block->count; i++) {
            block->jobs[i].fn(block->jobs[i].data);
        }
        SDL_SemPost(sFree);
        if (synchronous) {
            SDL_SemPost(sReply);
        }
        if (last) {
            return;
        }
    }
}

void OotVitaRender_Init(void) {
    sStop = false;
    sStart = SDL_CreateSemaphore(0);
    sFree = SDL_CreateSemaphore(BLOCK_COUNT);
    sReady = SDL_CreateSemaphore(0);
    sReply = SDL_CreateSemaphore(0);
    if (sStart && sFree && sReady && sReply) {
        sWorker = SDL_CreateThreadWithStackSize(RenderWorker, "oot-fast3d", 512 * 1024, NULL);
    }
    if (!sWorker) {
        OotVitaRender_Shutdown();
    }
}

void OotVitaRender_Shutdown(void) {
    if (sWorker) {
        sStop = true;
        SDL_SemPost(sStart);
        SDL_WaitThread(sWorker, NULL);
        sWorker = NULL;
    }
    SDL_sem** sems[] = { &sStart, &sFree, &sReady, &sReply };
    for (unsigned i = 0; i < sizeof(sems) / sizeof(sems[0]); i++) {
        if (*sems[i]) {
            SDL_DestroySemaphore(*sems[i]);
            *sems[i] = NULL;
        }
    }
}
