#!/usr/bin/env python3
"""Stress the Vita render queue on a host with POSIX semaphores and threads."""
from pathlib import Path
import subprocess
import tempfile

VITA = Path(__file__).resolve().parents[2] / "src/port/vita"

# Stand in for SDL and the Vita kernel. Check thread ownership in both paths.
HOST = r"""
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdlib.h>

typedef sem_t SDL_sem;
typedef pthread_t SDL_Thread;
static pthread_t owner, worker;
static int failThread;
static int (*entry)(void*);

static SDL_sem* SDL_CreateSemaphore(int count) {
    SDL_sem* sem = malloc(sizeof(*sem));
    assert(sem && sem_init(sem, 0, count) == 0);
    return sem;
}

static void SDL_DestroySemaphore(SDL_sem* sem) {
    assert(sem_destroy(sem) == 0);
    free(sem);
}

#define SDL_SemWait(s) assert(sem_wait(s) == 0)
#define SDL_SemPost(s) assert(sem_post(s) == 0)
#define SDL_WaitThread(t, result) assert(pthread_join(*(t), NULL) == 0)
#define OotVita_SetThreadCore(mask) assert(!pthread_equal(owner, pthread_self()))

static void* start(void* arg) {
    entry(arg);
    return NULL;
}

static SDL_Thread* SDL_CreateThreadWithStackSize(int (*fn)(void*), const char* name, int size, void* arg) {
    if (failThread) return NULL;
    entry = fn;
    assert(pthread_create(&worker, NULL, start, arg) == 0);
    return &worker;
}
"""

GFX = VITA.parent / "pc/gfx"
gu = (GFX / "gfx_pc_gu.c").read_text()
TEST = r"""
#include <string.h>
#include "gfx_pc_gu_constants.h"
#define TARGET_VITA
"""
TEST += '#include "gfx_pc_gu_state.h"\n'
TEST += gu[gu.index("#define PC_GU_VBO_VERTICES"):gu.index("#ifndef TARGET_VITA\nstatic GLuint sFramebuffer")]
TEST += r"""
static bool sUniformsDirty, sLightingDirty;
static int draws, seen;
static void PcGu_Draw(const PcGuState* state, const PcGuVertex* vertices, size_t count,
                      bool through, bool uniformsDirty, bool lightingDirty) {
    assert(pthread_equal(owner, pthread_self()));
    assert(through == (seen >= 6));
    assert(state->texture == (seen >= 12));
    if (!failThread && seen == 0) {
        assert(count == 6 && uniformsDirty && lightingDirty);
    }
    for (size_t i = 0; i < count; i++) {
        assert(vertices[i].x == seen);
        seen++;
    }
    draws++;
}
"""
start = gu.index("#ifdef TARGET_VITA\ntypedef struct {", gu.index("static void PcGu_Draw("))
TEST += gu[start:gu.index("void sceGuDrawArray(", start)]
TEST += r"""
static void upload(void* data) {
    assert(seen == 9);
}

static void submitDraws(void) {
    PcGuVertex triangle[3] = {0};
    sState.texture = 0;
    for (int i = 0; i < 1000; i++) {
        if (i == 0) sUniformsDirty = true;
        if (i == 1) sLightingDirty = true;
        if (i == 3 && !OotVitaRender_Reserve(upload, 4)) OotVitaRender_Call(upload, NULL);
        if (i == 4) sState.texture = 1;
        for (int j = 0; j < 3; j++) triangle[j].x = i * 3 + j;
        PcGu_Submit(triangle, 3, i >= 2);
    }
}

static int sequence;
typedef struct {
    int index, size;
    unsigned char bytes[];
} TestJob;

static void consume(void* arg) {
    assert(pthread_equal(owner, pthread_self()));
    TestJob* job = arg;
    assert(job->index == sequence++);
    for (int i = 0; i < job->size; i++) {
        assert(job->bytes[i] == (unsigned char)(job->index + i));
    }
    if (sequence % 17 == 0) sched_yield();
}

void gfx_run_body(void* data) {
    assert(!!pthread_equal(owner, pthread_self()) == failThread);
    if (!data) {
        submitDraws();
        return;
    }
    int count = *(int*)data;
    for (int i = 0; i < count; i++) {
        int len = (i % 123 == 0) ? BLOCK_BYTES + 1 : i % 1913;
        TestJob* job = OotVitaRender_Reserve(consume, sizeof(*job) + len);
        bool sync = !job;
        if (sync) {
            job = malloc(sizeof(*job) + len);
            assert(job);
        } else {
            assert((uintptr_t)job % 16 == 0);
        }
        job->index = i;
        job->size = len;
        for (int j = 0; j < len; j++) job->bytes[j] = i + j;
        if (sync) {
            OotVitaRender_Call(consume, job);
            assert(sequence == i + 1);
            free(job);
        }
    }
}

int main(void) {
    owner = pthread_self();
    for (int pass = 0; pass < 3; pass++) {
        failThread = pass == 1;
        OotVitaRender_Init();
        for (int count = 0; count < 400; count++) {
            sequence = 0;
            OotVitaRender_Run(&count);
            assert(sequence == count);
        }
        draws = seen = 0;
        OotVitaRender_Run(NULL);
        assert(seen == 3000);
        /* Three initial runs, then 996 triangles spanning two blocks. */
        assert(draws == (failThread ? 1000 : 5));
        OotVitaRender_Shutdown();
    }
}
"""


def main():
    source = (VITA / "render_queue.c").read_text()
    source = source.replace('#include "thread_affinity.h"', '').replace('#include <SDL2/SDL.h>', HOST)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "queue"
        subprocess.run(
            ["cc", "-std=c11", "-O2", "-pthread", f"-I{VITA}", f"-I{GFX}", "-x", "c", "-", "-o", exe],
            input=source + TEST, text=True, check=True,
        )
        subprocess.run([exe], timeout=30, check=True)
    print("Vita render queue order, payload lifetime, fallback and shutdown passed")


if __name__ == "__main__":
    main()
