#include "theme.h"
#include <dwmapi.h>
#include <uxtheme.h>
#include <cstdlib>

// Windows has no documented way to get dark menus. Everything undocumented here is what Notepad++ and others
// rely on too, and if it ever goes away the menus are just light again.
void ThemeControl(HWND control, bool dark) { SetWindowTheme(control, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr); }

void ApplyTheme(HWND window, bool dark) {
    BOOL on = dark;
    DwmSetWindowAttribute(window, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &on, sizeof on);
    if (HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        // Windows 10 1903 and later; these ordinals meant something else before.
        OSVERSIONINFOEXW v{sizeof v};
        v.dwBuildNumber = 18362;
        if (VerifyVersionInfoW(&v, VER_BUILDNUMBER, VerSetConditionMask(0, VER_BUILDNUMBER, VER_GREATER_EQUAL))) {
            auto allow = reinterpret_cast<BOOL(WINAPI*)(HWND, BOOL)>(GetProcAddress(ux, MAKEINTRESOURCEA(133)));
            auto mode = reinterpret_cast<int(WINAPI*)(int)>(GetProcAddress(ux, MAKEINTRESOURCEA(135)));
            auto flush = reinterpret_cast<void(WINAPI*)()>(GetProcAddress(ux, MAKEINTRESOURCEA(136)));
            if (mode) mode(dark ? 2 : 3);  // force dark : force light
            if (allow) allow(window, dark);
            if (flush) flush();
        }
    }
    ThemeControl(window, dark);
    DrawMenuBar(window);
}
