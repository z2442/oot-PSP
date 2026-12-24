#ifndef OOT_PC_PLATFORM_H
#define OOT_PC_PLATFORM_H

/* Internal interfaces of the PC platform layer (src/port/pc). */

#include <stddef.h>
#include <stdint.h>

/* --- Memory model (oot_pc_memory.c) ---
 * Every pointer the game holds lives at or above 4 GiB, so any value below
 * 2^32 is unambiguously a segmented address (0x0S......) or an asset handle
 * (0x2.......). macOS reserves the low 4 GiB via __PAGEZERO.
 * On Windows, OotPcMemory_ReserveLowAddressSpace() claims all free address
 * space below 4 GiB before the game thread starts; anything allocated after
 * it (thread stacks, heap growth, VirtualAlloc) lands high. */
#ifdef TARGET_VITA
/* Vita user memory starts above segmented addresses and ROM handles. */
#define OOT_PC_LOW_ADDRESS_LIMIT 0x80000000U
#else
#define OOT_PC_LOW_ADDRESS_LIMIT 0x100000000ULL
#endif

void OotPcMemory_ReserveLowAddressSpace(void);
/* Zeroed, page-aligned memory guaranteed to be above 4 GiB. */
void* OotPcMemory_AllocHigh(size_t size);
void OotPcMemory_FreeHigh(void* ptr);
/* True when ptr satisfies the memory model (debug checks). */
int OotPcMemory_IsHigh(const void* ptr);
/* Registers the game's system heap (mutable storage, for the renderer). */
void OotPcMemory_SetSystemHeap(void* start, size_t size);

/* --- Timing (libultra_pc.c) --- */
uint64_t OotPc_GetMicroseconds(void);
void OotPc_SleepMicroseconds(uint64_t usec);

/* --- Paths (oot_pc_main.c) --- */
/* Directory containing the executable, without a trailing separator. */
const char* OotPc_GetBaseDir(void);
/* Joins OotPc_GetBaseDir() and relative into buffer; returns buffer. */
const char* OotPc_ResolvePath(const char* relative, char* buffer, size_t bufferSize);

/* --- Game services (oot_pc_game.c) --- */
void OotPcGame_Init(void);
/* Reports message (stderr, and a message box with a window) and exits. */
__attribute__((noreturn)) void OotPc_Fatal(const char* message);
/* Set when the user closes the window; the game loop exits at the next tick. */
extern volatile int gOotPcQuitRequested;

/* --- Audio (oot_pc_audio.c) --- */
void OotPcAudio_Init(void);
void OotPcAudio_OnPresent(uint32_t updateRate);
void OotPcAudio_Shutdown(void);

/* --- libultra services (libultra_pc.c) --- */
void OotPcUltra_Init(void);
void OotPcUltra_Shutdown(void);

/* --- Headless/debug options (oot_pc_main.c) --- */
typedef struct OotPcOptions {
    int headless;        /* no window, no pacing: run game logic only */
    uint32_t maxFrames;  /* stop after this many game ticks (0 = unlimited) */
    int noPacing;        /* run ticks as fast as possible */
    uint32_t dumpFrames[16]; /* rendered frames to save as BMP (--dump-frame N) */
    uint32_t dumpFrameCount;
    int noAudio;         /* do not open an audio device (--no-audio, --headless) */
    const char* audioDumpPath; /* write the audio output to a WAV file, one frame's worth per presented frame */
    uint32_t menuAtFrame;      /* open the home menu at this tick (--menu-at N) */
    const char* menuScript;    /* scripted home menu input (--menu-keys) */
} OotPcOptions;
extern OotPcOptions gOotPcOptions;

#endif
