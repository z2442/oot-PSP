#ifndef OOT_PC_INPUT_H
#define OOT_PC_INPUT_H

#include <stdbool.h>
#include <stddef.h>

#include "ultra64.h"

/* Keyboard and SDL game controller -> N64 controller 1, remappable through
 * the home menu and saved to controls.ini next to the executable. */
void OotPcInput_Init(void);
/* Pumps SDL events (window close, controller hotplug, menu keys, binding
 * capture) and samples input. */
void OotPcInput_Poll(void);
void OotPcInput_ReadPads(OSContPad* pads, int count);

/* --- Home menu navigation (fixed keys, not remappable) --- */
#define OOT_PC_MENU_UP (1 << 0)
#define OOT_PC_MENU_DOWN (1 << 1)
#define OOT_PC_MENU_LEFT (1 << 2)
#define OOT_PC_MENU_RIGHT (1 << 3)
#define OOT_PC_MENU_CONFIRM (1 << 4)
#define OOT_PC_MENU_BACK (1 << 5)
#define OOT_PC_MENU_CLEAR (1 << 6)

/* True once per press of Esc or the controller's Back/Guide button. */
bool OotPcInput_ConsumeMenuToggle(void);
/* True once per Alt+Enter. */
bool OotPcInput_ConsumeFullscreenToggle(void);
/* Menu buttons currently held (OOT_PC_MENU_*). */
u32 OotPcInput_GetMenuButtons(void);
/* The game sees no input until every bound input has been released, so the
 * key that closed the menu does not also act in the game. */
void OotPcInput_SuppressGameInput(void);

/* --- Bindings (controller mapping screen) --- */
#define OOT_PC_BINDING_SLOT_KEY 0
#define OOT_PC_BINDING_SLOT_PAD 1
#define OOT_PC_BINDING_SLOT_PAD2 2
#define OOT_PC_BINDING_SLOT_COUNT 3

int OotPcInput_GetBindingCount(void);
const char* OotPcInput_GetBindingName(int index);
void OotPcInput_GetBindingText(int index, int slot, char* buffer, size_t bufferSize);
void OotPcInput_ClearBinding(int index, int slot);
/* The next key (key slot) or controller button/axis (pad slots) becomes the
 * binding; Esc cancels. */
void OotPcInput_BeginCapture(int index, int slot);
bool OotPcInput_IsCapturing(void);
int OotPcInput_GetDeadzone(void); /* percent of the stick range */
void OotPcInput_AdjustDeadzone(int delta);
bool OotPcInput_IsControllerConnected(void);
void OotPcInput_ResetDefaults(void);
int OotPcInput_Load(void);
int OotPcInput_Save(void);

#endif
