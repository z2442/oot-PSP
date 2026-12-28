/* Media Engine display-list rendering; see oot_psp_me_render.h and
 * docs/psp-me-render.md.
 *
 * The handoff, main-CPU service calls and fault recovery follow mupen-psp's
 * Media Engine renderer (third_party/daedalus-graphics/Source/SysPSP/ME). The
 * shared GE list production follows mcidclan's gu-shared-list sample (MIT):
 * Copyright (c) 2026 mcidclan (m-c/d, m-cid)
 * https://github.com/mcidclan/psp-media-engine-custom-core/tree/main/samples/gu-shared-list
 *
 * Built with the ME compiler flags (no -pg): the ME runs MePoll, the yield,
 * cache and logging helpers and everything gfx_run_body reaches. */
#include "oot_psp_me_render.h"

#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef OOT_PSP_ME_RENDER_TEST
#include <pspge.h>
#include <pspkernel.h>
#include <pspthreadman.h>
#include <me-core-mapper/me-lib.h>
#define OOT_PSP_ME_RENDER_UNCACHED(addr) ((uintptr_t)(addr) | 0x40000000U)
#define OOT_PSP_ME_RENDER_SYNC() __asm__ volatile("sync" ::: "memory")
#endif

/* Allegrex-side hooks implemented by the renderer and scheduler. */
void gfx_run_body(void* commands);
void SchedPsp_ProcessQueuedTask(void* task, const OotPspMeRenderTaskState* state);
/* ME worker loop: run one pending audio job, if any (audio backend). */
int OotPspAudioBackend_MeServiceAudio(void);

enum {
    OOT_PSP_ME_RENDER_IDLE,
    OOT_PSP_ME_RENDER_RUN,
    OOT_PSP_ME_RENDER_DONE,
    OOT_PSP_ME_RENDER_SERVICE,
    OOT_PSP_ME_RENDER_FAULT,
};

enum {
    OOT_PSP_ME_RENDER_FAULT_NONE,
    OOT_PSP_ME_RENDER_FAULT_ABORT,
    OOT_PSP_ME_RENDER_FAULT_ASSERT,
};

/* One cache line, accessed only through its uncached alias. */
typedef struct OotPspMeRenderMailbox {
    uint32_t state;
    uint32_t online;
    uint32_t commands;
    uint32_t fcsr;
    uint32_t serviceFn;
    uint32_t stallList;
    uint32_t stallCursor;
    uint32_t stallSerial;
    uint32_t droppedLogs;
    uint32_t audioYields;
    uint32_t faultKind;
    uint32_t faultFile;
    uint32_t faultLine;
    uint32_t faultExpression;
    uint32_t pad[2];
} OotPspMeRenderMailbox;

#if UINTPTR_MAX == UINT32_MAX
_Static_assert(sizeof(OotPspMeRenderMailbox) == 64, "ME render mailbox must be one cache line");
#endif

OotPspMeRenderMailbox gOotPspMeRenderMailbox __attribute__((aligned(64), section(".uncached")));
#define sMailbox ((volatile OotPspMeRenderMailbox*)OOT_PSP_ME_RENDER_UNCACHED(&gOotPspMeRenderMailbox))

/* State the ME writes during a frame: service arguments copied out of the ME
 * stack, its fault target and FPU control words. It owns whole cache lines;
 * Allegrex touches it only while the ME waits (test_psp_me_cache_layout). The
 * queue and statistics below are Allegrex-only and stay outside. */
typedef struct OotPspMeRenderMeState {
    uint8_t serviceData[OOT_PSP_ME_RENDER_SERVICE_BYTES];
    jmp_buf* faultJump;
    uint32_t audioFcsr;
    uint32_t frameFcsr;
    void (*renderBody)(void*);
    uint8_t pad[64 - 4 * sizeof(uint32_t)];
} OotPspMeRenderMeState;
#if UINTPTR_MAX == UINT32_MAX
_Static_assert((sizeof(OotPspMeRenderMeState) & 63) == 0, "ME render state must fill whole cache lines");
#endif
OotPspMeRenderMeState gOotPspMeRenderMeState __attribute__((aligned(64)));
#define sServiceData (gOotPspMeRenderMeState.serviceData)
#define sMeFaultJump (gOotPspMeRenderMeState.faultJump)
#define sMeAudioFcsr (gOotPspMeRenderMeState.audioFcsr)
#define sMeFrameFcsr (gOotPspMeRenderMeState.frameFcsr)

static inline uint32_t OotPspMeRender_ReadFcsr(void) {
    uint32_t value;
    __asm__ volatile("cfc1 %0, $31" : "=r"(value));
    return value;
}

static inline void OotPspMeRender_WriteFcsr(uint32_t value) {
    __asm__ volatile("ctc1 %0, $31\n\tnop" : : "r"(value));
}

/* ------------------------------------------------------------------------ */
/* Helpers used by renderer code on either processor. */

static inline bool OotPspMeRender_IsUncachedAlias(const void* address) {
    return ((uintptr_t)address & 0x40000000U) != 0;
}

void OotPspMeRender_DcacheWritebackRange(const void* address, unsigned int size) {
    if (!OotPspMeRender_OnMe()) {
        sceKernelDcacheWritebackRange(address, size);
    } else if (!OotPspMeRender_IsUncachedAlias(address) && size != 0) {
#if OOT_PSP_ME_RENDER && !defined(OOT_PSP_ME_RENDER_TEST)
        uintptr_t line = (uintptr_t)address & ~63U;
        const uintptr_t end = (uintptr_t)address + size;
        OOT_PSP_ME_RENDER_SYNC();
        for (; line < end; line += 64) {
            __asm__ volatile("cache 0x1a, 0(%0)\n\tcache 0x1a, 0(%0)" :: "r"(line) : "memory");
        }
        OOT_PSP_ME_RENDER_SYNC();
#else
        meLibDcacheWritebackRange((u32)(uintptr_t)address, size);
#endif
    }
}

void OotPspMeRender_DcacheInvalidateRange(const void* address, unsigned int size) {
    if (!OotPspMeRender_OnMe()) {
        sceKernelDcacheInvalidateRange(address, size);
    } else if (!OotPspMeRender_IsUncachedAlias(address) && size != 0) {
        meLibDcacheWritebackInvalidateRange((u32)(uintptr_t)address, size);
    }
}

void OotPspMeRender_DcacheWritebackInvalidateRange(const void* address, unsigned int size) {
    if (!OotPspMeRender_OnMe()) {
        sceKernelDcacheWritebackInvalidateRange(address, size);
    } else if (!OotPspMeRender_IsUncachedAlias(address) && size != 0) {
        meLibDcacheWritebackInvalidateRange((u32)(uintptr_t)address, size);
    }
}

int OotPspMeRender_UpdateStall(int listId, void* cursor) {
    if (!OotPspMeRender_OnMe()) {
        return sceGeListUpdateStallAddr(listId, cursor);
    }
    /* Everything the GE will read is already in RAM: commands are written
     * uncached, and vertex uploads were written back before this call. */
    OOT_PSP_ME_RENDER_SYNC();
    sMailbox->stallList = (uint32_t)listId;
    sMailbox->stallCursor = (uint32_t)(uintptr_t)cursor;
    sMailbox->stallSerial++;
    OOT_PSP_ME_RENDER_SYNC();
    return 0;
}

void OotPspMeRender_Yield(void) {
    if (!OotPspMeRender_OnMe()) {
        return;
    }
    OotPspMeRender_WriteFcsr(sMeAudioFcsr);
    if (OotPspAudioBackend_MeServiceAudio()) {
        sMailbox->audioYields++;
    }
    OotPspMeRender_WriteFcsr(sMeFrameFcsr);
}

static inline void OotPspMeRender_Backoff(void) {
    /* About 1.5 us at 333 MHz without touching the bus (mupen-psp). */
    for (uint32_t i = 0; i < 64; i++) {
        __asm__ volatile("nop; nop; nop; nop; nop; nop; nop; nop");
    }
}

void OotPspMeRender_CallMain(void (*fn)(void* data), void* data, size_t size) {
    if (!OotPspMeRender_OnMe()) {
        fn(data);
        return;
    }
    if (size > sizeof(sServiceData)) {
        OotPspMeRender_Abort(__FILE__, __LINE__);
    }
    if (size != 0) {
        memcpy(sServiceData, data, size);
    }
    /* Publish all renderer state; Allegrex continues the frame from RAM. */
    meLibDcacheWritebackInvalidateAll();
    OOT_PSP_ME_RENDER_SYNC();
    sMailbox->serviceFn = (uint32_t)(uintptr_t)fn;
    OOT_PSP_ME_RENDER_SYNC();
    sMailbox->state = OOT_PSP_ME_RENDER_SERVICE;
    OOT_PSP_ME_RENDER_SYNC();
    while (sMailbox->state == OOT_PSP_ME_RENDER_SERVICE) {
        OotPspMeRender_Yield();
        OotPspMeRender_Backoff();
    }
    /* Allegrex changed renderer state: drop any line cached meanwhile. */
    meLibDcacheWritebackInvalidateAll();
    OOT_PSP_ME_RENDER_SYNC();
    if (size != 0) {
        memcpy(data, sServiceData, size);
    }
}

static void __attribute__((noreturn)) OotPspMeRender_MeFault(uint32_t kind, const char* file, int line,
                                                             const char* expression) {
    sMailbox->faultKind = kind;
    sMailbox->faultFile = (uint32_t)(uintptr_t)file;
    sMailbox->faultLine = (uint32_t)line;
    sMailbox->faultExpression = (uint32_t)(uintptr_t)expression;
    OOT_PSP_ME_RENDER_SYNC();
    /* Return to MePoll: the audio loop keeps running, and Allegrex disables
     * ME rendering when it sees the fault. */
    longjmp(*sMeFaultJump, 1);
}

int OotPspMeRender_Printf(const char* format, ...) {
    va_list args;
    int result;

    if (OotPspMeRender_OnMe()) {
        sMailbox->droppedLogs++;
        return 0;
    }
    va_start(args, format);
    result = vprintf(format, args);
    va_end(args);
    return result;
}

int OotPspMeRender_Puts(const char* text) {
    if (OotPspMeRender_OnMe()) {
        sMailbox->droppedLogs++;
        return 0;
    }
    return puts(text);
}

void OotPspMeRender_Abort(const char* file, int line) {
    if (OotPspMeRender_OnMe() && sMeFaultJump != NULL) {
        OotPspMeRender_MeFault(OOT_PSP_ME_RENDER_FAULT_ABORT, file, line, NULL);
    }
    abort();
}

void OotPspMeRender_AssertFail(const char* expression, const char* file, int line) {
    if (OotPspMeRender_OnMe() && sMeFaultJump != NULL) {
        OotPspMeRender_MeFault(OOT_PSP_ME_RENDER_FAULT_ASSERT, file, line, expression);
    }
    printf("assertion \"%s\" failed: file \"%s\", line %d\n", expression, file, line);
    abort();
}

/* ------------------------------------------------------------------------ */
/* Media Engine worker. */

void OotPspMeRender_MeOnline(void) {
    sMailbox->online = 1;
    OOT_PSP_ME_RENDER_SYNC();
}

void OotPspMeRender_MeOffline(void) {
    sMailbox->online = 0;
    OOT_PSP_ME_RENDER_SYNC();
}

#if OOT_PSP_ME_RENDER && !defined(OOT_PSP_ME_RENDER_TEST)
void gfx_bind_me_api(uintptr_t local, uintptr_t code, uintptr_t size);
extern const uint32_t __oot_render_code[], __oot_render_end[];

/* Keep hot instruction fetches off the shared memory bus. Only the ME
 * executes this copy. Global data, function pointers and external calls
 * continue to refer to the original PRX. Branches are PC-relative, but
 * J/JAL encode the low 28 bits of their target and need rebasing. */
void OotPspMeRender_LoadCode(uint32_t* destination, uint32_t capacity) {
    const uintptr_t source = (uintptr_t)__oot_render_code;
    const uintptr_t size = (uintptr_t)__oot_render_end - source;
    const uintptr_t entry = (uintptr_t)gfx_run_body - source;
    const uintptr_t local = (uintptr_t)destination;
    const uint32_t addressMask = 0x0FFFFFFFU;

    if (size > capacity || entry >= size || (size & 3U) || (local & 0xF0000000U) != 0x80000000U) {
        gOotPspMeRenderMeState.renderBody = gfx_run_body;
        return;
    }
    for (uint32_t i = 0; i < size / sizeof(uint32_t); i++) {
        uint32_t word = __oot_render_code[i];
        const uint32_t opcode = word >> 26;

        if (opcode == 2 || opcode == 3) {
            const uint32_t offset = ((word << 2) & addressMask) - (source & addressMask);

            if (offset < size) {
                word = (word & 0xFC000000U) | (((local + offset) & addressMask) >> 2);
            }
        }
        destination[i] = word;
    }
    meLibDcacheWritebackInvalidateAll();
    OOT_PSP_ME_RENDER_SYNC();
    meLibIcacheInvalidateAll();
    OOT_PSP_ME_RENDER_SYNC();
    gOotPspMeRenderMeState.renderBody = (void (*)(void*))(local + entry);
}
#endif

int OotPspMeRender_MePoll(void) {
    jmp_buf fault;

    if (sMailbox->state != OOT_PSP_ME_RENDER_RUN) {
        return 0;
    }
    /* Allegrex wrote back its whole cache before the handoff. Drop every line
     * the ME cached since the last frame; never write a stale one over newer
     * Allegrex data. ME-owned dirty lines (audio) are written back. */
    meLibDcacheWritebackInvalidateAll();
    OOT_PSP_ME_RENDER_SYNC();
    sMeAudioFcsr = OotPspMeRender_ReadFcsr();
    sMeFrameFcsr = sMailbox->fcsr;
    OotPspMeRender_WriteFcsr(sMeFrameFcsr);
    sMeFaultJump = &fault;
    if (setjmp(fault) == 0) {
        void (*body)(void*) = gOotPspMeRenderMeState.renderBody;

#if OOT_PSP_ME_RENDER && !defined(OOT_PSP_ME_RENDER_TEST)
        if (body && body != gfx_run_body) {
            uintptr_t source = (uintptr_t)__oot_render_code;
            gfx_bind_me_api((uintptr_t)body - ((uintptr_t)gfx_run_body - source), source,
                            (uintptr_t)__oot_render_end - source);
        }
#endif
        (body != NULL ? body : gfx_run_body)((void*)(uintptr_t)sMailbox->commands);
    }
#if OOT_PSP_ME_RENDER && !defined(OOT_PSP_ME_RENDER_TEST)
    gfx_bind_me_api(0, 0, 0);
#endif
    sMeFaultJump = NULL;
    OotPspMeRender_WriteFcsr(sMeAudioFcsr);
    meLibDcacheWritebackInvalidateAll();
    OOT_PSP_ME_RENDER_SYNC();
    sMailbox->state = sMailbox->faultKind != OOT_PSP_ME_RENDER_FAULT_NONE ? OOT_PSP_ME_RENDER_FAULT
                                                                           : OOT_PSP_ME_RENDER_DONE;
    OOT_PSP_ME_RENDER_SYNC();
    return 1;
}

/* ------------------------------------------------------------------------ */
/* Allegrex: render driver thread. */

#define OOT_PSP_ME_RENDER_QUEUE 8U
#define OOT_PSP_ME_RENDER_POLL_US 100
#define OOT_PSP_ME_RENDER_TIMEOUT_US 3000000U
#define OOT_PSP_ME_RENDER_THREAD_PRIORITY 0x1f
#define OOT_PSP_ME_RENDER_THREAD_STACK (256 * 1024)

typedef struct OotPspMeRenderQueued {
    void* task;
    OotPspMeRenderTaskState state;
} OotPspMeRenderQueued;

static OotPspMeRenderQueued sQueue[OOT_PSP_ME_RENDER_QUEUE];
static unsigned int sQueueHead; /* written by the producer */
static unsigned int sQueueTail; /* written by the driver */
static unsigned int sOutstanding;
static SceUID sQueueSema = -1;
static SceUID sDriverThread = -1;
static bool sDriverStarted;
static bool sDisabled;
static uint32_t sScFcsr;
static OotPspMeRenderStats sStats;

static int OotPspMeRender_DriverEntry(SceSize args, void* argp);

static bool OotPspMeRender_EnsureDriver(void) {
    if (sDriverStarted) {
        return sDriverThread >= 0;
    }
    sDriverStarted = true;
    /* The ME renders with Allegrex's FPU control (flush, rounding, traps). */
    sScFcsr = OotPspMeRender_ReadFcsr();
    sQueueSema = sceKernelCreateSema("OOT PSP MeRenderQ", 0, 0, OOT_PSP_ME_RENDER_QUEUE, NULL);
    if (sQueueSema < 0) {
        return false;
    }
    /* Above the game thread (0x20) so ME service calls and GE publication
     * preempt game logic promptly. It sleeps while the ME renders. */
    sDriverThread = sceKernelCreateThread("OOT PSP MeRender", OotPspMeRender_DriverEntry,
                                          OOT_PSP_ME_RENDER_THREAD_PRIORITY, OOT_PSP_ME_RENDER_THREAD_STACK,
                                          PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU, NULL);
    if (sDriverThread < 0 || sceKernelStartThread(sDriverThread, 0, NULL) < 0) {
        if (sDriverThread >= 0) {
            sceKernelDeleteThread(sDriverThread);
        }
        sDriverThread = -1;
        sceKernelDeleteSema(sQueueSema);
        sQueueSema = -1;
        return false;
    }
    return true;
}

void OotPspMeRender_Init(void) {
#if OOT_PSP_ME_RENDER
    /* Once, from the game thread, before any producer can race to it. */
    (void)OotPspMeRender_EnsureDriver();
#endif
}

bool OotPspMeRender_IsActive(void) {
#if OOT_PSP_ME_RENDER
    return !sDisabled && sMailbox->online != 0;
#else
    return false;
#endif
}

static bool OotPspMeRender_OnDriver(void) {
    return sDriverThread >= 0 && sceKernelGetThreadId() == sDriverThread;
}

static void OotPspMeRender_AddOutstanding(int delta) {
    const int interrupts = sceKernelCpuSuspendIntr();
    sOutstanding += delta;
    sceKernelCpuResumeIntr(interrupts);
}

bool OotPspMeRender_Enqueue(void* task, const OotPspMeRenderTaskState* state) {
    OotPspMeRenderQueued* entry;

    if (!OotPspMeRender_IsActive() || !OotPspMeRender_EnsureDriver()) {
        return false;
    }
    /* The game waits for a frame's completion before submitting the next
     * one, so the queue holds a frame plus a few ordered null/JPEG tasks. */
    for (;;) {
        /* Sched_Notify also runs on the audio thread, which drains the same
         * command queue: claim the slot and publish it atomically. */
        const int interrupts = sceKernelCpuSuspendIntr();

        if (sQueueHead - sQueueTail < OOT_PSP_ME_RENDER_QUEUE) {
            entry = &sQueue[sQueueHead % OOT_PSP_ME_RENDER_QUEUE];
            entry->task = task;
            entry->state = *state;
            sOutstanding++;
            sQueueHead++;
            sceKernelCpuResumeIntr(interrupts);
            break;
        }
        sceKernelCpuResumeIntr(interrupts);
        sceKernelDelayThread(OOT_PSP_ME_RENDER_POLL_US);
    }
    sceKernelSignalSema(sQueueSema, 1);
    return true;
}

void OotPspMeRender_WaitIdle(void) {
#if OOT_PSP_ME_RENDER
    if (!sDriverStarted || sDriverThread < 0 || OotPspMeRender_OnDriver()) {
        return;
    }
    while (sOutstanding != 0) {
        sceKernelDelayThread(OOT_PSP_ME_RENDER_POLL_US);
    }
#endif
}

static int OotPspMeRender_DriverEntry(SceSize args, void* argp) {
    (void)args;
    (void)argp;

    for (;;) {
        OotPspMeRenderQueued entry;

        sceKernelWaitSema(sQueueSema, 1, NULL);
        entry = sQueue[sQueueTail % OOT_PSP_ME_RENDER_QUEUE];
        sQueueTail++;
        SchedPsp_ProcessQueuedTask(entry.task, &entry.state);
        OotPspMeRender_AddOutstanding(-1);
    }
    return 0;
}

static void OotPspMeRender_Service(void) {
    void (*fn)(void*) = (void (*)(void*))(uintptr_t)sMailbox->serviceFn;

    /* The ME published its cache; drop Allegrex's copies of renderer lines,
     * run the call, then publish its writes before the ME continues. */
    sceKernelDcacheWritebackInvalidateAll();
    fn(sServiceData);
    sceKernelDcacheWritebackInvalidateAll();
    sStats.serviceCalls++;
    OOT_PSP_ME_RENDER_SYNC();
    sMailbox->state = OOT_PSP_ME_RENDER_RUN;
    OOT_PSP_ME_RENDER_SYNC();
}

static void OotPspMeRender_Disable(const char* reason) {
    const char* file = (const char*)(uintptr_t)sMailbox->faultFile;
    const char* expression = (const char*)(uintptr_t)sMailbox->faultExpression;

    sDisabled = true;
    printf("oot-psp ME render disabled: %s (kind=%u %s:%u %s); rendering on the main CPU\n", reason,
           (unsigned)sMailbox->faultKind, file != NULL ? file : "?", (unsigned)sMailbox->faultLine,
           expression != NULL ? expression : "");
}

void OotPspMeRender_ExecuteBody(void* commands) {
    uint32_t start;
    uint32_t stallSerial;

    if (!OotPspMeRender_IsActive() || !OotPspMeRender_OnDriver()) {
        gfx_run_body(commands);
        return;
    }
    start = sceKernelGetSystemTimeLow();
    stallSerial = sMailbox->stallSerial;
    sMailbox->commands = (uint32_t)(uintptr_t)commands;
    sMailbox->fcsr = sScFcsr;
    sMailbox->faultKind = OOT_PSP_ME_RENDER_FAULT_NONE;
    /* Publish the display list and everything the game wrote this tick. */
    sceKernelDcacheWritebackInvalidateAll();
    OOT_PSP_ME_RENDER_SYNC();
    sMailbox->state = OOT_PSP_ME_RENDER_RUN;
    OOT_PSP_ME_RENDER_SYNC();

    for (;;) {
        const uint32_t state = sMailbox->state;
        const uint32_t serial = sMailbox->stallSerial;

        if (serial != stallSerial) {
            stallSerial = serial;
            sceGeListUpdateStallAddr((int)sMailbox->stallList, (void*)(uintptr_t)sMailbox->stallCursor);
            sStats.stallUpdates++;
        }
        if (state == OOT_PSP_ME_RENDER_DONE || state == OOT_PSP_ME_RENDER_FAULT) {
            break;
        }
        if (state == OOT_PSP_ME_RENDER_SERVICE) {
            OotPspMeRender_Service();
            continue;
        }
        if (sceKernelGetSystemTimeLow() - start >= OOT_PSP_ME_RENDER_TIMEOUT_US) {
            OotPspMeRender_Disable("frame timed out");
            return;
        }
        sceKernelDelayThread(OOT_PSP_ME_RENDER_POLL_US);
    }
    /* Read renderer state the ME left in RAM, not stale cached copies. */
    sceKernelDcacheWritebackInvalidateAll();
    if (sMailbox->state == OOT_PSP_ME_RENDER_FAULT) {
        OotPspMeRender_Disable("renderer stopped");
    }
    sMailbox->state = OOT_PSP_ME_RENDER_IDLE;
    sStats.frames++;
    sStats.meUsec += sceKernelGetSystemTimeLow() - start;
}

void OotPspMeRender_GetStats(OotPspMeRenderStats* out) {
    *out = sStats;
    out->droppedLogs = sMailbox->droppedLogs;
    out->audioYields = sMailbox->audioYields;
}
