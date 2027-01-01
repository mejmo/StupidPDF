#include "theme.h"
#include <dwmapi.h>
#include <uxtheme.h>
#include <cstdlib>

// Windows has no documented way to get dark menus. Everything undocumented here is what Notepad++ and others
// rely on too, and if it ever goes away the menus are just light again.
enum { WM_UAHDRAWMENU = 0x91, WM_UAHDRAWMENUITEM = 0x92 };
struct UahMenu { HMENU menu; HDC dc; DWORD flags; };
struct UahMenuItem { int position; DWORD metrics[8]; DWORD popupMetrics[5]; };
struct UahDrawMenuItem { DRAWITEMSTRUCT dis; UahMenu um; UahMenuItem umi; };

static const COLORREF kBar = RGB(32, 33, 36), kBarHot = RGB(66, 68, 72), kBarText = RGB(232, 232, 232);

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

static RECT BarRect(HWND window) {
    MENUBARINFO mbi{sizeof mbi};
    RECT w{};
    GetWindowRect(window, &w);
    if (!GetMenuBarInfo(window, OBJID_MENU, 0, &mbi)) return {};
    OffsetRect(&mbi.rcBar, -w.left, -w.top);
    return mbi.rcBar;
}

bool DarkMenuBar(HWND window, UINT msg, WPARAM, LPARAM lp) {
    static HBRUSH bar = CreateSolidBrush(kBar), hot = CreateSolidBrush(kBarHot);
    if (msg == WM_UAHDRAWMENU) {
        RECT r = BarRect(window);
        FillRect(reinterpret_cast<UahMenu*>(lp)->dc, &r, bar);
        return true;
    }
    if (msg == WM_UAHDRAWMENUITEM) {
        auto* d = reinterpret_cast<UahDrawMenuItem*>(lp);
        wchar_t text[64] = L"";
        MENUITEMINFOW mi{sizeof mi, MIIM_STRING};
        mi.dwTypeData = text;
        mi.cch = _countof(text) - 1;
        GetMenuItemInfoW(d->um.menu, d->umi.position, TRUE, &mi);
        UINT state = d->dis.itemState;
        FillRect(d->um.dc, &d->dis.rcItem, state & (ODS_HOTLIGHT | ODS_SELECTED) ? hot : bar);
        SetBkMode(d->um.dc, TRANSPARENT);
        SetTextColor(d->um.dc, state & ODS_INACTIVE ? RGB(150, 150, 150) : kBarText);
        DrawTextW(d->um.dc, text, -1, &d->dis.rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE | (state & ODS_NOACCEL ? DT_HIDEPREFIX : 0));
        return true;
    }
    return false;
}

void DarkMenuLine(HWND window) {
    if (!GetMenu(window)) return;
    RECT r = BarRect(window);
    r.top = r.bottom;
    r.bottom += 1;
    HDC dc = GetWindowDC(window);
    HBRUSH b = CreateSolidBrush(kBar);
    FillRect(dc, &r, b);
    DeleteObject(b);
    ReleaseDC(window, dc);
}
