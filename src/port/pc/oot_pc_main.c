/* Entry point of the PC port.
 *
 *   oot-pc.exe [--headless] [--frames N] [--no-pacing] [--dump-frame N]... [--no-audio]
 *              [--dump-audio out.wav] [--menu-at N [--menu-keys udlrabxe]]
 *
 * Esc (or a controller's Back button) opens the home menu.
 *
 * On Windows, main() reserves the address space below 4 GiB (oot_pc_platform.h) and then
 * runs the whole game, including SDL, on a thread created afterwards so its
 * stack and every later allocation are high. */

#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>

#include "attributes.h"
#include "console_logo_state.h"
#include "fault.h"
#include "file_select_state.h"
#include "game.h"
#include "gfx.h"
#include "libc64/malloc.h"
#include "map_select_state.h"
#include "play_state.h"
#include "save.h"
#include "setup_state.h"
#include "title_setup_state.h"
#include "oot_pc_asset_loader.h"
#include "oot_pc_home_menu.h"
#include "oot_pc_input.h"
#include "oot_pc_platform.h"
#ifdef TARGET_VITA
#include "port/vita/thread_affinity.h"
#endif
#include "oot_pc_renderer.h"
#include "oot_pc_video.h"
#include "player.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#ifdef TARGET_VITA
#define OOT_PC_GAME_THREAD_STACK_SIZE (2 * 1024 * 1024)
#else
#define OOT_PC_GAME_THREAD_STACK_SIZE (16 * 1024 * 1024)
#endif

void Graph_Init(GraphicsContext* gfxCtx);
void Graph_Destroy(GraphicsContext* gfxCtx);
void Graph_Update(GraphicsContext* gfxCtx, GameState* gameState);

OotPcOptions gOotPcOptions;

#ifdef TARGET_VITA
#include <sys/stat.h>
#include "oot_pc_overlay.h"
unsigned int _newlib_heap_size_user = 160 * 1024 * 1024;
#endif

static char sBaseDir[1024];
static SDL_Window* sWindow;
static int sExitCode;

#ifdef _WIN32
static HANDLE sGameThreadHandle;
static volatile uint32_t sProgressCounter;

static void OotPc_DumpStack(const char* reason, CONTEXT* ctx) {
    uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    const uintptr_t* sp = (const uintptr_t*)ctx->Rsp;
    int found = 0;
    int i;

    fprintf(stderr, "oot-pc %s: pc exe+0x%llx\n", reason, (unsigned long long)(ctx->Rip - base));
    for (i = 0; i < 4096 && found < 24; i++) {
        MEMORY_BASIC_INFORMATION mbi;

        if (VirtualQuery(&sp[i], &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) {
            break;
        }
        if (sp[i] > base && sp[i] < base + 0x4000000) {
            fprintf(stderr, "oot-pc %s:   stack exe+0x%llx\n", reason, (unsigned long long)(sp[i] - base));
            found++;
        }
    }
}

/* Reports where the game thread is when no frame completes for 5 seconds. */
static int OotPc_Watchdog(UNUSED void* arg) {
    uint32_t last = sProgressCounter;
    int stalled = 0;

    while (true) {
        SDL_Delay(1000);
        if (sProgressCounter != last) {
            last = sProgressCounter;
            stalled = 0;
            continue;
        }
        if (++stalled == 5 && sGameThreadHandle != NULL) {
            CONTEXT ctx;

            memset(&ctx, 0, sizeof(ctx));
            ctx.ContextFlags = CONTEXT_FULL;
            SuspendThread(sGameThreadHandle);
            if (GetThreadContext(sGameThreadHandle, &ctx)) {
                OotPc_DumpStack("stall", &ctx);
            }
            ResumeThread(sGameThreadHandle);
        }
    }
    return 0;
}
#endif

const char* OotPc_GetBaseDir(void) {
    return sBaseDir;
}

const char* OotPc_ResolvePath(const char* relative, char* buffer, size_t bufferSize) {
    if (sBaseDir[0] == '\0') {
        snprintf(buffer, bufferSize, "%s", relative);
    } else {
        snprintf(buffer, bufferSize, "%s/%s", sBaseDir, relative);
    }
    return buffer;
}

static void OotPc_InitBaseDir(void) {
#ifdef TARGET_VITA
    strcpy(sBaseDir, "ux0:data/oot");
    mkdir(sBaseDir, 0777);
    mkdir("ux0:data/oot/data", 0777);
#else
    char* path = SDL_GetBasePath();
    size_t length;

    if (path == NULL) {
        sBaseDir[0] = '\0';
        return;
    }
    snprintf(sBaseDir, sizeof(sBaseDir), "%s", path);
    SDL_free(path);
    length = strlen(sBaseDir);
    while (length > 0 && (sBaseDir[length - 1] == '/' || sBaseDir[length - 1] == '\\')) {
        sBaseDir[--length] = '\0';
    }
#endif
}

static void OotPc_AssetProgress(uint32_t permille, const char* status, int isError) {
#ifdef TARGET_VITA
    if (OotPcRenderer_IsActive()) {
        OotPcOverlay_Begin(960, 544);
        OotPcOverlay_DrawText(480, 260, status, 22, 0xFFFFFFFF, OOT_PC_OVERLAY_ALIGN_CENTER);
        OotPcOverlay_DrawRect(180, 290, 600, 8, 0xFF404040);
        OotPcOverlay_DrawRect(180, 290, 0.6f * permille, 8, 0xFF80DA90);
        OotPcOverlay_End();
        OotPcRenderer_PresentOverlayFrame();
        if (isError) {
            SDL_Delay(5000);
        }
    }
#endif
    if (isError) {
        fprintf(stderr, "oot-pc assets: %s\n", status);
#ifndef TARGET_VITA
        if (!gOotPcOptions.headless) {
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Ocarina of Time (PC)", status, sWindow);
        }
#endif
    } else {
        printf("oot-pc assets: %3u.%u%% %s\n", permille / 10, permille % 10, status);
    }
    fflush(stdout);
}

static size_t OotPc_StateSize(GameStateFunc init) {
    if (init == Setup_Init) {
        return sizeof(SetupState);
    }
    if (init == ConsoleLogo_Init) {
        return sizeof(ConsoleLogoState);
    }
    if (init == TitleSetup_Init) {
        return sizeof(TitleSetupState);
    }
    if (init == Play_Init) {
        return sizeof(PlayState);
    }
    return sizeof(GameState);
}

static const char* OotPc_StateName(GameStateFunc init) {
    if (init == Setup_Init) {
        return "Setup";
    }
    if (init == ConsoleLogo_Init) {
        return "ConsoleLogo";
    }
    if (init == TitleSetup_Init) {
        return "TitleSetup";
    }
    if (init == Play_Init) {
        return "Play";
    }
    if (init == FileSelect_Init) {
        return "FileSelect";
    }
    if (init == MapSelect_Init) {
        return "MapSelect";
    }
    return "?";
}

/* The home menu's highlight follows Link's tunic during gameplay. */
static const Color_RGB8* OotPc_GetTunicColor(GameState* gameState, GameStateFunc init) {
    Player* player;

    if (init != Play_Init) {
        return NULL;
    }
    player = GET_PLAYER((PlayState*)gameState);
    if (player == NULL || player->currentTunic >= PLAYER_TUNIC_MAX) {
        return NULL;
    }
    return &sTunicColors[player->currentTunic];
}

static void OotPc_RunGame(void) {
    GraphicsContext gfxCtx;
    GameState* gameState;
    GameStateFunc nextInit = Setup_Init;
    size_t nextSize = sizeof(SetupState);
    uint32_t totalFrames = 0;

#ifdef TARGET_VITA
    OotVita_SetThreadCore(SCE_KERNEL_CPU_MASK_USER_0);
#endif
    OotPcGame_Init();
    OotPcInput_Init();
    OotPcHomeMenu_SetScript(gOotPcOptions.menuScript);
    Graph_Init(&gfxCtx);

    while (nextInit != NULL) {
        gameState = SYSTEM_ARENA_MALLOC(nextSize, __FILE__, __LINE__);
        if (gameState == NULL) {
            Fault_AddHungupAndCrash(__FILE__, __LINE__);
        }
        memset(gameState, 0, nextSize);
        printf("oot-pc state %s (%lu bytes) at frame %u entrance 0x%04X cs 0x%04X\n", OotPc_StateName(nextInit),
               (unsigned long)nextSize, totalFrames, (unsigned)gSaveContext.save.entranceIndex,
               (unsigned)gSaveContext.save.cutsceneIndex);
        fflush(stdout);
        GameState_Init(gameState, nextInit, &gfxCtx);

        while (GameState_IsRunning(gameState)) {
            OotPcInput_Poll();
            if (gOotPcQuitRequested ||
                (gOotPcOptions.maxFrames != 0 && totalFrames >= gOotPcOptions.maxFrames)) {
                nextInit = NULL;
                break;
            }
            if (OotPcInput_ConsumeFullscreenToggle()) {
                OotPcVideo_SetFullscreen(!OotPcVideo_IsFullscreen());
            }
            if (!OotPcHomeMenu_IsOpen() &&
                (OotPcInput_ConsumeMenuToggle() ||
                 (gOotPcOptions.menuAtFrame != 0 && totalFrames == gOotPcOptions.menuAtFrame))) {
                OotPcHomeMenu_RequestOpen();
            }
            if (OotPcHomeMenu_IsOpen()) {
                /* The game is paused; its last frame stays behind the menu. */
                if (OotPcHomeMenu_RunFrame(OotPc_GetTunicColor(gameState, nextInit)) ==
                    OOT_PC_HOME_MENU_RESULT_EXIT_GAME) {
                    gOotPcQuitRequested = true;
                }
            } else {
                Graph_Update(&gfxCtx, gameState);
            }
            totalFrames++;
#ifdef _WIN32
            sProgressCounter = totalFrames;
#endif
        }
        if (nextInit != NULL) {
            nextInit = GameState_GetInit(gameState);
            nextSize = gameState->size != 0 ? gameState->size : OotPc_StateSize(nextInit);
        }
        GameState_Destroy(gameState);
        SYSTEM_ARENA_FREE(gameState, __FILE__, __LINE__);
    }

    printf("oot-pc exiting after %u frames\n", totalFrames);
    Graph_Destroy(&gfxCtx);
}

static int OotPc_GameThread(UNUSED void* arg) {
    Uint32 subsystems = SDL_INIT_EVENTS | SDL_INIT_TIMER;

#ifdef _WIN32
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &sGameThreadHandle, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    SDL_DetachThread(SDL_CreateThread(OotPc_Watchdog, "oot-watchdog", NULL));
#endif

    if (!gOotPcOptions.headless) {
        subsystems |= SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER;
    }
    if (SDL_Init(subsystems) != 0) {
        fprintf(stderr, "oot-pc SDL_Init failed: %s\n", SDL_GetError());
        sExitCode = 1;
        return 1;
    }
    OotPcUltra_Init();

    if (!gOotPcOptions.headless) {
        int windowWidth;
        int windowHeight;

        OotPcVideo_Load();
        OotPcVideo_GetWindowSize(&windowWidth, &windowHeight);
#ifdef __APPLE__
        /* Cocoa chooses the core pixel format when the window is created. */
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
#endif
#ifdef TARGET_VITA
        sWindow = SDL_CreateWindow("Ocarina of Time", 0, 0, 960, 544, 0);
#else
        sWindow = SDL_CreateWindow("Ocarina of Time", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, windowWidth,
                                   windowHeight, SDL_WINDOW_RESIZABLE | SDL_WINDOW_OPENGL | SDL_WINDOW_ALLOW_HIGHDPI);
#endif
        if (sWindow == NULL) {
            fprintf(stderr, "oot-pc SDL_CreateWindow failed: %s\n", SDL_GetError());
#ifdef TARGET_VITA
            SDL_Quit();
            return 1;
#endif
        } else if (!OotPcRenderer_CreateContext(sWindow)) {
#ifdef TARGET_VITA
            OotPc_Fatal("vitaGL initialization failed.");
#else
            OotPc_Fatal("OpenGL 3.3 is required. Update your graphics driver and try again.");
#endif
        } else {
#ifndef TARGET_VITA
            OotPcVideo_Apply();
#endif
        }
    }

    if (!OotPc_AssetInit(sBaseDir, OotPc_AssetProgress)) {
        sExitCode = 1;
    } else {
        OotPc_RunGame();
    }

    OotPcAudio_Shutdown();
    OotPcUltra_Shutdown();
    OotPcRenderer_DestroyContext();
    if (sWindow != NULL) {
        SDL_DestroyWindow(sWindow);
    }
    SDL_Quit();
    return sExitCode;
}

#ifdef _WIN32
/* Prints the faulting address as an offset into the executable, for
 * `addr2line -e oot-pc.exe 0x140000000+offset` (or use the printed image base). */
static LONG WINAPI OotPc_CrashHandler(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD* record = info->ExceptionRecord;
    uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    uintptr_t pc = (uintptr_t)record->ExceptionAddress;
    const CONTEXT* ctx = info->ContextRecord;

    fprintf(stderr, "oot-pc crash: code=%08lx pc=%p (exe+0x%llx) base=%p\n", (unsigned long)record->ExceptionCode,
            (void*)pc, (unsigned long long)(pc - base), (void*)base);
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
        fprintf(stderr, "oot-pc crash: %s address %p\n", record->ExceptionInformation[0] ? "write" : "read",
                (void*)record->ExceptionInformation[1]);
    }
    fprintf(stderr, "oot-pc crash: rsp=%p rbp=%p\n", (void*)ctx->Rsp, (void*)ctx->Rbp);
    /* Return addresses on the stack that point into the executable. */
    {
        const uintptr_t* sp = (const uintptr_t*)ctx->Rsp;
        int found = 0;
        int i;

        for (i = 0; i < 512 && found < 16; i++) {
            MEMORY_BASIC_INFORMATION mbi;

            if (VirtualQuery(&sp[i], &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) {
                break;
            }
            if (sp[i] > base && sp[i] < base + 0x4000000) {
                fprintf(stderr, "oot-pc crash:   stack exe+0x%llx\n", (unsigned long long)(sp[i] - base));
                found++;
            }
        }
    }
    fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif


static void OotPc_ParseArgs(int argc, char** argv) {
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--headless") == 0) {
            gOotPcOptions.headless = true;
            gOotPcOptions.noPacing = true;
            gOotPcOptions.noAudio = true;
        } else if (strcmp(argv[i], "--no-audio") == 0) {
            gOotPcOptions.noAudio = true;
        } else if (strcmp(argv[i], "--dump-audio") == 0 && i + 1 < argc) {
            gOotPcOptions.audioDumpPath = argv[++i];
        } else if (strcmp(argv[i], "--no-pacing") == 0) {
            gOotPcOptions.noPacing = true;
        } else if (strcmp(argv[i], "--dump-frame") == 0 && i + 1 < argc) {
            const uint32_t frame = (uint32_t)strtoul(argv[++i], NULL, 0);

            if (gOotPcOptions.dumpFrameCount < 16) {
                gOotPcOptions.dumpFrames[gOotPcOptions.dumpFrameCount++] = frame;
            }
        } else if (strcmp(argv[i], "--menu-at") == 0 && i + 1 < argc) {
            gOotPcOptions.menuAtFrame = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--menu-keys") == 0 && i + 1 < argc) {
            gOotPcOptions.menuScript = argv[++i];
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            gOotPcOptions.maxFrames = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else {
            fprintf(stderr, "oot-pc: unknown option %s\n", argv[i]);
        }
    }
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
#ifdef _WIN32
    SetUnhandledExceptionFilter(OotPc_CrashHandler);
#endif
    OotPc_ParseArgs(argc, argv);
    SDL_SetMainReady();
    OotPcMemory_ReserveLowAddressSpace();
    OotPc_InitBaseDir();

#ifdef __APPLE__
    /* Cocoa requires window creation and event handling on the main thread.
     * The linker reserves the same 16 MiB stack as the Windows game thread. */
    return OotPc_GameThread(NULL);
#else
    int threadResult = 1;
    SDL_Thread* thread =
        SDL_CreateThreadWithStackSize(OotPc_GameThread, "oot-game", OOT_PC_GAME_THREAD_STACK_SIZE, NULL);
    if (thread == NULL) {
        fprintf(stderr, "oot-pc could not start the game thread: %s\n", SDL_GetError());
        return 1;
    }
    SDL_WaitThread(thread, &threadResult);
    return threadResult;
#endif
}
