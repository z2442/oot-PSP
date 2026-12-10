#ifndef OOT_PC_AUDIO_SHIM_H
#define OOT_PC_AUDIO_SHIM_H

/*
 * PC stand-ins for the PSP Media Engine and cache APIs that the shared audio
 * synthesis code uses. PC has no ME and its caches are coherent, so the
 * worker check is always false and cache maintenance does nothing.
 */

#include <stdint.h>

static inline int OotPspMe_IsWorker(void) {
    return 0;
}

static inline void OotPcAudioShim_NoCacheOp(const void* address, uint32_t size) {
    (void)address;
    (void)size;
}

#define sceKernelDcacheInvalidateRange(address, size) OotPcAudioShim_NoCacheOp((address), (size))
#define sceKernelDcacheWritebackRange(address, size) OotPcAudioShim_NoCacheOp((address), (size))
#define meLibDcacheInvalidateRange(address, size) OotPcAudioShim_NoCacheOp((const void*)(uintptr_t)(address), (size))
#define meLibDcacheWritebackRange(address, size) OotPcAudioShim_NoCacheOp((const void*)(uintptr_t)(address), (size))
#define meLibSync() ((void)0)

#endif
