#ifndef OOT_VITA_THREAD_AFFINITY_H
#define OOT_VITA_THREAD_AFFINITY_H

#include <psp2/kernel/cpu.h>
#include <psp2/kernel/threadmgr/thread.h>

/* Set affinity inside each SDL worker, using the kernel's thread ID.
 * If the preferred core is unavailable, let the scheduler pick a user core. */
static inline void OotVita_SetThreadCore(int mask) {
    SceUID thread = sceKernelGetThreadId();

    if (thread >= 0 && sceKernelChangeThreadCpuAffinityMask(thread, mask) < 0) {
        sceKernelChangeThreadCpuAffinityMask(thread, SCE_KERNEL_CPU_MASK_USER_ALL);
    }
}

#endif
