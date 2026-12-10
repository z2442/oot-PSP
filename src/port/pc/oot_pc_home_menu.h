#ifndef OOT_PC_HOME_MENU_H
#define OOT_PC_HOME_MENU_H

/* The PSP port's home menu (oot_psp_home_menu.c) for the PC, opened with Esc
 * or the controller's Back button. The game is paused while it is open. */

#include <stdbool.h>

struct Color_RGB8;

typedef enum OotPcHomeMenuResult {
    OOT_PC_HOME_MENU_RESULT_NONE,
    OOT_PC_HOME_MENU_RESULT_EXIT_GAME
} OotPcHomeMenuResult;

void OotPcHomeMenu_RequestOpen(void);
bool OotPcHomeMenu_IsOpen(void);
/* Handles input and draws one menu frame; tunicColor (may be NULL) tints the
 * highlight like the PSP menu. */
OotPcHomeMenuResult OotPcHomeMenu_RunFrame(const struct Color_RGB8* tunicColor);
/* Debug (--menu-keys): menu input replayed from a string, one step every few
 * frames: u d l r (move), a (confirm), b (back), x (clear), e (Esc). */
void OotPcHomeMenu_SetScript(const char* script);

#endif
