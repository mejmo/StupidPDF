#include "theme.h"
#include <dwmapi.h>
#include <uxtheme.h>
#include <algorithm>
#include <cmath>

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

HFONT IconFont(HDC dc, int px) {
    auto make = [&](const wchar_t* face) { return CreateFontW(-px, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face); };
    HFONT font = make(L"Segoe Fluent Icons");  // Windows 11
    wchar_t face[LF_FACESIZE] = L"";
    HGDIOBJ old = SelectObject(dc, font);
    GetTextFaceW(dc, _countof(face), face);
    SelectObject(dc, old);
    if (!lstrcmpiW(face, L"Segoe Fluent Icons")) return font;
    DeleteObject(font);
    return make(L"Segoe MDL2 Assets");  // Windows 10, same codes
}

void FillRound(DWORD* bits, int bw, int bh, RECT r, int radius, COLORREF color) {
    GdiFlush();
    for (int y = std::max(0, int(r.top)); y < std::min(bh, int(r.bottom)); y++)
        for (int x = std::max(0, int(r.left)); x < std::min(bw, int(r.right)); x++) {
            double dx = std::max({r.left + radius - x - 0.5, x + 0.5 - (r.right - radius), 0.0});
            double dy = std::max({r.top + radius - y - 0.5, y + 0.5 - (r.bottom - radius), 0.0});
            double a = std::min(1.0, std::max(0.0, radius - std::sqrt(dx * dx + dy * dy) + 0.5));
            DWORD& p = bits[size_t(y) * bw + x];
            auto mix = [&](int shift, int to) {
                int from = p >> shift & 255;
                return DWORD(from + (to - from) * a + 0.5) << shift;
            };
            p = mix(16, GetRValue(color)) | mix(8, GetGValue(color)) | mix(0, GetBValue(color));
        }
}
