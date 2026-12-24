/* Keyboard + SDL game controller input for N64 controller 1, with the
 * bindings the home menu edits (controls.ini). */

#include "oot_pc_input.h"
#include "controller.h"
#include "oot_pc_platform.h"

#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OOT_PC_STICK_RANGE 85
#define OOT_PC_DEFAULT_DEADZONE 24 /* percent; XInput's recommended 7849/32767 */
#define OOT_PC_AXIS_PRESS_THRESHOLD 16000
#define OOT_PC_TRIGGER_PRESS_THRESHOLD 8000
#define OOT_PC_CAPTURE_AXIS_THRESHOLD 20000

/* Controller input codes: buttons are SDL_GameControllerButton values, axis
 * halves are OOT_PC_PAD_AXIS + axis * 2 + (positive ? 1 : 0). */
#define OOT_PC_PAD_NONE (-1)
#define OOT_PC_PAD_AXIS 64
#define PAD_AXIS(axis, positive) (OOT_PC_PAD_AXIS + (axis) * 2 + ((positive) ? 1 : 0))

typedef enum OotPcBindingId {
    BIND_A,
    BIND_B,
    BIND_Z,
    BIND_START,
    BIND_L,
    BIND_R,
    BIND_CUP,
    BIND_CDOWN,
    BIND_CLEFT,
    BIND_CRIGHT,
    BIND_DUP,
    BIND_DDOWN,
    BIND_DLEFT,
    BIND_DRIGHT,
    BIND_STICK_UP,
    BIND_STICK_DOWN,
    BIND_STICK_LEFT,
    BIND_STICK_RIGHT,
    BIND_COUNT
} OotPcBindingId;

typedef struct OotPcBindingInfo {
    const char* name;    /* shown in the menu */
    const char* iniName; /* controls.ini key prefix */
    u16 button;          /* 0 for the stick directions */
    SDL_Scancode defaultKey;
    int defaultPad[2];
} OotPcBindingInfo;

typedef struct OotPcBinding {
    SDL_Scancode key;
    int pad[2];
} OotPcBinding;

static const OotPcBindingInfo sBindingInfo[BIND_COUNT] = {
    { "A", "a", BTN_A, SDL_SCANCODE_X, { SDL_CONTROLLER_BUTTON_A, OOT_PC_PAD_NONE } },
    { "B", "b", BTN_B, SDL_SCANCODE_C, { SDL_CONTROLLER_BUTTON_X, OOT_PC_PAD_NONE } },
#ifdef TARGET_VITA
    { "Z", "z", BTN_Z, SDL_SCANCODE_Z, { SDL_CONTROLLER_BUTTON_LEFTSHOULDER, OOT_PC_PAD_NONE } },
    { "Start", "start", BTN_START, SDL_SCANCODE_RETURN, { SDL_CONTROLLER_BUTTON_START, OOT_PC_PAD_NONE } },
    { "L", "l", BTN_L, SDL_SCANCODE_E, { SDL_CONTROLLER_BUTTON_Y, OOT_PC_PAD_NONE } },
#else
    { "Z", "z", BTN_Z, SDL_SCANCODE_Z, { PAD_AXIS(SDL_CONTROLLER_AXIS_TRIGGERLEFT, 1), OOT_PC_PAD_NONE } },
    { "Start", "start", BTN_START, SDL_SCANCODE_RETURN, { SDL_CONTROLLER_BUTTON_START, OOT_PC_PAD_NONE } },
    { "L", "l", BTN_L, SDL_SCANCODE_E, { SDL_CONTROLLER_BUTTON_LEFTSHOULDER, OOT_PC_PAD_NONE } },
#endif
    { "R", "r", BTN_R, SDL_SCANCODE_V,
      { SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, PAD_AXIS(SDL_CONTROLLER_AXIS_TRIGGERRIGHT, 1) } },
#ifdef TARGET_VITA
    { "C-Up", "c_up", BTN_CUP, SDL_SCANCODE_I, { PAD_AXIS(SDL_CONTROLLER_AXIS_RIGHTY, 0), OOT_PC_PAD_NONE } },
#else
    { "C-Up", "c_up", BTN_CUP, SDL_SCANCODE_I,
      { PAD_AXIS(SDL_CONTROLLER_AXIS_RIGHTY, 0), SDL_CONTROLLER_BUTTON_Y } },
#endif
    { "C-Down", "c_down", BTN_CDOWN, SDL_SCANCODE_K,
      { PAD_AXIS(SDL_CONTROLLER_AXIS_RIGHTY, 1), SDL_CONTROLLER_BUTTON_B } },
    { "C-Left", "c_left", BTN_CLEFT, SDL_SCANCODE_J, { PAD_AXIS(SDL_CONTROLLER_AXIS_RIGHTX, 0), OOT_PC_PAD_NONE } },
    { "C-Right", "c_right", BTN_CRIGHT, SDL_SCANCODE_L,
      { PAD_AXIS(SDL_CONTROLLER_AXIS_RIGHTX, 1), OOT_PC_PAD_NONE } },
    { "D-Up", "d_up", BTN_DUP, SDL_SCANCODE_UP, { SDL_CONTROLLER_BUTTON_DPAD_UP, OOT_PC_PAD_NONE } },
    { "D-Down", "d_down", BTN_DDOWN, SDL_SCANCODE_DOWN, { SDL_CONTROLLER_BUTTON_DPAD_DOWN, OOT_PC_PAD_NONE } },
    { "D-Left", "d_left", BTN_DLEFT, SDL_SCANCODE_LEFT, { SDL_CONTROLLER_BUTTON_DPAD_LEFT, OOT_PC_PAD_NONE } },
    { "D-Right", "d_right", BTN_DRIGHT, SDL_SCANCODE_RIGHT, { SDL_CONTROLLER_BUTTON_DPAD_RIGHT, OOT_PC_PAD_NONE } },
    { "Stick Up", "stick_up", 0, SDL_SCANCODE_W, { PAD_AXIS(SDL_CONTROLLER_AXIS_LEFTY, 0), OOT_PC_PAD_NONE } },
    { "Stick Down", "stick_down", 0, SDL_SCANCODE_S, { PAD_AXIS(SDL_CONTROLLER_AXIS_LEFTY, 1), OOT_PC_PAD_NONE } },
    { "Stick Left", "stick_left", 0, SDL_SCANCODE_A, { PAD_AXIS(SDL_CONTROLLER_AXIS_LEFTX, 0), OOT_PC_PAD_NONE } },
    { "Stick Right", "stick_right", 0, SDL_SCANCODE_D, { PAD_AXIS(SDL_CONTROLLER_AXIS_LEFTX, 1), OOT_PC_PAD_NONE } },
};

static const char* const sPadButtonNames[SDL_CONTROLLER_BUTTON_MAX] = {
    "A",      "B",       "X",      "Y",       "Back",    "Guide",   "Start",   "LS Click",
    "RS Click", "LB",    "RB",     "D-Up",    "D-Down",  "D-Left",  "D-Right", "Misc",
    "Paddle 1", "Paddle 2", "Paddle 3", "Paddle 4", "Touchpad",
};

static const char* const sPadAxisNames[SDL_CONTROLLER_AXIS_MAX][2] = {
    { "LS Left", "LS Right" }, { "LS Up", "LS Down" }, { "RS Left", "RS Right" },
    { "RS Up", "RS Down" },    { "LT-", "LT" },        { "RT-", "RT" },
};

static OotPcBinding sBindings[BIND_COUNT];
static int sDeadzone = OOT_PC_DEFAULT_DEADZONE;
static SDL_GameController* sController;
static OSContPad sPad;
static bool sMenuToggle;
static bool sFullscreenToggle;
static u32 sMenuButtons;
static bool sSuppressGame;
static int sCaptureIndex = -1;
static int sCaptureSlot;

/* ------------------------------------------------------------------------ */
/* Controller access */

static void OotPcInput_OpenFirstController(void) {
    int i;

    for (i = 0; i < SDL_NumJoysticks() && sController == NULL; i++) {
        if (SDL_IsGameController(i)) {
            sController = SDL_GameControllerOpen(i);
        }
    }
}

bool OotPcInput_IsControllerConnected(void) {
    return sController != NULL;
}

/* Signed axis value with the deadzone removed, rescaled to 0..32767 in the
 * code's direction; buttons give 0 or 32767. */
static int OotPcInput_PadValue(int code) {
    if (sController == NULL || code == OOT_PC_PAD_NONE) {
        return 0;
    }
    if (code >= OOT_PC_PAD_AXIS) {
        int axis = (code - OOT_PC_PAD_AXIS) / 2;
        int positive = (code - OOT_PC_PAD_AXIS) & 1;
        int value = SDL_GameControllerGetAxis(sController, (SDL_GameControllerAxis)axis);
        int deadzone = sDeadzone * 32767 / 100;

        if (!positive) {
            value = -value;
        }
        if (value <= deadzone) {
            return 0;
        }
        if (value > 32767) {
            value = 32767;
        }
        return (value - deadzone) * 32767 / (32767 - deadzone);
    }
    return SDL_GameControllerGetButton(sController, (SDL_GameControllerButton)code) ? 32767 : 0;
}

static bool OotPcInput_PadPressed(int code) {
    int threshold;

    if (code == OOT_PC_PAD_NONE) {
        return false;
    }
    if (code >= OOT_PC_PAD_AXIS) {
        int axis = (code - OOT_PC_PAD_AXIS) / 2;

        threshold = (axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)
                        ? OOT_PC_TRIGGER_PRESS_THRESHOLD
                        : OOT_PC_AXIS_PRESS_THRESHOLD;
        if (sController == NULL) {
            return false;
        }
        {
            int value = SDL_GameControllerGetAxis(sController, (SDL_GameControllerAxis)axis);

            return ((code - OOT_PC_PAD_AXIS) & 1) ? value > threshold : value < -threshold;
        }
    }
    return OotPcInput_PadValue(code) != 0;
}

/* ------------------------------------------------------------------------ */
/* Bindings */

int OotPcInput_GetBindingCount(void) {
    return BIND_COUNT;
}

const char* OotPcInput_GetBindingName(int index) {
    return (index >= 0 && index < BIND_COUNT) ? sBindingInfo[index].name : "";
}

static const char* OotPcInput_PadName(int code) {
    if (code >= OOT_PC_PAD_AXIS) {
        int axis = (code - OOT_PC_PAD_AXIS) / 2;

        if (axis < SDL_CONTROLLER_AXIS_MAX) {
            return sPadAxisNames[axis][(code - OOT_PC_PAD_AXIS) & 1];
        }
    } else if (code >= 0 && code < SDL_CONTROLLER_BUTTON_MAX) {
        return sPadButtonNames[code];
    }
    return "";
}

static int OotPcInput_PadFromName(const char* name) {
    int i;
    int axis;

    for (i = 0; i < SDL_CONTROLLER_BUTTON_MAX; i++) {
        if (SDL_strcasecmp(name, sPadButtonNames[i]) == 0) {
            return i;
        }
    }
    for (axis = 0; axis < SDL_CONTROLLER_AXIS_MAX; axis++) {
        for (i = 0; i < 2; i++) {
            if (SDL_strcasecmp(name, sPadAxisNames[axis][i]) == 0) {
                return PAD_AXIS(axis, i);
            }
        }
    }
    return OOT_PC_PAD_NONE;
}

void OotPcInput_GetBindingText(int index, int slot, char* buffer, size_t bufferSize) {
    const OotPcBinding* binding;
    const char* text = "";

    if (index < 0 || index >= BIND_COUNT || bufferSize == 0) {
        return;
    }
    binding = &sBindings[index];
    if (sCaptureIndex == index && sCaptureSlot == slot) {
        text = "...";
    } else if (slot == OOT_PC_BINDING_SLOT_KEY) {
        if (binding->key != SDL_SCANCODE_UNKNOWN) {
            text = SDL_GetScancodeName(binding->key);
        }
    } else if (slot == OOT_PC_BINDING_SLOT_PAD || slot == OOT_PC_BINDING_SLOT_PAD2) {
        text = OotPcInput_PadName(binding->pad[slot - OOT_PC_BINDING_SLOT_PAD]);
    }
    snprintf(buffer, bufferSize, "%s", (text[0] != '\0') ? text : "-");
}

void OotPcInput_ClearBinding(int index, int slot) {
    if (index < 0 || index >= BIND_COUNT) {
        return;
    }
    if (slot == OOT_PC_BINDING_SLOT_KEY) {
        sBindings[index].key = SDL_SCANCODE_UNKNOWN;
    } else if (slot == OOT_PC_BINDING_SLOT_PAD || slot == OOT_PC_BINDING_SLOT_PAD2) {
        sBindings[index].pad[slot - OOT_PC_BINDING_SLOT_PAD] = OOT_PC_PAD_NONE;
    }
}

void OotPcInput_BeginCapture(int index, int slot) {
    if (index >= 0 && index < BIND_COUNT && slot >= 0 && slot < OOT_PC_BINDING_SLOT_COUNT) {
        sCaptureIndex = index;
        sCaptureSlot = slot;
    }
}

bool OotPcInput_IsCapturing(void) {
    return sCaptureIndex >= 0;
}

static void OotPcInput_FinishCapture(int key, int pad) {
    OotPcBinding* binding = &sBindings[sCaptureIndex];
    int i;

    /* One input drives one N64 input: drop it from any other binding. */
    for (i = 0; i < BIND_COUNT; i++) {
        if (key != SDL_SCANCODE_UNKNOWN && sBindings[i].key == (SDL_Scancode)key) {
            sBindings[i].key = SDL_SCANCODE_UNKNOWN;
        }
        if (pad != OOT_PC_PAD_NONE) {
            if (sBindings[i].pad[0] == pad) {
                sBindings[i].pad[0] = OOT_PC_PAD_NONE;
            }
            if (sBindings[i].pad[1] == pad) {
                sBindings[i].pad[1] = OOT_PC_PAD_NONE;
            }
        }
    }
    if (sCaptureSlot == OOT_PC_BINDING_SLOT_KEY) {
        binding->key = (SDL_Scancode)key;
    } else {
        binding->pad[sCaptureSlot - OOT_PC_BINDING_SLOT_PAD] = pad;
    }
    sCaptureIndex = -1;
}

int OotPcInput_GetDeadzone(void) {
    return sDeadzone;
}

void OotPcInput_AdjustDeadzone(int delta) {
    sDeadzone += delta;
    if (sDeadzone < 0) {
        sDeadzone = 0;
    } else if (sDeadzone > 60) {
        sDeadzone = 60;
    }
}

void OotPcInput_ResetDefaults(void) {
    int i;

    for (i = 0; i < BIND_COUNT; i++) {
        sBindings[i].key = sBindingInfo[i].defaultKey;
        sBindings[i].pad[0] = sBindingInfo[i].defaultPad[0];
        sBindings[i].pad[1] = sBindingInfo[i].defaultPad[1];
    }
    sDeadzone = OOT_PC_DEFAULT_DEADZONE;
}

/* controls.ini: one "name = value" per line; '#' starts a comment. Keys use
 * SDL scancode names, controller inputs the names shown in the menu. */
int OotPcInput_Save(void) {
    char path[1024];
    FILE* file = fopen(OotPc_ResolvePath("controls.ini", path, sizeof(path)), "w");
    int i;

    if (file == NULL) {
        return -1;
    }
    fprintf(file, "# Ocarina of Time PC controls. Edit here or in the Esc menu.\n");
    fprintf(file, "deadzone = %d\n", sDeadzone);
    for (i = 0; i < BIND_COUNT; i++) {
        const OotPcBinding* binding = &sBindings[i];

        fprintf(file, "%s.key = %s\n", sBindingInfo[i].iniName,
                binding->key != SDL_SCANCODE_UNKNOWN ? SDL_GetScancodeName(binding->key) : "");
        fprintf(file, "%s.pad = %s\n", sBindingInfo[i].iniName, OotPcInput_PadName(binding->pad[0]));
        fprintf(file, "%s.pad2 = %s\n", sBindingInfo[i].iniName, OotPcInput_PadName(binding->pad[1]));
    }
    return (fclose(file) == 0) ? 0 : -1;
}

static char* OotPcInput_Trim(char* text) {
    char* end;

    while (*text == ' ' || *text == '\t') {
        text++;
    }
    end = text + strlen(text);
    while (end > text && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
        *--end = '\0';
    }
    return text;
}

int OotPcInput_Load(void) {
    char path[1024];
    char line[256];
    FILE* file = fopen(OotPc_ResolvePath("controls.ini", path, sizeof(path)), "r");

    if (file == NULL) {
        return -1;
    }
    while (fgets(line, sizeof(line), file) != NULL) {
        char* equals = strchr(line, '=');
        char* name;
        char* value;
        char* dot;
        int i;

        if (line[0] == '#' || equals == NULL) {
            continue;
        }
        *equals = '\0';
        name = OotPcInput_Trim(line);
        value = OotPcInput_Trim(equals + 1);
        if (strcmp(name, "deadzone") == 0) {
            sDeadzone = 0;
            OotPcInput_AdjustDeadzone(atoi(value));
            continue;
        }
        dot = strchr(name, '.');
        if (dot == NULL) {
            continue;
        }
        *dot++ = '\0';
        for (i = 0; i < BIND_COUNT; i++) {
            if (strcmp(name, sBindingInfo[i].iniName) != 0) {
                continue;
            }
            if (strcmp(dot, "key") == 0) {
                sBindings[i].key = (value[0] != '\0') ? SDL_GetScancodeFromName(value) : SDL_SCANCODE_UNKNOWN;
            } else if (strcmp(dot, "pad") == 0) {
                sBindings[i].pad[0] = OotPcInput_PadFromName(value);
            } else if (strcmp(dot, "pad2") == 0) {
                sBindings[i].pad[1] = OotPcInput_PadFromName(value);
            }
            break;
        }
    }
    fclose(file);
    return 0;
}

/* ------------------------------------------------------------------------ */

void OotPcInput_Init(void) {
    OotPcInput_ResetDefaults();
    OotPcInput_Load();
    OotPcInput_OpenFirstController();
}

bool OotPcInput_ConsumeMenuToggle(void) {
    bool toggle = sMenuToggle;

    sMenuToggle = false;
    return toggle;
}

bool OotPcInput_ConsumeFullscreenToggle(void) {
    bool toggle = sFullscreenToggle;

    sFullscreenToggle = false;
    return toggle;
}

u32 OotPcInput_GetMenuButtons(void) {
    return sMenuButtons;
}

void OotPcInput_SuppressGameInput(void) {
    sSuppressGame = true;
}

static void OotPcInput_HandleKeyDown(const SDL_KeyboardEvent* key) {
    SDL_Scancode scancode = key->keysym.scancode;

    if (key->repeat) {
        return;
    }
    if (sCaptureIndex >= 0) {
        if (scancode == SDL_SCANCODE_ESCAPE) {
            sCaptureIndex = -1;
        } else if (sCaptureSlot == OOT_PC_BINDING_SLOT_KEY) {
            OotPcInput_FinishCapture(scancode, OOT_PC_PAD_NONE);
        }
        return;
    }
    if (scancode == SDL_SCANCODE_ESCAPE) {
        sMenuToggle = true;
    } else if (scancode == SDL_SCANCODE_RETURN && (key->keysym.mod & KMOD_ALT)) {
        sFullscreenToggle = true;
    }
}

static void OotPcInput_HandlePadButton(int button) {
    if (sCaptureIndex >= 0) {
        if (button == SDL_CONTROLLER_BUTTON_BACK || button == SDL_CONTROLLER_BUTTON_GUIDE) {
            sCaptureIndex = -1;
        } else if (sCaptureSlot != OOT_PC_BINDING_SLOT_KEY) {
            OotPcInput_FinishCapture(SDL_SCANCODE_UNKNOWN, button);
        }
        return;
    }
    if (button == SDL_CONTROLLER_BUTTON_BACK || button == SDL_CONTROLLER_BUTTON_GUIDE) {
        sMenuToggle = true;
    }
}

static void OotPcInput_HandlePadAxis(int axis, int value) {
    if (sCaptureIndex < 0 || sCaptureSlot == OOT_PC_BINDING_SLOT_KEY) {
        return;
    }
    if (value > OOT_PC_CAPTURE_AXIS_THRESHOLD) {
        OotPcInput_FinishCapture(SDL_SCANCODE_UNKNOWN, PAD_AXIS(axis, 1));
    } else if (value < -OOT_PC_CAPTURE_AXIS_THRESHOLD && axis != SDL_CONTROLLER_AXIS_TRIGGERLEFT &&
               axis != SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
        OotPcInput_FinishCapture(SDL_SCANCODE_UNKNOWN, PAD_AXIS(axis, 0));
    }
}

static u32 OotPcInput_SampleMenuButtons(const Uint8* keys) {
    u32 buttons = 0;

    if (keys[SDL_SCANCODE_UP] || keys[SDL_SCANCODE_W]) {
        buttons |= OOT_PC_MENU_UP;
    }
    if (keys[SDL_SCANCODE_DOWN] || keys[SDL_SCANCODE_S]) {
        buttons |= OOT_PC_MENU_DOWN;
    }
    if (keys[SDL_SCANCODE_LEFT] || keys[SDL_SCANCODE_A]) {
        buttons |= OOT_PC_MENU_LEFT;
    }
    if (keys[SDL_SCANCODE_RIGHT] || keys[SDL_SCANCODE_D]) {
        buttons |= OOT_PC_MENU_RIGHT;
    }
    if (keys[SDL_SCANCODE_RETURN] || keys[SDL_SCANCODE_KP_ENTER] || keys[SDL_SCANCODE_SPACE]) {
        buttons |= OOT_PC_MENU_CONFIRM;
    }
    if (keys[SDL_SCANCODE_BACKSPACE]) {
        buttons |= OOT_PC_MENU_BACK;
    }
    if (keys[SDL_SCANCODE_DELETE]) {
        buttons |= OOT_PC_MENU_CLEAR;
    }
    if (sController != NULL) {
        int x = SDL_GameControllerGetAxis(sController, SDL_CONTROLLER_AXIS_LEFTX);
        int y = SDL_GameControllerGetAxis(sController, SDL_CONTROLLER_AXIS_LEFTY);

        if (SDL_GameControllerGetButton(sController, SDL_CONTROLLER_BUTTON_DPAD_UP) || y < -24000) {
            buttons |= OOT_PC_MENU_UP;
        }
        if (SDL_GameControllerGetButton(sController, SDL_CONTROLLER_BUTTON_DPAD_DOWN) || y > 24000) {
            buttons |= OOT_PC_MENU_DOWN;
        }
        if (SDL_GameControllerGetButton(sController, SDL_CONTROLLER_BUTTON_DPAD_LEFT) || x < -24000) {
            buttons |= OOT_PC_MENU_LEFT;
        }
        if (SDL_GameControllerGetButton(sController, SDL_CONTROLLER_BUTTON_DPAD_RIGHT) || x > 24000) {
            buttons |= OOT_PC_MENU_RIGHT;
        }
        if (SDL_GameControllerGetButton(sController, SDL_CONTROLLER_BUTTON_A) ||
            SDL_GameControllerGetButton(sController, SDL_CONTROLLER_BUTTON_START)) {
            buttons |= OOT_PC_MENU_CONFIRM;
        }
        if (SDL_GameControllerGetButton(sController, SDL_CONTROLLER_BUTTON_B)) {
            buttons |= OOT_PC_MENU_BACK;
        }
        if (SDL_GameControllerGetButton(sController, SDL_CONTROLLER_BUTTON_X)) {
            buttons |= OOT_PC_MENU_CLEAR;
        }
    }
    return buttons;
}

static void OotPcInput_SampleGame(const Uint8* keys, OSContPad* pad) {
    int stick[4]; /* up, down, left, right: 0..OOT_PC_STICK_RANGE */
    int i;

    for (i = 0; i < BIND_COUNT; i++) {
        const OotPcBinding* binding = &sBindings[i];

        if (sBindingInfo[i].button != 0) {
            if ((binding->key != SDL_SCANCODE_UNKNOWN && keys[binding->key]) ||
                OotPcInput_PadPressed(binding->pad[0]) || OotPcInput_PadPressed(binding->pad[1])) {
                pad->button |= sBindingInfo[i].button;
            }
        } else {
            int value = OotPcInput_PadValue(binding->pad[0]);
            int value2 = OotPcInput_PadValue(binding->pad[1]);

            if (value2 > value) {
                value = value2;
            }
            value = value * OOT_PC_STICK_RANGE / 32767;
            if (binding->key != SDL_SCANCODE_UNKNOWN && keys[binding->key]) {
                value = OOT_PC_STICK_RANGE;
            }
            stick[i - BIND_STICK_UP] = value;
        }
    }
    pad->stick_x = (s8)(stick[3] - stick[2]);
    pad->stick_y = (s8)(stick[0] - stick[1]);
}

void OotPcInput_Poll(void) {
    SDL_Event event;
    const Uint8* keys;

    while (SDL_PollEvent(&event)) {
        switch (event.type) {
            case SDL_QUIT:
                gOotPcQuitRequested = true;
                break;
            case SDL_KEYDOWN:
                OotPcInput_HandleKeyDown(&event.key);
                break;
            case SDL_CONTROLLERBUTTONDOWN:
                if (sController != NULL &&
                    event.cbutton.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(sController))) {
                    OotPcInput_HandlePadButton(event.cbutton.button);
                }
                break;
            case SDL_CONTROLLERAXISMOTION:
                if (sController != NULL &&
                    event.caxis.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(sController))) {
                    OotPcInput_HandlePadAxis(event.caxis.axis, event.caxis.value);
                }
                break;
            case SDL_CONTROLLERDEVICEADDED:
                OotPcInput_OpenFirstController();
                break;
            case SDL_CONTROLLERDEVICEREMOVED:
                if (sController != NULL &&
                    event.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(sController))) {
                    SDL_GameControllerClose(sController);
                    sController = NULL;
                    OotPcInput_OpenFirstController();
                }
                break;
            default:
                break;
        }
    }

    memset(&sPad, 0, sizeof(sPad));
    sMenuButtons = 0;
    if (gOotPcOptions.headless) {
        return;
    }
    keys = SDL_GetKeyboardState(NULL);
    sMenuButtons = OotPcInput_SampleMenuButtons(keys);
    OotPcInput_SampleGame(keys, &sPad);
    if (sSuppressGame) {
        if (sPad.button == 0) {
            sSuppressGame = false;
        } else {
            memset(&sPad, 0, sizeof(sPad));
        }
    }
}

void OotPcInput_ReadPads(OSContPad* pads, int count) {
    memset(pads, 0, sizeof(OSContPad) * count);
    if (count > 0) {
        pads[0] = sPad;
    }
}
