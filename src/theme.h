// Dark title bar, menus and scrollbars.
#pragma once
#include <windows.h>

void ApplyTheme(HWND window, bool dark);
void ThemeControl(HWND control, bool dark);
// Draws the menu bar when dark. True if the message is dealt with.
bool DarkMenuBar(HWND window, UINT msg, WPARAM wp, LPARAM lp);
// Covers the light line Windows leaves under the menu bar. Call after the frame has been drawn.
void DarkMenuLine(HWND window);
