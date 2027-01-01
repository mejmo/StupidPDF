// The toolbar: one row of icons under the title bar. It is part of the window's frame, like a menu bar, so it takes
// no part in the layout of the document. Clicks arrive as WM_COMMAND.
#pragma once
#include <windows.h>

struct BarState {
    int page = 0, pages = 0;  // pages 0: no document
    int zoom = 100;
    bool contents = false, fitWidth = false, search = false, dark = false;
    bool update = false;  // there is something new in the menu
    bool noText = false;  // the page is only a picture: point out OCR
    bool operator==(const BarState&) const = default;
};

int BarHeight(HWND window);  // 0 in full screen
void BarLabels(bool on);     // names under the icons; the window's frame has to be recalculated afterwards
void BarStart();             // until this only an empty bar is painted, which takes no time
void BarUpdate(HWND window, const BarState& state);  // repaints if something changed
bool BarMessage(HWND window, UINT msg, WPARAM wp, LPARAM lp, LRESULT& result);  // true if dealt with
void BarHold(HWND window, int id);                  // keeps a button pressed while its menu is open; 0: none
bool BarButton(HWND window, int id, RECT& screen);  // false if there is no room for it now

// Asks for the middle of button wParam in client coordinates, as a POINTS. For the tests.
#define WM_BAR_WHERE (WM_APP + 200)
