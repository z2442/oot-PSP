/*
 * File: z_opening.c
 * Overlay: ovl_opening
 * Description: Initializes the game into the title screen
 */

#include "gfx.h"
#include "regs.h"
#include "sys_matrix.h"
#include "title_setup_state.h"
#include "game.h"
#include "play_state.h"
#include "save.h"
#include "sram.h"
#include "view.h"
#ifdef OOT_PSP_FPS_BENCH
#include <stdbool.h>
#include "array_count.h"
#include "scene.h"
#include "oot_psp_benchmark.h"

static bool TitleSetup_StartBenchmark(TitleSetupState* this) {
    static const int scenes[] = {
        ENTR_KAKARIKO_VILLAGE_10, ENTR_GERUDOS_FORTRESS_12, ENTR_MARKET_DAY_0, ENTR_HYRULE_FIELD_0,
    };

    if (gOotPspBenchScene >= ARRAY_COUNTU(scenes)) {
        gOotPspBenchmark = 0;
        gOotPspBenchScene = 0;
        return false;
    }
    gOotPspBenchScene++;
    gOotPspBenchTicks = 0;
    gSaveContext.gameMode = GAMEMODE_NORMAL;
    this->state.running = false;
    gSaveContext.save.linkAge = gOotPspBenchScene == 3 ? LINK_AGE_CHILD : LINK_AGE_ADULT;
    Sram_InitDebugSave();
    SET_EVENTCHKINF(EVENTCHKINF_A3);
    SET_EVENTCHKINF(EVENTCHKINF_B3);
    gSaveContext.save.entranceIndex = scenes[gOotPspBenchScene - 1];
    gSaveContext.nextDayTime = 0x8000;
    gSaveContext.nextCutsceneIndex = NEXT_CS_INDEX_NONE;
    gSaveContext.respawnFlag = 0;
    gSaveContext.save.cutsceneIndex = 0;
    gSaveContext.save.dayTime = 0x8000;
    gSaveContext.sceneLayer = 0;
    SET_NEXT_GAMESTATE(&this->state, Play_Init, PlayState);
    return true;
}
#endif

void TitleSetup_SetupTitleScreen(TitleSetupState* this) {
#ifdef OOT_PSP_FPS_BENCH
    if (gOotPspBenchmark && TitleSetup_StartBenchmark(this)) {
        return;
    }
#endif
    gSaveContext.gameMode = GAMEMODE_TITLE_SCREEN;
    this->state.running = false;
    gSaveContext.save.linkAge = LINK_AGE_ADULT;
    Sram_InitDebugSave();
    gSaveContext.save.cutsceneIndex = CS_INDEX_3;
    // assigning scene layer here is redundant, as Play_Init sets it right away
    gSaveContext.sceneLayer = GET_CUTSCENE_LAYER(CS_INDEX_3);
    SET_NEXT_GAMESTATE(&this->state, Play_Init, PlayState);
}

void func_80803C5C(TitleSetupState* this) {
}

void TitleSetup_Main(GameState* thisx) {
    TitleSetupState* this = (TitleSetupState*)thisx;

    Gfx_SetupFrame(this->state.gfxCtx, 0, 0, 0);
    TitleSetup_SetupTitleScreen(this);
    func_80803C5C(this);
}

void TitleSetup_Destroy(GameState* thisx) {
}

void TitleSetup_Init(GameState* thisx) {
    TitleSetupState* this = (TitleSetupState*)thisx;

    R_UPDATE_RATE = 1;
    Matrix_Init(&this->state);
    View_Init(&this->view, this->state.gfxCtx);
    this->state.main = TitleSetup_Main;
    this->state.destroy = TitleSetup_Destroy;
}
