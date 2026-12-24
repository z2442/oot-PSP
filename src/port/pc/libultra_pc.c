/* libultra services for the PC port: message queues, timers, clocks, PI DMA and
 * the controller/VI/AI entry points the shared game code calls. Modelled on
 * src/port/psp/libultra_psp.c, with real blocking queues (SDL mutex/condvar). */

#include "ultra64.h"
#include "attributes.h"
#include "oot_psp_asset_loader.h"
#include "oot_psp_audio_backend.h"
#include "oot_pc_input.h"
#include "oot_pc_platform.h"
#ifdef TARGET_VITA
#include "port/vita/thread_affinity.h"
#endif

#include <SDL2/SDL.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define OOT_PC_MAX_TIMERS 32

typedef struct OotPcTimerSlot {
    OSTimer* timer;
    OSMesgQueue* mq;
    OSMesg msg;
    uint64_t dueUsec;
    uint64_t intervalUsec;
    int active;
} OotPcTimerSlot;

s32 osTvType = OS_TV_NTSC;
s32 osResetType = 0;
s32 osRomType = 0;
s32 osCicId = 0;
void* osRomBase = NULL;

static SDL_mutex* sQueueLock;
static SDL_cond* sQueueChanged;
static SDL_mutex* sTimerLock;
static SDL_cond* sTimerChanged;
static SDL_Thread* sTimerThread;
static volatile int sTimerThreadRunning;
static OotPcTimerSlot sTimerSlots[OOT_PC_MAX_TIMERS];
static uint64_t sClockStartCounter;
static uint64_t sClockFrequency;
static u32 sIntMask = OS_IM_ALL;
static OSPiHandle sCartHandle;

/* --- Clocks --- */

uint64_t OotPc_GetMicroseconds(void) {
    uint64_t ticks = SDL_GetPerformanceCounter() - sClockStartCounter;

    return (ticks / sClockFrequency) * 1000000ULL + ((ticks % sClockFrequency) * 1000000ULL) / sClockFrequency;
}

void OotPc_SleepMicroseconds(uint64_t usec) {
#ifdef TARGET_VITA
    /* The kernel accepts microseconds. Sleep through the sub-ms tail. */
    while (usec) {
        unsigned int delay = usec > 1000000 ? 1000000 : (unsigned int)usec;
        sceKernelDelayThread(delay);
        usec -= delay;
    }
#else
    uint64_t end = OotPc_GetMicroseconds() + usec;

    /* SDL_Delay has millisecond granularity; finish the tail with yields. */
    if (usec >= 2000) {
        SDL_Delay((Uint32)((usec - 1000) / 1000));
    }
    while (OotPc_GetMicroseconds() < end) {
        SDL_Delay(0);
    }
#endif
}

OSTime osGetTime(void) {
    return OS_USEC_TO_CYCLES(OotPc_GetMicroseconds());
}

void osSetTime(UNUSED OSTime time) {
}

u32 osGetCount(void) {
    return (u32)osGetTime();
}

/* --- Message queues --- */

void osCreateMesgQueue(OSMesgQueue* mq, OSMesg* msgBuf, s32 count) {
    if (mq == NULL) {
        return;
    }
    mq->mtqueue = NULL;
    mq->fullqueue = NULL;
    mq->validCount = 0;
    mq->first = 0;
    mq->msgCount = count;
    mq->msg = msgBuf;
}

static s32 OotPc_QueueUsable(OSMesgQueue* mq) {
    return mq != NULL && mq->msg != NULL && mq->msgCount > 0;
}

s32 osSendMesg(OSMesgQueue* mq, OSMesg msg, s32 flag) {
    if (!OotPc_QueueUsable(mq)) {
        return -1;
    }
    SDL_LockMutex(sQueueLock);
    while (MQ_IS_FULL(mq)) {
        if (flag == OS_MESG_NOBLOCK) {
            SDL_UnlockMutex(sQueueLock);
            return -1;
        }
        SDL_CondWait(sQueueChanged, sQueueLock);
    }
    mq->msg[(mq->first + mq->validCount) % mq->msgCount] = msg;
    mq->validCount++;
    SDL_CondBroadcast(sQueueChanged);
    SDL_UnlockMutex(sQueueLock);
    return 0;
}

s32 osJamMesg(OSMesgQueue* mq, OSMesg msg, s32 flag) {
    if (!OotPc_QueueUsable(mq)) {
        return -1;
    }
    SDL_LockMutex(sQueueLock);
    while (MQ_IS_FULL(mq)) {
        if (flag == OS_MESG_NOBLOCK) {
            SDL_UnlockMutex(sQueueLock);
            return -1;
        }
        SDL_CondWait(sQueueChanged, sQueueLock);
    }
    mq->first = (mq->first + mq->msgCount - 1) % mq->msgCount;
    mq->msg[mq->first] = msg;
    mq->validCount++;
    SDL_CondBroadcast(sQueueChanged);
    SDL_UnlockMutex(sQueueLock);
    return 0;
}

s32 osRecvMesg(OSMesgQueue* mq, OSMesg* msg, s32 flag) {
    if (!OotPc_QueueUsable(mq)) {
        return -1;
    }
    SDL_LockMutex(sQueueLock);
    while (MQ_IS_EMPTY(mq)) {
        if (flag == OS_MESG_NOBLOCK) {
            SDL_UnlockMutex(sQueueLock);
            return -1;
        }
        SDL_CondWait(sQueueChanged, sQueueLock);
    }
    if (msg != NULL) {
        *msg = mq->msg[mq->first];
    }
    mq->first = (mq->first + 1) % mq->msgCount;
    mq->validCount--;
    SDL_CondBroadcast(sQueueChanged);
    SDL_UnlockMutex(sQueueLock);
    return 0;
}

void osSetEventMesg(UNUSED OSEvent e, UNUSED OSMesgQueue* mq, UNUSED OSMesg msg) {
}

/* --- Timers: one service thread for every OSTimer --- */

static int OotPc_TimerThread(UNUSED void* arg) {
#ifdef TARGET_VITA
    OotVita_SetThreadCore(SCE_KERNEL_CPU_MASK_USER_2);
#endif
    SDL_LockMutex(sTimerLock);
    while (sTimerThreadRunning) {
        uint64_t now = OotPc_GetMicroseconds();
        uint64_t nextDue = now + 100000;
        size_t i;

        for (i = 0; i < OOT_PC_MAX_TIMERS; i++) {
            OotPcTimerSlot* slot = &sTimerSlots[i];

            if (!slot->active) {
                continue;
            }
            if (slot->dueUsec <= now) {
                OSMesgQueue* mq = slot->mq;
                OSMesg msg = slot->msg;

                if (slot->intervalUsec != 0) {
                    slot->dueUsec += slot->intervalUsec;
                    if (slot->dueUsec <= now) {
                        slot->dueUsec = now + slot->intervalUsec;
                    }
                } else {
                    slot->active = false;
                    slot->timer = NULL;
                }
                /* Queues take their own lock; never hold the timer lock across it. */
                SDL_UnlockMutex(sTimerLock);
                osSendMesg(mq, msg, OS_MESG_NOBLOCK);
                SDL_LockMutex(sTimerLock);
                now = OotPc_GetMicroseconds();
            }
            if (slot->active && slot->dueUsec < nextDue) {
                nextDue = slot->dueUsec;
            }
        }
        if (nextDue > now) {
            uint64_t waitMs = (nextDue - now + 999) / 1000;

            SDL_CondWaitTimeout(sTimerChanged, sTimerLock, (Uint32)(waitMs > 100 ? 100 : waitMs));
        }
    }
    SDL_UnlockMutex(sTimerLock);
    return 0;
}

s32 osSetTimer(OSTimer* timer, OSTime countdown, OSTime interval, OSMesgQueue* mq, OSMesg msg) {
    OotPcTimerSlot* slot = NULL;
    size_t i;

    if (timer == NULL) {
        return -1;
    }
    SDL_LockMutex(sTimerLock);
    for (i = 0; i < OOT_PC_MAX_TIMERS; i++) {
        if (sTimerSlots[i].active && sTimerSlots[i].timer == timer) {
            slot = &sTimerSlots[i];
            break;
        }
    }
    for (i = 0; slot == NULL && i < OOT_PC_MAX_TIMERS; i++) {
        if (!sTimerSlots[i].active) {
            slot = &sTimerSlots[i];
        }
    }
    if (slot == NULL) {
        SDL_UnlockMutex(sTimerLock);
        osSyncPrintf("oot-pc out of timer slots\n");
        return -1;
    }
    timer->value = countdown;
    timer->interval = interval;
    timer->mq = mq;
    timer->msg = msg;
    slot->timer = timer;
    slot->mq = mq;
    slot->msg = msg;
    slot->dueUsec = OotPc_GetMicroseconds() + OS_CYCLES_TO_USEC(countdown);
    slot->intervalUsec = OS_CYCLES_TO_USEC(interval);
    slot->active = true;
    SDL_CondSignal(sTimerChanged);
    SDL_UnlockMutex(sTimerLock);
    return 0;
}

s32 osStopTimer(OSTimer* timer) {
    s32 result = -1;
    size_t i;

    SDL_LockMutex(sTimerLock);
    for (i = 0; i < OOT_PC_MAX_TIMERS; i++) {
        if (sTimerSlots[i].active && sTimerSlots[i].timer == timer) {
            memset(&sTimerSlots[i], 0, sizeof(sTimerSlots[i]));
            result = 0;
        }
    }
    SDL_UnlockMutex(sTimerLock);
    return result;
}

/* --- Initialization --- */

void OotPcUltra_Init(void) {
    sClockFrequency = SDL_GetPerformanceFrequency();
    sClockStartCounter = SDL_GetPerformanceCounter();
    sQueueLock = SDL_CreateMutex();
    sQueueChanged = SDL_CreateCond();
    sTimerLock = SDL_CreateMutex();
    sTimerChanged = SDL_CreateCond();
    sTimerThreadRunning = true;
    sTimerThread = SDL_CreateThread(OotPc_TimerThread, "oot-timer", NULL);
}

void OotPcUltra_Shutdown(void) {
    if (sTimerThread != NULL) {
        SDL_LockMutex(sTimerLock);
        sTimerThreadRunning = false;
        SDL_CondSignal(sTimerChanged);
        SDL_UnlockMutex(sTimerLock);
        SDL_WaitThread(sTimerThread, NULL);
        sTimerThread = NULL;
    }
}

/* --- Debug output --- */

void osSyncPrintf(const char* fmt, ...) {
    va_list args;

    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
}

/* --- Interrupts and caches: nothing to do on a host CPU --- */

OSIntMask osGetIntMask(void) {
    return sIntMask;
}

OSIntMask osSetIntMask(OSIntMask mask) {
    OSIntMask prev = sIntMask;

    sIntMask = mask;
    return prev;
}

void osWritebackDCache(UNUSED void* vaddr, UNUSED s32 nbytes) {
}

void osInvalDCache(UNUSED void* vaddr, UNUSED s32 nbytes) {
}

void osWritebackDCacheAll(void) {
}

void osInvalICache(UNUSED void* vaddr, UNUSED s32 nbytes) {
}

/* --- PI: device addresses below 4 GiB are asset handles/ROM addresses --- */

static void OotPc_DeviceRead(void* ram, uintptr_t devAddr, size_t size) {
    if (ram == NULL || size == 0) {
        return;
    }
    if (devAddr < OOT_PC_LOW_ADDRESS_LIMIT) {
        if (OotPsp_AssetRead(ram, devAddr, size) != OOT_PSP_ASSET_READ_OK) {
            osSyncPrintf("oot-pc PI read failed dev=%08lx size=%lu\n", (unsigned long)devAddr, (unsigned long)size);
            memset(ram, 0, size);
        }
    } else {
        memcpy(ram, (const void*)devAddr, size);
    }
}

OSPiHandle* osCartRomInit(void) {
    memset(&sCartHandle, 0, sizeof(sCartHandle));
    sCartHandle.type = DEVICE_TYPE_CART;
    return &sCartHandle;
}

OSPiHandle* osDriveRomInit(void) {
    return &sCartHandle;
}

s32 osEPiStartDma(UNUSED OSPiHandle* handle, OSIoMesg* mb, UNUSED s32 direction) {
    if (mb == NULL) {
        return -1;
    }
    OotPc_DeviceRead(mb->dramAddr, mb->devAddr, mb->size);
    if (mb->hdr.retQueue != NULL) {
        osSendMesg(mb->hdr.retQueue, mb, OS_MESG_NOBLOCK);
    }
    return 0;
}

/* --- Controllers: state comes from oot_pc_input.c --- */

static OSContPad sControllerPads[MAXCONTROLLERS];

s32 osContStartReadData(UNUSED OSMesgQueue* mq) {
    OotPcInput_ReadPads(sControllerPads, MAXCONTROLLERS);
    return 0;
}

void osContGetReadData(OSContPad* contData) {
    if (contData != NULL) {
        memcpy(contData, sControllerPads, sizeof(sControllerPads));
    }
}

/* --- VI --- */

static void* sCurrentFramebuffer;

void osViSwapBuffer(void* frameBufPtr) {
    sCurrentFramebuffer = frameBufPtr;
}

void* osViGetCurrentFramebuffer(void) {
    return sCurrentFramebuffer;
}

void* osViGetNextFramebuffer(void) {
    return sCurrentFramebuffer;
}

/* --- AI: audio output is driven by the PC audio backend (oot_pc_audio.c) --- */

s32 osAiSetFrequency(u32 frequency) {
    return OotPspAudioBackend_SetFrequency(frequency);
}

u32 osAiGetLength(void) {
    return OotPspAudioBackend_GetLength();
}
