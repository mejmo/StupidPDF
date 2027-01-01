// Dark title bar, menus and scrollbars.
#pragma once
#include <windows.h>

void ApplyTheme(HWND window, bool dark);
void ThemeControl(HWND control, bool dark);
HFONT IconFont(HDC dc, int px);  // Windows' own icons, as a new font
// A rectangle with smooth corners, which GDI doesn't have, in a 32-bit bitmap from the top down.
void FillRound(DWORD* bits, int width, int height, RECT r, int radius, COLORREF color);
