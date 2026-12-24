/* PC memory model: keep every game pointer at or above 4 GiB (see oot_pc_platform.h). */

#include "oot_pc_platform.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(TARGET_VITA)
#include <malloc.h>
#else
#include <sys/mman.h>
#ifdef __APPLE__
#include <pthread.h>
#endif
#endif

void OotPcMemory_ReserveLowAddressSpace(void) {
#ifdef _WIN32
    SYSTEM_INFO info;
    uintptr_t address;
    uintptr_t granularity;
    size_t reservedBytes = 0;
    unsigned int regions = 0;

    GetSystemInfo(&info);
    granularity = info.dwAllocationGranularity;
    address = (uintptr_t)info.lpMinimumApplicationAddress;

    /* Reserve (not commit) each free region; reservations cost no memory. */
    while (address < OOT_PC_LOW_ADDRESS_LIMIT) {
        MEMORY_BASIC_INFORMATION mbi;
        uintptr_t regionEnd;

        if (VirtualQuery((void*)address, &mbi, sizeof(mbi)) == 0) {
            break;
        }
        regionEnd = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (mbi.State == MEM_FREE) {
            uintptr_t start = (address + granularity - 1) & ~(granularity - 1);
            uintptr_t end = regionEnd < OOT_PC_LOW_ADDRESS_LIMIT ? regionEnd : OOT_PC_LOW_ADDRESS_LIMIT;

            if (end > start && VirtualAlloc((void*)start, end - start, MEM_RESERVE, PAGE_NOACCESS) != NULL) {
                reservedBytes += end - start;
                regions++;
            }
        }
        if (regionEnd <= address) {
            break;
        }
        address = regionEnd;
    }
    printf("oot-pc reserved %u low regions (%llu MiB below 4 GiB)\n", regions,
           (unsigned long long)(reservedBytes >> 20));
#endif
}

void* OotPcMemory_AllocHigh(size_t size) {
#ifdef _WIN32
    void* ptr = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT | MEM_TOP_DOWN, PAGE_READWRITE);

    if (ptr != NULL && !OotPcMemory_IsHigh(ptr)) {
        VirtualFree(ptr, 0, MEM_RELEASE);
        return NULL;
    }
    return ptr;
#elif defined(TARGET_VITA)
    void* ptr = memalign(4096, size);
    return ptr ? memset(ptr, 0, size) : NULL;
#else
    void* ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    return ptr == MAP_FAILED ? NULL : ptr;
#endif
}

void OotPcMemory_FreeHigh(void* ptr) {
#ifdef _WIN32
    if (ptr != NULL) {
        VirtualFree(ptr, 0, MEM_RELEASE);
    }
#elif defined(TARGET_VITA)
    free(ptr);
#else
    (void)ptr;
#endif
}

int OotPcMemory_IsHigh(const void* ptr) {
    return (uintptr_t)ptr >= OOT_PC_LOW_ADDRESS_LIMIT;
}

/* ------------------------------------------------------------------------ */
/* Storage classification for the renderer (oot_psp_compat.h): the PSP keeps
 * mutable game data in .bss, its system heap and thread stacks. Display lists
 * and textures there are dynamic; data elsewhere is static or asset-backed. */

static uintptr_t sSystemHeapStart;
static uintptr_t sSystemHeapEnd;

void OotPcMemory_SetSystemHeap(void* start, size_t size) {
    sSystemHeapStart = (uintptr_t)start;
    sSystemHeapEnd = (uintptr_t)start + size;
}

static int OotPcMemory_RangeWithin(uintptr_t start, uintptr_t end, uintptr_t rangeStart, uintptr_t rangeEnd) {
    return start >= rangeStart && end <= rangeEnd;
}

int OotPsp_IsSystemHeapRange(const void* ptr, size_t size) {
    const uintptr_t start = (uintptr_t)ptr;

    if (ptr == NULL || size == 0 || start + size < start) {
        return 0;
    }
    return OotPcMemory_RangeWithin(start, start + size, sSystemHeapStart, sSystemHeapEnd);
}

#ifdef _WIN32
extern char __bss_start__[];
extern char __bss_end__[];
#elif defined(__APPLE__)
extern char sBssStart[] __asm("section$start$__DATA$__bss");
extern char sBssEnd[] __asm("section$end$__DATA$__bss");
extern char sCommonStart[] __asm("section$start$__DATA$__common");
extern char sCommonEnd[] __asm("section$end$__DATA$__common");
#endif

int OotPsp_IsRuntimeByteRange(const void* ptr, size_t size) {
    const uintptr_t start = (uintptr_t)ptr;
    const uintptr_t end = start + size;

    if (ptr == NULL || size == 0 || end < start) {
        return 0;
    }
    if (OotPcMemory_RangeWithin(start, end, sSystemHeapStart, sSystemHeapEnd)) {
        return 1;
    }
#ifdef _WIN32
    if (OotPcMemory_RangeWithin(start, end, (uintptr_t)__bss_start__, (uintptr_t)__bss_end__)) {
        return 1;
    }
    {
        ULONG_PTR low;
        ULONG_PTR high;

        GetCurrentThreadStackLimits(&low, &high);
        if (OotPcMemory_RangeWithin(start, end, low, high)) {
            return 1;
        }
    }
#elif defined(TARGET_VITA)
    extern char __bss_start__[], __bss_end__[];
    return OotPcMemory_RangeWithin(start, end, (uintptr_t)__bss_start__, (uintptr_t)__bss_end__);
#elif defined(__APPLE__)
    pthread_t thread = pthread_self();
    uintptr_t top = (uintptr_t)pthread_get_stackaddr_np(thread);

    return OotPcMemory_RangeWithin(start, end, (uintptr_t)sBssStart, (uintptr_t)sBssEnd) ||
           OotPcMemory_RangeWithin(start, end, (uintptr_t)sCommonStart, (uintptr_t)sCommonEnd) ||
           OotPcMemory_RangeWithin(start, end, top - pthread_get_stacksize_np(thread), top);
#endif
    return 0;
}

void* OotPsp_MemcpyVfpu(void* dst, const void* src, size_t size) {
    return memcpy(dst, src, size);
}
