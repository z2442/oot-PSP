/* Scheduler for the PC port. As on the PSP, graphics tasks are executed
 * synchronously when the game notifies the scheduler: render, pace to the N64
 * VI rate (60 Hz / updateRate), present, then signal completion. */

#include "sched.h"
#include "array_count.h"
#include "attributes.h"
#include "segmented_address.h"
#include "oot_psp_frame_interpolation.h"
#include "oot_psp_renderer.h"
#include "oot_pc_platform.h"
#include "oot_pc_video.h"
#include "oot_texture_animation.h"

#include <string.h>

#define OOT_PC_VI_RATE_HZ 60U

static uint64_t sNextPresentUsec;
static int sPacingStarted;

static u32 OotPcSched_GetUpdateRate(const OSScTask* task) {
    if (task->framebuffer != NULL && task->framebuffer->updateRate > 0) {
        return (u32)task->framebuffer->updateRate;
    }
    return 1;
}

/* Keep 60 Hz replay deadlines anchored to simulation time. A costly pass
 * can consume the next interpolation slot, but the final pose of every
 * game tick must always be rendered. Rebase after a long stall. */
static int OotPcSched_Pace(u32 updateRate, u32 pass, u32 passes) {
    const uint64_t now = OotPc_GetMicroseconds();
    const uint64_t interval = (1000000ULL * updateRate) / (OOT_PC_VI_RATE_HZ * passes);

    if (!sPacingStarted) {
        sNextPresentUsec = now;
        sPacingStarted = true;
    } else if (now > sNextPresentUsec + interval * passes) {
        /* After a long load, resume on the current tick's final pose. */
        sNextPresentUsec = now - interval * (passes - pass - 1);
    }
    if (now < sNextPresentUsec) {
        OotPc_SleepMicroseconds(sNextPresentUsec - now);
    } else if (passes == 1) {
        sNextPresentUsec = now;
    } else if (pass + 1 < passes && now >= sNextPresentUsec + interval) {
        sNextPresentUsec += interval;
        return 0;
    }
    sNextPresentUsec += interval;
    return 1;
}

/* As sched_psp.c: at 60 FPS a tick that lasts updateRate VI periods is
 * presented updateRate times, each pass replaying the same display list with
 * matrices interpolated between the previous and current tick. Game logic
 * still runs once per tick. */
static void OotPcSched_ProcessGfxTask(OSScTask* task) {
    const int presents = (task->flags & OS_SC_SWAPBUFFER) && task->framebuffer != NULL;
    const u32 updateRate = OotPcSched_GetUpdateRate(task);
    unsigned int interpolationCurrent;
    unsigned int interpolationPrevious;
    int interpolationValid;
    u32 passes;
    u32 pass;

    OotPspFrameInterpolation_CaptureRender(&interpolationCurrent, &interpolationPrevious, &interpolationValid);
    passes = (presents && OotPspVideo_GetFrameRate() == 60 && interpolationValid) ? updateRate : 1;
    OotPspRenderer_SetTaskSegments(gSegments);
    OotPspFrameInterpolation_BindRender(interpolationCurrent, interpolationPrevious, interpolationValid);
    for (pass = 0; pass < passes; pass++) {
        if (presents && !gOotPcOptions.noPacing && !OotPcSched_Pace(updateRate, pass, passes)) {
            continue;
        }
        OotPspFrameInterpolation_SetFraction((float)(pass + 1) / (float)passes);
        OotTexture_AnimateTextures(pass + 1, passes);
        OotPspRenderer_RenderTask(&task->list);
    }
    OotPspFrameInterpolation_SetFraction(1.0f);
    if (presents) {
        osViSwapBuffer(task->framebuffer->swapBuffer);
        OotPcAudio_OnPresent(updateRate);
    }
}

void Sched_Notify(Scheduler* sc) {
    OSScTask* task;

    if (sc == NULL) {
        return;
    }
    while (osRecvMesg(&sc->cmdQueue, (OSMesg*)&task, OS_MESG_NOBLOCK) == 0) {
        if (task == NULL) {
            continue;
        }
        if (task->list.t.type == M_GFXTASK) {
            OotPcSched_ProcessGfxTask(task);
        }
        if (task->msgQueue != NULL) {
            osSendMesg(task->msgQueue, task->msg, OS_MESG_NOBLOCK);
        }
    }
}

void Sched_Init(Scheduler* sc, UNUSED void* stack, UNUSED OSPri priority, UNUSED u8 viModeType,
                UNUSED UNK_TYPE arg4, UNUSED IrqMgr* irqMgr) {
    if (sc == NULL) {
        return;
    }
    memset(sc, 0, sizeof(*sc));
    osCreateMesgQueue(&sc->interruptQueue, sc->interruptMsgBuf, ARRAY_COUNT(sc->interruptMsgBuf));
    osCreateMesgQueue(&sc->cmdQueue, sc->cmdMsgBuf, ARRAY_COUNT(sc->cmdMsgBuf));
    sc->retraceCount = 1;
    sc->isFirstSwap = true;
    sPacingStarted = false;
}

void Sched_FlushTaskQueue(void) {
}
