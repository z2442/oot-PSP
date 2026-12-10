#ifndef ULTRA64_CONVERT_H
#define ULTRA64_CONVERT_H

#define OS_CLOCK_RATE           62500000LL
#define OS_CPU_COUNTER          (OS_CLOCK_RATE*3/4)

#define OS_NSEC_TO_CYCLES(n)    (((u64)(n)*(OS_CPU_COUNTER/15625000LL))/(1000000000LL/15625000LL))
#define OS_USEC_TO_CYCLES(n)    (((u64)(n)*(OS_CPU_COUNTER/15625LL))/(1000000LL/15625LL))
#define OS_CYCLES_TO_NSEC(c)    (((u64)(c)*(1000000000LL/15625000LL))/(OS_CPU_COUNTER/15625000LL))
#define OS_CYCLES_TO_USEC(c)    (((u64)(c)*(1000000LL/15625LL))/(OS_CPU_COUNTER/15625LL))

#if PLATFORM_PC
/* 64-bit PC: KSEG0 "physical" addresses are host pointers. KSEG1 is only used
 * for device addresses such as SRAM (0xA8000000), which keep their N64 values. */
#define OS_K0_TO_PHYSICAL(x)    ((uintptr_t)(x))
#define OS_K1_TO_PHYSICAL(x)    ((u32)(uintptr_t)(x) - 0xA0000000U)

#define OS_PHYSICAL_TO_K0(x)    ((void*)(uintptr_t)(x))
#define OS_PHYSICAL_TO_K1(x)    ((void*)(uintptr_t)((u32)(x) + 0xA0000000U))
#else
#define OS_K0_TO_PHYSICAL(x)    (u32)(((char*)(x)-0x80000000))
#define OS_K1_TO_PHYSICAL(x)    (u32)(((char*)(x)-0xA0000000))

#define OS_PHYSICAL_TO_K0(x)    (void*)(((u32)(x)+0x80000000))
#define OS_PHYSICAL_TO_K1(x)    (void*)(((u32)(x)+0xA0000000))
#endif

u32 osVirtualToPhysical(void* vaddr);

#endif
