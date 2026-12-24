/* PC audio backend.
 *
 * The shared audio engine runs as on the PSP: a producer thread calls
 * AudioThread_Update, which processes sequences and then hands the synthesis
 * step to OotPspAudioBackend_SubmitSynthesis. On PC that builds the ABI
 * command list, runs it through the portable C mixer (oot_psp_mixer.c, the
 * RSP audio microcode in C) and appends the PCM to a ring buffer. SDL's audio
 * callback drains the ring at the game's own sample rate; SDL converts to the
 * device rate.
 *
 * With --dump-audio the device is not opened. Instead each presented frame
 * consumes exactly the samples that frame lasts and writes them to a WAV
 * file, so captures are deterministic and independent of wall-clock time. */

#include "attributes.h"
#include "audio.h"
#include "oot_psp_audio_backend.h"
#include "oot_psp_mixer.h"
#include "oot_pc_platform.h"
#ifdef TARGET_VITA
#include "port/vita/thread_affinity.h"
#endif

#include <SDL2/SDL.h>
#include <stdio.h>
#include <string.h>

#define OOT_PC_AUDIO_CHANNELS 2
#define OOT_PC_AUDIO_FRAME_BYTES (OOT_PC_AUDIO_CHANNELS * sizeof(s16))
#define OOT_PC_AUDIO_RING_FRAMES 16384
#define OOT_PC_AUDIO_RING_MASK (OOT_PC_AUDIO_RING_FRAMES - 1)
#define OOT_PC_AUDIO_DEVICE_FRAMES 512
#define OOT_PC_AUDIO_DEFAULT_FREQUENCY 32000
/* Ring level the producer keeps topped up: a few audio updates beyond the
 * device buffer. Only frames above this are reported to osAiGetLength, so the
 * game's own buffer-length control stays near its nominal size. */
#define OOT_PC_AUDIO_TARGET_FRAMES 1536
#define OOT_PC_AUDIO_EXTERNAL_POOL_SIZE (4 * 1024 * 1024)

void Audio_Init(void);
void Audio_InitSound(void);
void AudioLoad_SetDmaHandler(DmaHandler callback);
void AudioThread_InitExternalPool(void* ramAddr, u32 size);
AudioTask* AudioThread_Update(void);
Acmd* AudioSynth_BuildCommandList(Acmd* cmdStart, s32* cmdCnt, s16* aiStart, s32 aiBufLen);
s32 DmaMgr_AudioDmaHandler(OSPiHandle* pihandle, OSIoMesg* mb, s32 direction);

static s16 sRing[OOT_PC_AUDIO_RING_FRAMES * OOT_PC_AUDIO_CHANNELS];
static SDL_atomic_t sReadPos;
static SDL_atomic_t sWritePos;
static SDL_atomic_t sRunning;
static SDL_Thread* sProducerThread;
#ifdef TARGET_VITA
static SDL_sem* sRefill;
static bool sOutputNeedsAffinity;
#endif
static SDL_mutex* sUpdateLock;
static SDL_AudioDeviceID sDevice;
static u32 sFrequency = OOT_PC_AUDIO_DEFAULT_FREQUENCY;
static int sInitialized;
static u8 sExternalPool[OOT_PC_AUDIO_EXTERNAL_POOL_SIZE] __attribute__((aligned(16)));

static FILE* sDumpFile;
static u32 sDumpFrames;
static u32 sDumpFraction;

static u32 OotPcAudio_BufferedFrames(void) {
    return (u32)(SDL_AtomicGet(&sWritePos) - SDL_AtomicGet(&sReadPos)) & OOT_PC_AUDIO_RING_MASK;
}

static u32 OotPcAudio_FreeFrames(void) {
    return (OOT_PC_AUDIO_RING_FRAMES - 1) - OotPcAudio_BufferedFrames();
}

static void OotPcAudio_Write(const s16* samples, u32 frames) {
    u32 writePos = (u32)SDL_AtomicGet(&sWritePos);
    u32 freeFrames = OotPcAudio_FreeFrames();

    if (frames > freeFrames) {
        frames = freeFrames;
    }
    while (frames != 0) {
        u32 todo = OOT_PC_AUDIO_RING_FRAMES - writePos;

        if (todo > frames) {
            todo = frames;
        }
        memcpy(&sRing[writePos * OOT_PC_AUDIO_CHANNELS], samples, todo * OOT_PC_AUDIO_FRAME_BYTES);
        samples += todo * OOT_PC_AUDIO_CHANNELS;
        frames -= todo;
        writePos = (writePos + todo) & OOT_PC_AUDIO_RING_MASK;
    }
    SDL_AtomicSet(&sWritePos, (int)writePos);
}

/* Copies up to `frames` frames out of the ring, padding an underrun with
 * silence. Returns the number of real frames read. */
static u32 OotPcAudio_Read(s16* out, u32 frames) {
    u32 readPos = (u32)SDL_AtomicGet(&sReadPos);
    u32 available = OotPcAudio_BufferedFrames();
    u32 read = frames < available ? frames : available;
    u32 remaining = read;

    while (remaining != 0) {
        u32 todo = OOT_PC_AUDIO_RING_FRAMES - readPos;

        if (todo > remaining) {
            todo = remaining;
        }
        memcpy(out, &sRing[readPos * OOT_PC_AUDIO_CHANNELS], todo * OOT_PC_AUDIO_FRAME_BYTES);
        out += todo * OOT_PC_AUDIO_CHANNELS;
        remaining -= todo;
        readPos = (readPos + todo) & OOT_PC_AUDIO_RING_MASK;
    }
    SDL_AtomicSet(&sReadPos, (int)readPos);
    if (read < frames) {
        memset(out, 0, (frames - read) * OOT_PC_AUDIO_FRAME_BYTES);
    }
    return read;
}

static void SDLCALL OotPcAudio_Callback(UNUSED void* userdata, Uint8* stream, int len) {
#ifdef TARGET_VITA
    if (sOutputNeedsAffinity) {
        OotVita_SetThreadCore(SCE_KERNEL_CPU_MASK_USER_2);
        sOutputNeedsAffinity = false;
    }
#endif
    OotPcAudio_Read((s16*)stream, (u32)len / OOT_PC_AUDIO_FRAME_BYTES);
#ifdef TARGET_VITA
    /* Never wait on the mixer from the device thread. */
    if (sRefill && OotPcAudio_BufferedFrames() < OOT_PC_AUDIO_TARGET_FRAMES) {
        SDL_SemPost(sRefill);
    }
#endif
}

/* Runs one audio update if the ring has room for the largest buffer the
 * update may produce. Returns false when the ring is full. */
static int OotPcAudio_TryUpdate(void) {
    u32 reserve = gAudioCtx.audioBufferParameters.maxAiBufferLength;

    if (reserve == 0 || reserve >= OOT_PC_AUDIO_RING_FRAMES) {
        reserve = OOT_PC_AUDIO_RING_FRAMES / 4;
    }
    if (OotPcAudio_FreeFrames() < reserve) {
        return false;
    }
    SDL_LockMutex(sUpdateLock);
    AudioThread_Update();
    SDL_UnlockMutex(sUpdateLock);
    return true;
}

static void OotPcAudio_FillTo(u32 targetFrames, u32 maxUpdates) {
    u32 updates = 0;

    while (updates < maxUpdates && OotPcAudio_BufferedFrames() < targetFrames) {
        if (!OotPcAudio_TryUpdate()) {
            break;
        }
        updates++;
    }
}

static int OotPcAudio_ProducerThread(UNUSED void* arg) {
    SDL_SetThreadPriority(SDL_THREAD_PRIORITY_HIGH);
#ifdef TARGET_VITA
    OotVita_SetThreadCore(SCE_KERNEL_CPU_MASK_USER_1);
#endif
    while (SDL_AtomicGet(&sRunning)) {
        if (OotPcAudio_BufferedFrames() < OOT_PC_AUDIO_TARGET_FRAMES) {
            OotPcAudio_FillTo(OOT_PC_AUDIO_TARGET_FRAMES, 4);
        } else {
#ifdef TARGET_VITA
            /* A callback consumes roughly 16 ms. The timeout also covers
             * device changes and a missed signal without polling every ms. */
            if (sRefill && SDL_SemWaitTimeout(sRefill, 20) >= 0) {
                continue;
            }
#endif
            SDL_Delay(1);
        }
    }
    return 0;
}

static void OotPcAudio_CloseDevice(void) {
    if (sDevice != 0) {
        SDL_CloseAudioDevice(sDevice);
        sDevice = 0;
    }
}

static int OotPcAudio_OpenDevice(u32 frequency) {
    SDL_AudioSpec want;
    SDL_AudioSpec have;

    SDL_zero(want);
    want.freq = (int)frequency;
    want.format = AUDIO_S16SYS;
    want.channels = OOT_PC_AUDIO_CHANNELS;
    want.samples = OOT_PC_AUDIO_DEVICE_FRAMES;
    want.callback = OotPcAudio_Callback;

    /* No allowed changes: SDL converts the game's rate and format to the
     * device for us. */
    sDevice = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (sDevice == 0) {
        fprintf(stderr, "oot-pc audio: SDL_OpenAudioDevice failed: %s\n", SDL_GetError());
        return false;
    }
#ifdef TARGET_VITA
    /* SDL may create a new output thread on a sample rate change. */
    sOutputNeedsAffinity = true;
#endif
    SDL_PauseAudioDevice(sDevice, 0);
    return true;
}

static void OotPcAudio_WriteWavHeader(FILE* file, u32 frames) {
    u32 dataBytes = frames * OOT_PC_AUDIO_FRAME_BYTES;
    u32 byteRate = sFrequency * OOT_PC_AUDIO_FRAME_BYTES;
    u8 header[44];

    memcpy(header + 0, "RIFF", 4);
    *(u32*)(header + 4) = 36 + dataBytes;
    memcpy(header + 8, "WAVEfmt ", 8);
    *(u32*)(header + 16) = 16;
    *(u16*)(header + 20) = 1;
    *(u16*)(header + 22) = OOT_PC_AUDIO_CHANNELS;
    *(u32*)(header + 24) = sFrequency;
    *(u32*)(header + 28) = byteRate;
    *(u16*)(header + 32) = OOT_PC_AUDIO_FRAME_BYTES;
    *(u16*)(header + 34) = 16;
    memcpy(header + 36, "data", 4);
    *(u32*)(header + 40) = dataBytes;
    fseek(file, 0, SEEK_SET);
    fwrite(header, 1, sizeof(header), file);
    fseek(file, 0, SEEK_END);
}

/* --- Backend API used by the shared audio engine --- */

void OotPspAudioBackend_WaitForCommands(void) {
    /* Synthesis completes synchronously inside SubmitSynthesis. */
}

void OotPspAudioBackend_SubmitSynthesis(Acmd* cmdList, s16* aiBuffer, s32 aiFrames) {
    s32 cmdCount = 0;

    if (cmdList == NULL || aiBuffer == NULL || aiFrames <= 0) {
        return;
    }
    AudioSynth_BuildCommandList(cmdList, &cmdCount, aiBuffer, aiFrames);
    OotPspMixer_ExecuteCommandList(cmdList, cmdCount);
    OotPcAudio_Write(aiBuffer, (u32)aiFrames);
}

s32 OotPspAudioBackend_Queue(const void* buf, u32 size) {
    u32 frames = size / OOT_PC_AUDIO_FRAME_BYTES;

    if (buf == NULL || frames == 0) {
        return 0;
    }
    if (frames > OotPcAudio_FreeFrames()) {
        return -1;
    }
    OotPcAudio_Write(buf, frames);
    return 0;
}

s32 OotPspAudioBackend_SetFrequency(u32 frequency) {
    if (frequency == 0) {
        return -1;
    }
    if (frequency != sFrequency) {
        sFrequency = frequency;
        if (sDevice != 0) {
            /* Called from the audio update (heap reset), so the producer is
             * not inside the callback's critical section. */
            OotPcAudio_CloseDevice();
            OotPcAudio_OpenDevice(frequency);
        }
    }
    return (s32)frequency;
}

u32 OotPspAudioBackend_GetLength(void) {
    u32 buffered = OotPcAudio_BufferedFrames();

    if (buffered <= OOT_PC_AUDIO_TARGET_FRAMES) {
        return 0;
    }
    return (buffered - OOT_PC_AUDIO_TARGET_FRAMES) * OOT_PC_AUDIO_FRAME_BYTES;
}

/* Native soundfont structures for one font (load.c builds them on PC). The
 * same font always needs the same size, so its buffer is reused whenever the
 * font is reloaded, like the cache slot the N64 relocates in place. */
#define OOT_PC_AUDIO_MAX_FONTS 64
static void* sFontArenas[OOT_PC_AUDIO_MAX_FONTS];
static size_t sFontArenaSizes[OOT_PC_AUDIO_MAX_FONTS];

void* OotPcAudio_GetFontArena(s32 fontId, size_t size) {
    if (fontId < 0 || fontId >= OOT_PC_AUDIO_MAX_FONTS) {
        return NULL;
    }
    if (sFontArenaSizes[fontId] < size) {
        SDL_free(sFontArenas[fontId]);
        sFontArenas[fontId] = SDL_malloc(size);
        sFontArenaSizes[fontId] = sFontArenas[fontId] != NULL ? size : 0;
    }
    if (sFontArenas[fontId] != NULL) {
        memset(sFontArenas[fontId], 0, size);
    }
    return sFontArenas[fontId];
}

/* --- Port entry points --- */

void OotPcAudio_Init(void) {
    if (sInitialized) {
        return;
    }
    sInitialized = true;
    SDL_AtomicSet(&sReadPos, 0);
    SDL_AtomicSet(&sWritePos, 0);
    sUpdateLock = SDL_CreateMutex();

    AudioLoad_SetDmaHandler(DmaMgr_AudioDmaHandler);
    AudioThread_InitExternalPool(sExternalPool, sizeof(sExternalPool));
    Audio_Init();
    Audio_InitSound();

    if (gOotPcOptions.audioDumpPath != NULL) {
        sDumpFile = fopen(gOotPcOptions.audioDumpPath, "wb");
        if (sDumpFile == NULL) {
            fprintf(stderr, "oot-pc audio: cannot write %s\n", gOotPcOptions.audioDumpPath);
        } else {
            OotPcAudio_WriteWavHeader(sDumpFile, 0);
        }
        /* Driven by OotPcAudio_OnPresent instead of a thread and a device. */
        return;
    }
    if (gOotPcOptions.noAudio) {
        return;
    }
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "oot-pc audio: SDL audio init failed: %s\n", SDL_GetError());
        return;
    }
    OotPcAudio_FillTo(OOT_PC_AUDIO_TARGET_FRAMES, 8);
#ifdef TARGET_VITA
    sRefill = SDL_CreateSemaphore(0);
#endif
    if (!OotPcAudio_OpenDevice(sFrequency)) {
        return;
    }
    SDL_AtomicSet(&sRunning, 1);
    sProducerThread = SDL_CreateThread(OotPcAudio_ProducerThread, "oot-audio", NULL);
    if (!sProducerThread) {
        SDL_AtomicSet(&sRunning, 0);
        OotPcAudio_CloseDevice();
    }
}

/* Called once per presented frame. Only the --dump-audio capture uses it:
 * it consumes the samples one frame of `updateRate` VI periods lasts. */
void OotPcAudio_OnPresent(uint32_t updateRate) {
    s16 buffer[2048 * OOT_PC_AUDIO_CHANNELS];
    u32 frames;
    u64 scaled;

    if (sDumpFile == NULL) {
        return;
    }
    scaled = (u64)sFrequency * updateRate + sDumpFraction;
    frames = (u32)(scaled / 60);
    sDumpFraction = (u32)(scaled % 60);

    while (frames != 0) {
        u32 todo = frames < 2048 ? frames : 2048;

        OotPcAudio_FillTo(todo, 16);
        OotPcAudio_Read(buffer, todo);
        fwrite(buffer, OOT_PC_AUDIO_FRAME_BYTES, todo, sDumpFile);
        sDumpFrames += todo;
        frames -= todo;
    }
}

void OotPcAudio_Shutdown(void) {
    if (sProducerThread != NULL) {
        SDL_AtomicSet(&sRunning, 0);
#ifdef TARGET_VITA
        if (sRefill) {
            SDL_SemPost(sRefill);
        }
#endif
        SDL_WaitThread(sProducerThread, NULL);
        sProducerThread = NULL;
    }
    OotPcAudio_CloseDevice();
#ifdef TARGET_VITA
    if (sRefill) {
        SDL_DestroySemaphore(sRefill);
        sRefill = NULL;
    }
#endif
    if (sDumpFile != NULL) {
        OotPcAudio_WriteWavHeader(sDumpFile, sDumpFrames);
        fclose(sDumpFile);
        sDumpFile = NULL;
        printf("oot-pc audio: wrote %u frames at %u Hz to %s\n", (unsigned)sDumpFrames, (unsigned)sFrequency,
               gOotPcOptions.audioDumpPath);
    }
}
