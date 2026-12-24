/* PC version of the PSP port's home menu (oot_psp_home_menu.c and the menu
 * drawing in gfx_scegu.c): same screens, layout and colors, with the
 * PSP-only parts left out (battery, TV output, PSP display modes, frame-rate
 * switch) and PC controls/window settings in their place.
 *
 * Layout coordinates are the PSP's 480x272 menu space, scaled uniformly to
 * the window and centered. */

#include "oot_pc_home_menu.h"

#include <SDL2/SDL.h>
#include <stdio.h>
#include <string.h>

#include "color.h"
#include "oot_pc_input.h"
#include "oot_pc_overlay.h"
#include "oot_pc_platform.h"
#include "oot_pc_renderer.h"
#include "oot_pc_video.h"

#define MENU_WIDTH 480.0f
#define MENU_HEIGHT 272.0f
/* intraFont size 1.0 is about 24 menu units per em. */
#define MENU_EM_PER_SIZE 24.0f

#define ITEM_RESUME_GAME 0
#define ITEM_CONTROLLER_MAPPING 1
#define ITEM_VIDEO_SETTINGS 2
#define ITEM_ABOUT 3
#define ITEM_EXIT_GAME 4
#define ITEM_COUNT 5

#define SCREEN_MAIN 0
#define SCREEN_CONTROLLER_MAPPING 1
#define SCREEN_VIDEO_SETTINGS 2
#define SCREEN_ABOUT 3

#ifdef TARGET_VITA
#define VIDEO_ROW_ASPECT 0
#define VIDEO_ROW_FPS 1
#define VIDEO_ROW_SAVE 2
#define VIDEO_ROW_RESET 3
#define VIDEO_ROW_BACK 4
#define VIDEO_ROW_COUNT 5
#else
#define VIDEO_ROW_DISPLAY 0
#define VIDEO_ROW_WINDOW_SIZE 1
#define VIDEO_ROW_ASPECT 2
#define VIDEO_ROW_FPS 3
#define VIDEO_ROW_VSYNC 4
#define VIDEO_ROW_SAVE 5
#define VIDEO_ROW_RESET 6
#define VIDEO_ROW_BACK 7
#define VIDEO_ROW_COUNT 8
#endif

#define CONTROL_VISIBLE_ROWS 8
#define ABOUT_VISIBLE_LINES 6
#define ABOUT_QR_MODULE_COUNT 33
#define ABOUT_QR_MODULE_SIZE 4

#define STATUS_FRAMES 120
#define REPEAT_DELAY_FRAMES 24
#define REPEAT_INTERVAL_FRAMES 5
#define SCRIPT_STEP_FRAMES 8

#define FALLBACK_HIGHLIGHT_RED 38
#define FALLBACK_HIGHLIGHT_GREEN 92
#define FALLBACK_HIGHLIGHT_BLUE 78

#define COLOR_TITLE OOT_PC_RGBA(255, 255, 245, 255)
#define COLOR_TEXT OOT_PC_RGBA(218, 224, 218, 255)
#define COLOR_SELECTED_TEXT OOT_PC_RGBA(255, 255, 245, 255)
#define COLOR_HINT OOT_PC_RGBA(170, 190, 180, 255)
#define COLOR_SHADOW OOT_PC_RGBA(0, 0, 0, 180)
#define COLOR_HINT_SHADOW OOT_PC_RGBA(0, 0, 0, 160)

static const char* const sAboutLines[] = {
    "A PC port of The Legend of Zelda:",
    "Ocarina of Time, built on the",
    "PlayStation Portable port.",
    "",
    "Ported by Z2442 and the PSP",
    "Homebrew community. Thank you!",
    "To my faimily that put up with",
    "me playing around with two decade",
    "old handheld!",
    "Everyone for all of your help",
    "making this a reality.",
    "I could not done this Alone.",
    "",
    "Special thanks:",
    "Original SM64 Fast3d renderer: Mr.Neo240",
    "R&D Team: M-CID and the PSP community",
    "Daedalus Team: Wally, Re4thewin, Dreamer72",
    "Discord Team: Mr. Iron, Acid_Snake, Krazynez",
    "N64 Decompilation Team",
    "",
    "Scan the QR code to the right",
    "to talk to the team on discord!",
};
#define ABOUT_LINE_COUNT ((int)(sizeof(sAboutLines) / sizeof(sAboutLines[0])))

/* Same code as the PSP menu (gfx_scegu.c). */
static const char* const sAboutQrModules[ABOUT_QR_MODULE_COUNT] = {
    "111111101011001101010111001111111", "100000100101010100101001101000001", "101110101100100110100111001011101",
    "101110101000010001111111001011101", "101110100000111100111100101011101", "100000101000010011010010101000001",
    "111111101010101010101010101111111", "000000001101001111000110100000000", "010101111100111010101101111101101",
    "110000001011100111001100111100011", "110111111111010100111000001110101", "000110001101111110101111101011000",
    "011100101100001010101010011101010", "100001001000111001101100000110111", "111101101011010000110001111110110",
    "100001010100111010101110101101010", "010111110110101011100111101010010", "110010010011100000000011100101010",
    "011101101110100011000100100000111", "110100010000111100111010111100011", "101011101011000101111000110000000",
    "000010010100110000010101100000111", "110100101010101010010100111111001", "011001000001101101111100101100011",
    "101011101100000000101100111111011", "000000001101011111111111100011001", "111111101011110110000010101011110",
    "100000101101111100111111100010011", "101110100101100101111000111111000", "101110101100101110110110101011010",
    "101110100011111011111010110011001", "100000101001010000011100101000000", "111111100011001001011101110011010",
};

static bool sOpenRequested;
static bool sActive;
static int sSelectedIndex;
static int sScreen;
static int sControlSelectedIndex;
static int sControlColumn;
static int sVideoSelectedIndex;
static int sAboutScrollOffset;
static int sStatusTimer;
static char sStatusMessage[64];
static u32 sLastButtons;
static u32 sRepeatButtons;
static int sRepeatTimer;
static uint64_t sNextFrameUsec;
static const char* sScript;
static int sScriptTimer;

/* Window mapping for the current frame. */
static float sScale;
static float sOffsetX;
static float sOffsetY;
static int sWindowWidth;
static int sWindowHeight;

/* ------------------------------------------------------------------------ */
/* Drawing helpers (menu space) */

static float Menu_X(float x) {
    return sOffsetX + x * sScale;
}

static float Menu_Y(float y) {
    return sOffsetY + y * sScale;
}

static float Menu_Round(float v) {
    return (float)(int)(v + 0.5f);
}

static void Menu_Rect(float x, float y, float width, float height, uint32_t color) {
    float left = Menu_Round(Menu_X(x));
    float top = Menu_Round(Menu_Y(y));
    float right = Menu_Round(Menu_X(x + width));
    float bottom = Menu_Round(Menu_Y(y + height));

    OotPcOverlay_DrawRect(left, top, right - left, bottom - top, color);
}

/* Covers the whole window, beyond the 480x272 area. */
static void Menu_Dim(uint32_t color) {
    OotPcOverlay_DrawRect(0.0f, 0.0f, (float)sWindowWidth, (float)sWindowHeight, color);
}

static void Menu_Text(float x, float y, const char* text, float size, uint32_t color, uint32_t shadow, int align) {
    float pixelSize = size * MENU_EM_PER_SIZE * sScale;
    float shadowOffset = (sScale * 0.6f < 1.0f) ? 1.0f : sScale * 0.6f;

    OotPcOverlay_DrawText(Menu_X(x) + shadowOffset, Menu_Y(y) + shadowOffset, text, pixelSize, shadow, align);
    OotPcOverlay_DrawText(Menu_X(x), Menu_Y(y), text, pixelSize, color, align);
}

static uint32_t Menu_Highlight(const Color_RGB8* tunicColor, uint8_t alpha) {
    if (tunicColor == NULL) {
        return OOT_PC_RGBA(FALLBACK_HIGHLIGHT_RED, FALLBACK_HIGHLIGHT_GREEN, FALLBACK_HIGHLIGHT_BLUE, alpha);
    }
    return OOT_PC_RGBA(tunicColor->r, tunicColor->g, tunicColor->b, alpha);
}

static void Menu_Hint(const char* text) {
    Menu_Text(MENU_WIDTH / 2, 244, text, 0.46f, COLOR_HINT, COLOR_HINT_SHADOW, OOT_PC_OVERLAY_ALIGN_CENTER);
}

/* ------------------------------------------------------------------------ */
/* Screens */

static void Menu_RenderMain(const Color_RGB8* tunicColor) {
    static const char* const items[ITEM_COUNT] = {
        "Resume Game", "Controller Mapping", "Video Settings", "About", "Exit Game",
    };
    int i;

    Menu_Dim(OOT_PC_RGBA(0, 0, 0, 96));
    Menu_Rect(112, 34, 256, 210, OOT_PC_RGBA(0, 0, 0, 132));
    for (i = 0; i < ITEM_COUNT; i++) {
        float y = 62 + i * 38;
        uint32_t color = COLOR_TEXT;

        if (sSelectedIndex == i) {
            Menu_Rect(128, y - 22, 224, 28, Menu_Highlight(tunicColor, 205));
            color = COLOR_SELECTED_TEXT;
        }
        Menu_Text(MENU_WIDTH / 2, y, items[i], 0.72f, color, COLOR_SHADOW, OOT_PC_OVERLAY_ALIGN_CENTER);
    }
    Menu_Text(MENU_WIDTH / 2, 262, "Enter: select    Esc: resume", 0.42f, COLOR_HINT, COLOR_HINT_SHADOW,
              OOT_PC_OVERLAY_ALIGN_CENTER);
}

static int Menu_ControlDeadzoneRow(void) {
    return OotPcInput_GetBindingCount();
}

static int Menu_ControlSaveRow(void) {
    return OotPcInput_GetBindingCount() + 1;
}

static int Menu_ControlResetRow(void) {
    return OotPcInput_GetBindingCount() + 2;
}

static int Menu_ControlBackRow(void) {
    return OotPcInput_GetBindingCount() + 3;
}

static int Menu_ControlRowCount(void) {
    return OotPcInput_GetBindingCount() + 4;
}

static void Menu_RenderControllerMapping(const Color_RGB8* tunicColor) {
    static const float columnX[OOT_PC_BINDING_SLOT_COUNT] = { 140, 250, 355 };
    static const float columnWidth[OOT_PC_BINDING_SLOT_COUNT] = { 104, 99, 95 };
    const int bindingCount = OotPcInput_GetBindingCount();
    const int totalRows = Menu_ControlRowCount();
    int visibleRows = CONTROL_VISIBLE_ROWS;
    int firstRow = sControlSelectedIndex - (visibleRows / 2);
    char line[96];
    int row;
    int slot;

    if (visibleRows > totalRows) {
        visibleRows = totalRows;
    }
    if (firstRow < 0) {
        firstRow = 0;
    }
    if (firstRow + visibleRows > totalRows) {
        firstRow = totalRows - visibleRows;
    }

    Menu_Dim(OOT_PC_RGBA(0, 0, 0, 112));
    Menu_Rect(20, 14, 440, 244, OOT_PC_RGBA(0, 0, 0, 154));
    Menu_Text(MENU_WIDTH / 2, 40, "Controller Mapping", 0.82f, COLOR_TITLE, COLOR_SHADOW,
              OOT_PC_OVERLAY_ALIGN_CENTER);
    Menu_Text(40, 60, "N64", 0.46f, COLOR_HINT, COLOR_HINT_SHADOW, OOT_PC_OVERLAY_ALIGN_LEFT);
    Menu_Text(columnX[0], 60, "Keyboard", 0.46f, COLOR_HINT, COLOR_HINT_SHADOW, OOT_PC_OVERLAY_ALIGN_LEFT);
    Menu_Text(columnX[1], 60, OotPcInput_IsControllerConnected() ? "Controller" : "Controller (none)", 0.46f,
              COLOR_HINT, COLOR_HINT_SHADOW, OOT_PC_OVERLAY_ALIGN_LEFT);
    Menu_Text(columnX[2], 60, "Controller alt", 0.46f, COLOR_HINT, COLOR_HINT_SHADOW, OOT_PC_OVERLAY_ALIGN_LEFT);

    for (row = firstRow; row < firstRow + visibleRows; row++) {
        float y = 82 + (row - firstRow) * 19;
        bool selected = (row == sControlSelectedIndex);
        uint32_t color = selected ? COLOR_SELECTED_TEXT : COLOR_TEXT;

        if (selected) {
            Menu_Rect(32, y - 14, 416, 19, Menu_Highlight(tunicColor, 205));
        }
        if (row < bindingCount) {
            Menu_Text(40, y, OotPcInput_GetBindingName(row), 0.56f, color, COLOR_SHADOW, OOT_PC_OVERLAY_ALIGN_LEFT);
            for (slot = 0; slot < OOT_PC_BINDING_SLOT_COUNT; slot++) {
                if (selected && slot == sControlColumn) {
                    Menu_Rect(columnX[slot] - 5, y - 14, columnWidth[slot], 19, OOT_PC_RGBA(255, 255, 255, 56));
                }
                OotPcInput_GetBindingText(row, slot, line, sizeof(line));
                Menu_Text(columnX[slot], y, line, 0.56f, color, COLOR_SHADOW, OOT_PC_OVERLAY_ALIGN_LEFT);
            }
        } else {
            if (row == Menu_ControlDeadzoneRow()) {
                snprintf(line, sizeof(line), "Stick Deadzone: %d%%", OotPcInput_GetDeadzone());
            } else if (row == Menu_ControlSaveRow()) {
                snprintf(line, sizeof(line), "Save controls.ini");
            } else if (row == Menu_ControlResetRow()) {
                snprintf(line, sizeof(line), "Reset defaults");
            } else {
                snprintf(line, sizeof(line), "Back");
            }
            Menu_Text(40, y, line, 0.56f, color, COLOR_SHADOW, OOT_PC_OVERLAY_ALIGN_LEFT);
        }
    }

    if (firstRow > 0) {
        Menu_Text(452, 82, "^", 0.48f, COLOR_HINT, COLOR_HINT_SHADOW, OOT_PC_OVERLAY_ALIGN_CENTER);
    }
    if (firstRow + visibleRows < totalRows) {
        Menu_Text(452, 215, "v", 0.48f, COLOR_HINT, COLOR_HINT_SHADOW, OOT_PC_OVERLAY_ALIGN_CENTER);
    }

    if (OotPcInput_IsCapturing()) {
        if (sControlColumn == OOT_PC_BINDING_SLOT_KEY) {
            snprintf(line, sizeof(line), "Press a key for %s    Esc: cancel",
                     OotPcInput_GetBindingName(sControlSelectedIndex));
        } else {
            snprintf(line, sizeof(line), "Press a controller button for %s    Esc or Back: cancel",
                     OotPcInput_GetBindingName(sControlSelectedIndex));
        }
        Menu_Hint(line);
    } else if (sStatusTimer > 0) {
        Menu_Hint(sStatusMessage);
    } else if (sControlSelectedIndex < bindingCount) {
        Menu_Hint("Enter: rebind    Delete: clear    Left/Right: column    Esc: back");
    } else {
        Menu_Hint("Left/Right: change    Enter: select    Esc: back");
    }
}

static void Menu_RenderVideoSettings(const Color_RGB8* tunicColor) {
    char line[96];
    char size[48];
    int row;

    Menu_Dim(OOT_PC_RGBA(0, 0, 0, 112));
    Menu_Rect(34, 20, 412, 232, OOT_PC_RGBA(0, 0, 0, 154));
    Menu_Text(MENU_WIDTH / 2, 48, "Video Settings", 0.82f, COLOR_TITLE, COLOR_SHADOW, OOT_PC_OVERLAY_ALIGN_CENTER);

    for (row = 0; row < VIDEO_ROW_COUNT; row++) {
        float y = 76 + row * 20;
        uint32_t color = COLOR_TEXT;

        if (sVideoSelectedIndex == row) {
            Menu_Rect(54, y - 15, 372, 20, Menu_Highlight(tunicColor, 205));
            color = COLOR_SELECTED_TEXT;
        }
        switch (row) {
#ifndef TARGET_VITA
            case VIDEO_ROW_DISPLAY:
                snprintf(line, sizeof(line), "Display Mode: %s",
                         OotPcVideo_IsFullscreen() ? "Fullscreen" : "Windowed");
                break;
            case VIDEO_ROW_WINDOW_SIZE:
                OotPcVideo_GetWindowSizeText(size, sizeof(size));
                snprintf(line, sizeof(line), "Window Size: %s", size);
                break;
#endif
            case VIDEO_ROW_ASPECT:
                snprintf(line, sizeof(line), "Aspect Ratio: %s", OotPcVideo_GetAspectName());
                break;
            case VIDEO_ROW_FPS:
                snprintf(line, sizeof(line), "Frame Rate: %d FPS", OotPspVideo_GetFrameRate());
                break;
#ifndef TARGET_VITA
            case VIDEO_ROW_VSYNC:
                snprintf(line, sizeof(line), "VSync: %s", OotPcVideo_IsVSyncEnabled() ? "On" : "Off");
                break;
#endif
            case VIDEO_ROW_SAVE:
                snprintf(line, sizeof(line), "Save video.ini");
                break;
            case VIDEO_ROW_RESET:
                snprintf(line, sizeof(line), "Reset defaults");
                break;
            default:
                snprintf(line, sizeof(line), "Back");
                break;
        }
        Menu_Text(70, y, line, 0.64f, color, COLOR_SHADOW, OOT_PC_OVERLAY_ALIGN_LEFT);
    }

    if (sStatusTimer > 0) {
        Menu_Hint(sStatusMessage);
    } else {
        Menu_Hint("Left/Right: change    Enter: select    Esc: back    Alt+Enter: fullscreen");
    }
}

static void Menu_RenderAboutQr(float x, float y) {
    const float codeSize = ABOUT_QR_MODULE_COUNT * ABOUT_QR_MODULE_SIZE;
    const float quietZone = ABOUT_QR_MODULE_SIZE * 2;
    int row;
    int column;

    Menu_Rect(x - quietZone, y - quietZone, codeSize + quietZone * 2, codeSize + quietZone * 2,
              OOT_PC_RGBA(255, 255, 255, 255));
    for (row = 0; row < ABOUT_QR_MODULE_COUNT; row++) {
        for (column = 0; column < ABOUT_QR_MODULE_COUNT; column++) {
            if (sAboutQrModules[row][column] == '1') {
                Menu_Rect(x + column * ABOUT_QR_MODULE_SIZE, y + row * ABOUT_QR_MODULE_SIZE, ABOUT_QR_MODULE_SIZE,
                          ABOUT_QR_MODULE_SIZE, OOT_PC_RGBA(0, 0, 0, 255));
            }
        }
    }
}

static void Menu_RenderAbout(void) {
    int scrollOffset = sAboutScrollOffset;
    int line;

    if (scrollOffset > ABOUT_LINE_COUNT - ABOUT_VISIBLE_LINES) {
        scrollOffset = ABOUT_LINE_COUNT - ABOUT_VISIBLE_LINES;
    }
    if (scrollOffset < 0) {
        scrollOffset = 0;
    }

    Menu_Dim(OOT_PC_RGBA(0, 0, 0, 112));
    Menu_Rect(20, 20, 440, 232, OOT_PC_RGBA(0, 0, 0, 154));
    Menu_Text(MENU_WIDTH / 2, 54, "About", 0.82f, COLOR_TITLE, COLOR_SHADOW, OOT_PC_OVERLAY_ALIGN_CENTER);
    Menu_Rect(282, 72, 1, 142, OOT_PC_RGBA(112, 132, 122, 180));
    for (line = 0; line < ABOUT_VISIBLE_LINES; line++) {
        Menu_Text(40, 96 + line * 20, sAboutLines[scrollOffset + line], 0.46f, COLOR_TEXT, COLOR_SHADOW,
                  OOT_PC_OVERLAY_ALIGN_LEFT);
    }
    if (scrollOffset > 0) {
        Menu_Text(266, 90, "^", 0.48f, COLOR_HINT, COLOR_SHADOW, OOT_PC_OVERLAY_ALIGN_CENTER);
    }
    if (scrollOffset + ABOUT_VISIBLE_LINES < ABOUT_LINE_COUNT) {
        Menu_Text(266, 202, "v", 0.48f, COLOR_HINT, COLOR_SHADOW, OOT_PC_OVERLAY_ALIGN_CENTER);
    }
    Menu_RenderAboutQr(306, 82);
    Menu_Text(MENU_WIDTH / 2, 232, "Up/Down: scroll    Enter or Esc: back", 0.42f, COLOR_HINT, COLOR_HINT_SHADOW,
              OOT_PC_OVERLAY_ALIGN_CENTER);
}

static void Menu_Render(const Color_RGB8* tunicColor) {
    SDL_Window* window = OotPcRenderer_GetWindow();
    float scaleX;
    float scaleY;

    if (window == NULL) {
        return;
    }
#ifdef TARGET_VITA
    SDL_GetWindowSize(window, &sWindowWidth, &sWindowHeight);
#else
    SDL_GL_GetDrawableSize(window, &sWindowWidth, &sWindowHeight);
#endif
    scaleX = sWindowWidth / MENU_WIDTH;
    scaleY = sWindowHeight / MENU_HEIGHT;
    sScale = (scaleX < scaleY) ? scaleX : scaleY;
    sOffsetX = (sWindowWidth - MENU_WIDTH * sScale) * 0.5f;
    sOffsetY = (sWindowHeight - MENU_HEIGHT * sScale) * 0.5f;

    OotPcOverlay_Begin(sWindowWidth, sWindowHeight);
    OotPcOverlay_DrawBackground(OOT_PC_RGBA(255, 255, 255, 255));
    switch (sScreen) {
        case SCREEN_CONTROLLER_MAPPING:
            Menu_RenderControllerMapping(tunicColor);
            break;
        case SCREEN_VIDEO_SETTINGS:
            Menu_RenderVideoSettings(tunicColor);
            break;
        case SCREEN_ABOUT:
            Menu_RenderAbout();
            break;
        default:
            Menu_RenderMain(tunicColor);
            break;
    }
    OotPcOverlay_End();
    OotPcRenderer_PresentOverlayFrame();
}

/* ------------------------------------------------------------------------ */
/* State */

static void Menu_SetStatus(const char* message) {
    snprintf(sStatusMessage, sizeof(sStatusMessage), "%s", message);
    sStatusTimer = STATUS_FRAMES;
}

static void Menu_Open(void) {
    sActive = true;
    sSelectedIndex = ITEM_RESUME_GAME;
    sScreen = SCREEN_MAIN;
    sControlSelectedIndex = 0;
    sControlColumn = OOT_PC_BINDING_SLOT_KEY;
    sVideoSelectedIndex = 0;
    sAboutScrollOffset = 0;
    sStatusTimer = 0;
    sStatusMessage[0] = '\0';
    sLastButtons = OotPcInput_GetMenuButtons();
    sRepeatButtons = 0;
    sRepeatTimer = 0;
    sNextFrameUsec = 0;
    OotPcOverlay_CaptureBackground();
    printf("oot-pc home menu opened at presented frame %u\n", (unsigned)OotPcRenderer_GetPresentedFrames());
}

static void Menu_Close(void) {
    sActive = false;
    sScreen = SCREEN_MAIN;
    OotPcOverlay_ReleaseBackground();
    OotPcInput_SuppressGameInput();
}

void OotPcHomeMenu_RequestOpen(void) {
    if (OotPcRenderer_GetWindow() != NULL) {
        sOpenRequested = true;
    }
}

bool OotPcHomeMenu_IsOpen(void) {
    return sActive || sOpenRequested;
}

void OotPcHomeMenu_SetScript(const char* script) {
    sScript = script;
    sScriptTimer = 0;
}

static void Menu_MoveControlSelection(int direction) {
    int rowCount = Menu_ControlRowCount();

    sControlSelectedIndex = (sControlSelectedIndex + direction + rowCount) % rowCount;
}

static void Menu_HandleControllerMapping(u32 pressed) {
    int bindingCount = OotPcInput_GetBindingCount();

    if (pressed & OOT_PC_MENU_BACK) {
        sScreen = SCREEN_MAIN;
    } else if (pressed & OOT_PC_MENU_UP) {
        Menu_MoveControlSelection(-1);
    } else if (pressed & OOT_PC_MENU_DOWN) {
        Menu_MoveControlSelection(1);
    } else if (pressed & (OOT_PC_MENU_LEFT | OOT_PC_MENU_RIGHT)) {
        int direction = (pressed & OOT_PC_MENU_LEFT) ? -1 : 1;

        if (sControlSelectedIndex < bindingCount) {
            sControlColumn = (sControlColumn + direction + OOT_PC_BINDING_SLOT_COUNT) % OOT_PC_BINDING_SLOT_COUNT;
        } else if (sControlSelectedIndex == Menu_ControlDeadzoneRow()) {
            OotPcInput_AdjustDeadzone(direction * 2);
        }
    } else if (pressed & OOT_PC_MENU_CLEAR) {
        if (sControlSelectedIndex < bindingCount) {
            OotPcInput_ClearBinding(sControlSelectedIndex, sControlColumn);
        }
    } else if (pressed & OOT_PC_MENU_CONFIRM) {
        if (sControlSelectedIndex < bindingCount) {
            OotPcInput_BeginCapture(sControlSelectedIndex, sControlColumn);
        } else if (sControlSelectedIndex == Menu_ControlDeadzoneRow()) {
            OotPcInput_AdjustDeadzone(2);
        } else if (sControlSelectedIndex == Menu_ControlSaveRow()) {
            Menu_SetStatus(OotPcInput_Save() == 0 ? "Saved controls.ini" : "Save failed");
        } else if (sControlSelectedIndex == Menu_ControlResetRow()) {
            OotPcInput_ResetDefaults();
            Menu_SetStatus(OotPcInput_Save() == 0 ? "Defaults saved" : "Defaults restored");
        } else if (sControlSelectedIndex == Menu_ControlBackRow()) {
            sScreen = SCREEN_MAIN;
        }
    }
}

static void Menu_AdjustVideoRow(int direction) {
#ifndef TARGET_VITA
    if (sVideoSelectedIndex == VIDEO_ROW_DISPLAY) {
        OotPcVideo_SetFullscreen(!OotPcVideo_IsFullscreen());
    } else if (sVideoSelectedIndex == VIDEO_ROW_WINDOW_SIZE) {
        if (OotPcVideo_IsFullscreen()) {
            Menu_SetStatus("Window size applies in windowed mode");
        }
        OotPcVideo_CycleWindowSize(direction);
    } else if (sVideoSelectedIndex == VIDEO_ROW_VSYNC) {
        OotPcVideo_SetVSyncEnabled(!OotPcVideo_IsVSyncEnabled());
    }
#endif
    if (sVideoSelectedIndex == VIDEO_ROW_ASPECT) {
        OotPcVideo_CycleAspect(direction);
    } else if (sVideoSelectedIndex == VIDEO_ROW_FPS) {
        OotPcVideo_SetFrameRate(OotPspVideo_GetFrameRate() == 20 ? 60 : 20);
    }
}

static void Menu_HandleVideoSettings(u32 pressed) {
    if (pressed & OOT_PC_MENU_BACK) {
        sScreen = SCREEN_MAIN;
    } else if (pressed & OOT_PC_MENU_UP) {
        sVideoSelectedIndex = (sVideoSelectedIndex + VIDEO_ROW_COUNT - 1) % VIDEO_ROW_COUNT;
    } else if (pressed & OOT_PC_MENU_DOWN) {
        sVideoSelectedIndex = (sVideoSelectedIndex + 1) % VIDEO_ROW_COUNT;
    } else if (pressed & OOT_PC_MENU_LEFT) {
        Menu_AdjustVideoRow(-1);
    } else if (pressed & OOT_PC_MENU_RIGHT) {
        Menu_AdjustVideoRow(1);
    } else if (pressed & OOT_PC_MENU_CONFIRM) {
        if (sVideoSelectedIndex < VIDEO_ROW_SAVE) {
            Menu_AdjustVideoRow(1);
        } else if (sVideoSelectedIndex == VIDEO_ROW_SAVE) {
            Menu_SetStatus(OotPcVideo_Save() == 0 ? "Saved video.ini" : "Save failed");
        } else if (sVideoSelectedIndex == VIDEO_ROW_RESET) {
            OotPcVideo_ResetDefaults();
            OotPcVideo_Apply();
            Menu_SetStatus("Video defaults restored");
        } else {
            sScreen = SCREEN_MAIN;
        }
    }
}

/* Debug script step: the buttons one character stands for. */
static u32 Menu_ScriptButtons(bool* toggle) {
    char c;

    if (sScript == NULL || *sScript == '\0' || (++sScriptTimer % SCRIPT_STEP_FRAMES) != 0) {
        return 0;
    }
    c = *sScript++;
    switch (c) {
        case 'u':
            return OOT_PC_MENU_UP;
        case 'd':
            return OOT_PC_MENU_DOWN;
        case 'l':
            return OOT_PC_MENU_LEFT;
        case 'r':
            return OOT_PC_MENU_RIGHT;
        case 'a':
            return OOT_PC_MENU_CONFIRM;
        case 'b':
            return OOT_PC_MENU_BACK;
        case 'x':
            return OOT_PC_MENU_CLEAR;
        case 'e':
            *toggle = true;
            return 0;
        default:
            return 0;
    }
}

/* Paces menu frames at 60 Hz (VSync may already have waited). */
static void Menu_Pace(void) {
    uint64_t now = OotPc_GetMicroseconds();

    if (gOotPcOptions.noPacing) {
        return;
    }
    if (sNextFrameUsec > now) {
        OotPc_SleepMicroseconds(sNextFrameUsec - now);
    } else {
        sNextFrameUsec = now;
    }
    sNextFrameUsec += 1000000ULL / 60;
}

OotPcHomeMenuResult OotPcHomeMenu_RunFrame(const Color_RGB8* tunicColor) {
    u32 buttons;
    u32 pressed;
    u32 directions;
    bool toggle;

    if (sOpenRequested) {
        sOpenRequested = false;
        if (!sActive) {
            Menu_Open();
        }
    }
    if (!sActive) {
        return OOT_PC_HOME_MENU_RESULT_NONE;
    }

    buttons = OotPcInput_GetMenuButtons();
    pressed = buttons & ~sLastButtons;
    sLastButtons = buttons;
    toggle = OotPcInput_ConsumeMenuToggle();

    /* Held directions repeat. */
    directions = buttons & (OOT_PC_MENU_UP | OOT_PC_MENU_DOWN | OOT_PC_MENU_LEFT | OOT_PC_MENU_RIGHT);
    if (directions != 0 && directions == sRepeatButtons) {
        sRepeatTimer++;
        if (sRepeatTimer >= REPEAT_DELAY_FRAMES && (sRepeatTimer - REPEAT_DELAY_FRAMES) % REPEAT_INTERVAL_FRAMES == 0) {
            pressed |= directions;
        }
    } else {
        sRepeatButtons = directions;
        sRepeatTimer = 0;
    }
    {
        const char* step = sScript;
        u32 scripted = Menu_ScriptButtons(&toggle);

        pressed |= scripted;
        if (step != sScript) {
            printf("oot-pc menu script '%c' held=%02x pressed=%02x\n", *step, (unsigned)buttons, (unsigned)pressed);
        }
    }

    if (sStatusTimer > 0) {
        sStatusTimer--;
    }
    if (OotPcInput_IsCapturing()) {
        pressed = 0;
        toggle = false;
    }

    /* Esc: back out of a submenu, or resume from the main screen. */
    if (toggle) {
        if (sScreen != SCREEN_MAIN) {
            sScreen = SCREEN_MAIN;
            pressed = 0;
        } else {
            Menu_Close();
            return OOT_PC_HOME_MENU_RESULT_NONE;
        }
    }

    if (sScreen == SCREEN_CONTROLLER_MAPPING) {
        Menu_HandleControllerMapping(pressed);
    } else if (sScreen == SCREEN_VIDEO_SETTINGS) {
        Menu_HandleVideoSettings(pressed);
    } else if (sScreen == SCREEN_ABOUT) {
        if (pressed & (OOT_PC_MENU_BACK | OOT_PC_MENU_CONFIRM)) {
            sScreen = SCREEN_MAIN;
        } else if ((pressed & OOT_PC_MENU_UP) && sAboutScrollOffset > 0) {
            sAboutScrollOffset--;
        } else if ((pressed & OOT_PC_MENU_DOWN) && sAboutScrollOffset < ABOUT_LINE_COUNT - ABOUT_VISIBLE_LINES) {
            sAboutScrollOffset++;
        }
    } else {
        if (pressed & OOT_PC_MENU_UP) {
            sSelectedIndex = (sSelectedIndex + ITEM_COUNT - 1) % ITEM_COUNT;
        } else if (pressed & OOT_PC_MENU_DOWN) {
            sSelectedIndex = (sSelectedIndex + 1) % ITEM_COUNT;
        }
        if (pressed & OOT_PC_MENU_BACK) {
            Menu_Close();
            return OOT_PC_HOME_MENU_RESULT_NONE;
        }
        if (pressed & OOT_PC_MENU_CONFIRM) {
            switch (sSelectedIndex) {
                case ITEM_RESUME_GAME:
                    Menu_Close();
                    return OOT_PC_HOME_MENU_RESULT_NONE;
                case ITEM_EXIT_GAME:
                    Menu_Close();
                    return OOT_PC_HOME_MENU_RESULT_EXIT_GAME;
                case ITEM_CONTROLLER_MAPPING:
                    sScreen = SCREEN_CONTROLLER_MAPPING;
                    break;
                case ITEM_VIDEO_SETTINGS:
                    sScreen = SCREEN_VIDEO_SETTINGS;
                    sVideoSelectedIndex = 0;
                    break;
                default:
                    sScreen = SCREEN_ABOUT;
                    sAboutScrollOffset = 0;
                    break;
            }
        }
    }

    if (sScript != NULL && pressed != 0) {
        printf("oot-pc menu -> screen %d main %d video %d control %d\n", sScreen, sSelectedIndex,
               sVideoSelectedIndex, sControlSelectedIndex);
    }
    Menu_Render(tunicColor);
    Menu_Pace();
    return OOT_PC_HOME_MENU_RESULT_NONE;
}
