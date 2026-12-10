/* Game-facing services of the PC port: the replacements for the N64 system
 * threads and managers (DMA, pad, SRAM, fault, framebuffers, segments) that
 * src/port/psp/oot_psp_game.c provides on the PSP. */

#include "audio.h"
#include "audiomgr.h"
#include "array_count.h"
#include "console_logo_state.h"
#include "controller.h"
#include "debug.h"
#include "dma.h"
#include "fault.h"
#include "file_select_state.h"
#include "gfx.h"
#include "irqmgr.h"
#include "letterbox.h"
#include "libc64/malloc.h"
#include "libu64/runtime.h"
#include "map_select_state.h"
#include "padmgr.h"
#include "play_state.h"
#include "prenmi_buff.h"
#include "region.h"
#include "regs.h"
#include "save.h"
#include "sched.h"
#include "scene.h"
#include "segmented_address.h"
#include "setup_state.h"
#include "speed_meter.h"
#include "sram.h"
#include "ss_sram.h"
#include "sys_cfb.h"
#include "thread.h"
#include "title_setup_state.h"
#include "z_game_dlftbls.h"
#include "oot_psp_asset_loader.h"
#include "oot_pc_platform.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#define OOT_PC_SYSTEM_HEAP_SIZE (32U * 1024U * 1024U)
#define OOT_PC_SAVE_PATH "oot-pc-save.bin"

s32 gScreenWidth = SCREEN_WIDTH;
s32 gScreenHeight = SCREEN_HEIGHT;
u32 gSystemHeapSize = 0;
Scheduler gScheduler;
PadMgr gPadMgr;
IrqMgr gIrqMgr;
PreNmiBuff* gAppNmiBufferPtr = NULL;
uintptr_t gSegments[NUM_SEGMENTS];
s32 gCurrentRegion = REGION_US;
volatile int gOotPcQuitRequested;

volatile OSTime gAudioThreadUpdateTimeTotalPerGfxTask = 0;
volatile OSTime gGfxTaskSentToNextReadyMinusAudioThreadUpdateTime = 0;
volatile OSTime gRSPAudioTimeTotal = 0;
volatile OSTime gRSPGfxTimeTotal = 0;
volatile OSTime gRDPTimeTotal = 0;
volatile OSTime gGraphUpdatePeriod = 0;
volatile OSTime gAudioThreadUpdateTimeStart = 0;
volatile OSTime gAudioThreadUpdateTimeAcc = 0;
volatile OSTime gRSPAudioTimeAcc = 0;
volatile OSTime gRSPGfxTimeAcc = 0;
volatile OSTime gRSPOtherTimeAcc = 0;
volatile OSTime D_8016A578 = 0;
volatile OSTime gRDPTimeAcc = 0;

u32 gDmaMgrVerbose = 0;
size_t gDmaMgrDmaBuffSize = DMAMGR_DEFAULT_BUFSIZE;
float qNaN0x10000 = __builtin_nanf("");
Mtx D_01000000 = gdSPDefMtx(1.0f, 0.0f, 0.0f, 0.0f,
                            0.0f, 1.0f, 0.0f, 0.0f,
                            0.0f, 0.0f, 1.0f, 0.0f,
                            0.0f, 0.0f, 0.0f, 1.0f);

#define DEFINE_ENTRANCE(_0, sceneId, spawn, continueBgm, displayTitleCard, endTransType, startTransType) \
    { sceneId, spawn,                                                                                    \
      (((continueBgm) ? ENTRANCE_INFO_CONTINUE_BGM_FLAG : 0) |                                           \
       ((displayTitleCard) ? ENTRANCE_INFO_DISPLAY_TITLE_CARD_FLAG : 0) |                                \
       (((endTransType) << ENTRANCE_INFO_END_TRANS_TYPE_SHIFT) & ENTRANCE_INFO_END_TRANS_TYPE_MASK) |    \
       (((startTransType) << ENTRANCE_INFO_START_TRANS_TYPE_SHIFT) & ENTRANCE_INFO_START_TRANS_TYPE_MASK)) },

EntranceInfo gEntranceTable[ENTR_MAX] = {
#include "tables/entrance_table.h"
};

#undef DEFINE_ENTRANCE

/* Game states are linked into the executable; no overlay loading. */
GameStateOverlay gGameStateOverlayTable[GAMESTATE_ID_MAX] = {
    [GAMESTATE_SETUP] = { NULL, ROM_FILE_UNSET, NULL, NULL, NULL, Setup_Init, Setup_Destroy, NULL, NULL, 0,
                          sizeof(SetupState) },
    [GAMESTATE_MAP_SELECT] = { NULL, ROM_FILE_UNSET, NULL, NULL, NULL, MapSelect_Init, NULL, NULL, NULL, 0,
                               sizeof(GameState) },
    [GAMESTATE_CONSOLE_LOGO] = { NULL, ROM_FILE_UNSET, NULL, NULL, NULL, ConsoleLogo_Init, ConsoleLogo_Destroy, NULL,
                                 NULL, 0, sizeof(ConsoleLogoState) },
    [GAMESTATE_PLAY] = { NULL, ROM_FILE_UNSET, NULL, NULL, NULL, Play_Init, Play_Destroy, NULL, NULL, 0,
                         sizeof(PlayState) },
    [GAMESTATE_TITLE_SETUP] = { NULL, ROM_FILE_UNSET, NULL, NULL, NULL, TitleSetup_Init, TitleSetup_Destroy, NULL,
                                NULL, 0, sizeof(TitleSetupState) },
    [GAMESTATE_FILE_SELECT] = { NULL, ROM_FILE_UNSET, NULL, NULL, NULL, FileSelect_Init, NULL, NULL, NULL, 0,
                                sizeof(GameState) },
};

static RegEditor sRegEditor;
RegEditor* gRegEditor = &sRegEditor;

static PreNmiBuff sPreNmiBuffer;
static u8* sSystemHeap;
static u8 sSram[SRAM_SIZE] __attribute__((aligned(16)));
static u16 sFramebuffers[2][SCREEN_HEIGHT][SCREEN_WIDTH] __attribute__((aligned(64)));
u16 D_0E000000[SCREEN_HEIGHT * SCREEN_WIDTH] __attribute__((aligned(64)));
u16 D_0F000000[SCREEN_HEIGHT * SCREEN_WIDTH] __attribute__((aligned(64)));
static uintptr_t sSysCfbFbPtr[2];
static uintptr_t sSysCfbEnd;

/* --- Save data: SRAM is mirrored to a file next to the executable --- */

static void OotPc_LoadSram(void) {
    char path[1024];
    FILE* f = fopen(OotPc_ResolvePath(OOT_PC_SAVE_PATH, path, sizeof(path)), "rb");
    size_t read;

    memset(sSram, 0, sizeof(sSram));
    if (f == NULL) {
        osSyncPrintf("oot-pc no save file at %s\n", path);
        return;
    }
    read = fread(sSram, 1, sizeof(sSram), f);
    fclose(f);
    osSyncPrintf("oot-pc save loaded %s (%lu bytes)\n", path, (unsigned long)read);
}

static void OotPc_FlushSram(void) {
    char path[1024];
    char tempPath[1040];
    FILE* f;

    OotPc_ResolvePath(OOT_PC_SAVE_PATH, path, sizeof(path));
    snprintf(tempPath, sizeof(tempPath), "%s.tmp", path);
    f = fopen(tempPath, "wb");
    if (f == NULL) {
        osSyncPrintf("oot-pc save open failed %s\n", tempPath);
        return;
    }
    if (fwrite(sSram, 1, sizeof(sSram), f) != sizeof(sSram) || fclose(f) != 0) {
        osSyncPrintf("oot-pc save write failed %s\n", tempPath);
        remove(tempPath);
        return;
    }
#ifdef _WIN32
    if (!MoveFileExA(tempPath, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        osSyncPrintf("oot-pc save rename failed %s\n", path);
    }
#else
    rename(tempPath, path);
#endif
}

void SsSram_ReadWrite(s32 addr, void* dramAddr, size_t size, s32 direction) {
    uintptr_t base = OS_K1_TO_PHYSICAL(0xA8000000);
    uintptr_t offset;

    if (dramAddr == NULL || (uintptr_t)(u32)addr < base) {
        return;
    }
    offset = (uintptr_t)(u32)addr - base;
    if (offset >= sizeof(sSram)) {
        return;
    }
    if (size > sizeof(sSram) - offset) {
        size = sizeof(sSram) - offset;
    }
    if (direction == OS_READ) {
        memcpy(dramAddr, &sSram[offset], size);
    } else {
        memcpy(&sSram[offset], dramAddr, size);
        OotPc_FlushSram();
    }
}

/* --- Segmented addresses ---
 * Game memory is above 4 GiB (oot_pc_memory.c), so a value below 0x10000000
 * with a nonzero segment number is always a segmented address. */

static void OotPc_LogUnmappedSegment(uintptr_t addr) {
    static int sCount;

    if (sCount < 16) {
        osSyncPrintf("oot-pc unmapped segment addr=%08lx\n", (unsigned long)addr);
    }
    sCount++;
}

void* SegmentedToVirtualCompat(uintptr_t addr) {
    u32 segment;

    if (addr == 0 || addr >= 0x10000000U) {
        return (void*)addr;
    }
    segment = SEGMENT_NUMBER(addr);
    if (segment == 0) {
        return (void*)addr;
    }
    if (gSegments[segment] != 0) {
        return (void*)(gSegments[segment] + SEGMENT_OFFSET(addr));
    }
    OotPc_LogUnmappedSegment(addr);
    return NULL;
}

void* SegmentedToVirtualExplicit(uintptr_t addr) {
    return SegmentedToVirtualCompat(addr);
}

/* --- Registers, framebuffers --- */

void Regs_Init(void) {
    memset(&sRegEditor, 0, sizeof(sRegEditor));
    R_UPDATE_RATE = 1;
    R_PAUSE_BG_PRERENDER_STATE = PAUSE_BG_PRERENDER_OFF;
    R_GRAPH_TASKSET00_FLAGS = 0;
    R_ENABLE_FB_FILTER = 0;
}

void SysCfb_Init(UNUSED s32 n64dd) {
    memset(sFramebuffers, 0, sizeof(sFramebuffers));
    sSysCfbFbPtr[0] = (uintptr_t)&sFramebuffers[0][0][0];
    sSysCfbFbPtr[1] = (uintptr_t)&sFramebuffers[1][0][0];
    sSysCfbEnd = (uintptr_t)&sFramebuffers[ARRAY_COUNT(sFramebuffers)];
}

void SysCfb_Reset(void) {
    sSysCfbFbPtr[0] = 0;
    sSysCfbFbPtr[1] = 0;
    sSysCfbEnd = 0;
}

void* SysCfb_GetFbPtr(s32 idx) {
    if (idx < 0 || idx >= ARRAY_COUNT(sSysCfbFbPtr)) {
        return NULL;
    }
    return (void*)sSysCfbFbPtr[idx];
}

void* SysCfb_GetFbEnd(void) {
    return (void*)sSysCfbEnd;
}

/* --- DMA: the whole asset image is in memory --- */

static void OotPc_DmaRead(void* ram, uintptr_t vrom, size_t size) {
    if (size == 0) {
        return;
    }
    if (vrom >= OOT_PC_LOW_ADDRESS_LIMIT) {
        /* Resident data linked into the executable. */
        memcpy(ram, (const void*)vrom, size);
        return;
    }
    if (OotPsp_AssetRead(ram, vrom, size) != OOT_PSP_ASSET_READ_OK) {
        osSyncPrintf("oot-pc dma failed ram=%p vrom=%08lx size=%lu\n", ram, (unsigned long)vrom,
                     (unsigned long)size);
        Fault_AddHungupAndCrash(__FILE__, __LINE__);
    }
}

void DmaMgr_Init(void) {
}

s32 DmaMgr_RequestAsync(DmaRequest* req, void* ram, uintptr_t vrom, size_t size, UNUSED u32 unk5, OSMesgQueue* queue,
                        OSMesg msg) {
    OotPc_DmaRead(ram, vrom, size);
    if (req != NULL) {
        req->dramAddr = ram;
        req->vromAddr = vrom;
        req->size = size;
        req->notifyQueue = queue;
        req->notifyMsg = msg;
    }
    if (queue != NULL) {
        osSendMesg(queue, msg, OS_MESG_NOBLOCK);
    }
    return 0;
}

s32 DmaMgr_RequestSync(void* ram, uintptr_t vrom, size_t size) {
    OotPc_DmaRead(ram, vrom, size);
    return 0;
}

s32 DmaMgr_DmaRomToRam(uintptr_t rom, void* ram, size_t size) {
    OotPc_DmaRead(ram, rom, size);
    return 0;
}

void DmaMgr_DmaFromDriveRom(void* ram, uintptr_t rom, size_t size) {
    OotPc_DmaRead(ram, rom, size);
}

s32 DmaMgr_AudioDmaHandler(UNUSED OSPiHandle* pihandle, OSIoMesg* mb, UNUSED s32 direction) {
    if (mb == NULL) {
        return -1;
    }
    OotPc_DmaRead(mb->dramAddr, mb->devAddr, mb->size);
    if (mb->hdr.retQueue != NULL) {
        osSendMesg(mb->hdr.retQueue, mb, OS_MESG_NOBLOCK);
    }
    return 0;
}

/* --- Controller manager --- */

void PadMgr_RequestPadData(PadMgr* padMgr, Input* inputs, UNUSED s32 gameRequest) {
    OSContPad pads[MAXCONTROLLERS];
    Input* input = &inputs[0];

    osContStartReadData(NULL);
    osContGetReadData(pads);

    input->prev = padMgr->inputs[0].cur;
    input->cur = pads[0];
    input->press.button = (input->cur.button ^ input->prev.button) & input->cur.button;
    input->press.stick_x = input->cur.stick_x - input->prev.stick_x;
    input->press.stick_y = input->cur.stick_y - input->prev.stick_y;
    input->rel.button = (input->cur.button ^ input->prev.button) & input->prev.button;
    input->rel.stick_x = input->cur.stick_x;
    input->rel.stick_y = input->cur.stick_y;

    memset(&inputs[1], 0, sizeof(Input) * (MAXCONTROLLERS - 1));
    padMgr->inputs[0] = *input;
    padMgr->validCtrlrsMask = 1;
    padMgr->ctrlrIsConnected[0] = true;
    padMgr->nControllers = 1;
}

void PadMgr_RumbleStop(UNUSED PadMgr* padMgr) {
}

void PadMgr_RumbleReset(PadMgr* padMgr) {
    s32 i;

    for (i = 0; i < ARRAY_COUNT(padMgr->rumbleEnable); i++) {
        padMgr->rumbleEnable[i] = 0;
        padMgr->rumbleTimer[i] = 0;
    }
}

void PadMgr_RumbleSetSingle(PadMgr* padMgr, u32 port, u32 rumble) {
    if (port < ARRAY_COUNT(padMgr->rumbleEnable)) {
        padMgr->rumbleEnable[port] = rumble != 0;
    }
}

void PadMgr_RumbleSet(PadMgr* padMgr, u8* enable) {
    s32 i;

    if (enable != NULL) {
        for (i = 0; i < ARRAY_COUNT(padMgr->rumbleEnable); i++) {
            padMgr->rumbleEnable[i] = enable[i];
        }
    }
}

/* --- Debug displays (no-ops, as on the PSP) --- */

void SpeedMeter_Init(SpeedMeter* this) {
    memset(this, 0, sizeof(*this));
}

void SpeedMeter_Destroy(UNUSED SpeedMeter* this) {
}

void SpeedMeter_DrawTimeEntries(UNUSED SpeedMeter* this, UNUSED GraphicsContext* gfxCtx) {
}

void SpeedMeter_DrawAllocEntries(UNUSED SpeedMeter* meter, UNUSED GraphicsContext* gfxCtx, UNUSED GameState* state) {
}

void Debug_DrawText(UNUSED GraphicsContext* gfxCtx) {
}

/* --- Faults: report and exit --- */

NORETURN void OotPc_Fatal(const char* message) {
    fprintf(stderr, "%s\n", message);
    fflush(stdout);
    fflush(stderr);
#ifdef _WIN32
    if (!gOotPcOptions.headless) {
        MessageBoxA(NULL, message, "Ocarina of Time (PC) - fatal error", MB_OK | MB_ICONERROR);
    }
#endif
    exit(1);
}

void LogUtils_HungupThread(const char* name, int line) {
    Fault_AddHungupAndCrash(name, line);
}

void LogUtils_ResetHungup(void) {
}

void Fault_Init(void) {
}

void Fault_AddClient(FaultClient* client, void* callback, void* arg0, void* arg1) {
    if (client != NULL) {
        client->callback = callback;
        client->arg0 = arg0;
        client->arg1 = arg1;
    }
}

void Fault_RemoveClient(FaultClient* client) {
    if (client != NULL) {
        client->callback = NULL;
        client->arg0 = NULL;
        client->arg1 = NULL;
    }
}

NORETURN void oot_psp_assert(const char* assertion, const char* file, int line) {
    char msg[512];

    snprintf(msg, sizeof(msg), "Assertion failed: %s (%s:%d)", assertion != NULL ? assertion : "(null)",
             file != NULL ? file : "(null)", line);
    OotPc_Fatal(msg);
}

s32 Fault_Printf(const char* fmt, ...) {
    char buf[512];
    va_list args;
    s32 written;

    va_start(args, fmt);
    written = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (written >= 0) {
        osSyncPrintf("%s", buf);
    }
    return written;
}

void Fault_SetFontColor(UNUSED u16 color) {
}

void Fault_SetCursor(UNUSED s32 x, UNUSED s32 y) {
}

void Fault_SetCharPad(UNUSED s8 padW, UNUSED s8 padH) {
}

NORETURN void Fault_AddHungupAndCrashImpl(const char* exp1, const char* exp2) {
    char msg[512];

    snprintf(msg, sizeof(msg), "Fault: %s %s", exp1 != NULL ? exp1 : "(null)", exp2 != NULL ? exp2 : "(null)");
    OotPc_Fatal(msg);
}

NORETURN void Fault_AddHungupAndCrash(const char* file, int line) {
    char msg[512];

    snprintf(msg, sizeof(msg), "Fault at %s:%d", file != NULL ? file : "(null)", line);
    OotPc_Fatal(msg);
}

/* --- Startup --- */

void OotPcGame_Init(void) {
    memset(&gScheduler, 0, sizeof(gScheduler));
    memset(&gPadMgr, 0, sizeof(gPadMgr));
    memset(&gIrqMgr, 0, sizeof(gIrqMgr));
    memset(gSegments, 0, sizeof(gSegments));

    if (!OotPcMemory_IsHigh(sFramebuffers) || !OotPcMemory_IsHigh(&gSegments)) {
        OotPc_Fatal("The executable was loaded below 4 GiB; the PC port requires a high image base.");
    }
    sSystemHeap = OotPcMemory_AllocHigh(OOT_PC_SYSTEM_HEAP_SIZE);
    if (sSystemHeap == NULL) {
        OotPc_Fatal("Could not allocate the game heap.");
    }
    OotPcMemory_SetSystemHeap(sSystemHeap, OOT_PC_SYSTEM_HEAP_SIZE);

    gCurrentRegion = REGION_US;
    SaveContext_Init();
    OotPc_LoadSram();
    gAppNmiBufferPtr = &sPreNmiBuffer;
    PreNmiBuff_Init(gAppNmiBufferPtr);

    SysCfb_Init(0);
    osViSwapBuffer(SysCfb_GetFbPtr(0));

    gSystemHeapSize = OOT_PC_SYSTEM_HEAP_SIZE;
    Runtime_Init(sSystemHeap, gSystemHeapSize);
    Regs_Init();
    Letterbox_Init();

    gPadMgr.validCtrlrsMask = 1;
    gPadMgr.ctrlrIsConnected[0] = true;
    gPadMgr.nControllers = 1;

    Sched_Init(&gScheduler, NULL, THREAD_PRI_SCHED, 0, 0, &gIrqMgr);
    OotPcAudio_Init();
}
