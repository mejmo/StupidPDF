#include "toolbar.h"
#include <windowsx.h>
#include <commctrl.h>
#include <algorithm>
#include <cmath>
#include <string>
#include "resource.h"
#include "theme.h"

using std::max;
using std::min;

struct Item {
    int id;
    wchar_t icon;  // in Windows' icon font; 0: a box with a value
    const wchar_t *label, *tip;
    int group;      // separated by lines; from kRight on at the right edge
    int keep;       // in a narrow window the lowest go first. The menu has them all.
    bool document;  // needs one
};
static const int kRight = 3;
static const Item kItems[] = {
    {ID_OUTLINE, 0xE8A0, L"Contents", L"Table of contents (F9)", 0, 7, true},
    {ID_OPEN, 0xE838, L"Open", L"Open (Ctrl+O)", 0, 11, false},
    {ID_PRINT, 0xE749, L"Print", L"Print (Ctrl+P)", 0, 5, true},
    {ID_PREVPAGE, 0xE70E, L"Previous", L"Previous page (Left)", 1, 8, true},
    {ID_GOTO, 0, L"", L"Go to page (Ctrl+G)", 1, 10, true},
    {ID_NEXTPAGE, 0xE70D, L"Next", L"Next page (Right)", 1, 8, true},
    {ID_ZOOMOUT, 0xE71F, L"Zoom out", L"Zoom out (Ctrl+minus)", 2, 9, true},
    {ID_ZOOMMENU, 0, L"", L"Zoom", 2, 4, true},
    {ID_ZOOMIN, 0xE8A3, L"Zoom in", L"Zoom in (Ctrl+plus)", 2, 9, true},
    {ID_FITWIDTH, 0xE9A6, L"Fit width", L"Fit width (Ctrl+1)", 2, 3, true},
    {ID_ROTATERIGHT, 0xE7AD, L"Rotate", L"Rotate right (Ctrl+Right)", 2, 1, true},
    {ID_OCR, 0xE8FE, L"OCR", L"Recognize text on this page (Ctrl+R)", 3, 6, true},
    {ID_FIND, 0xE721, L"Find", L"Find (Ctrl+F)", 3, 12, true},
    {ID_DARK, 0xE708, L"Dark", L"Dark mode (Ctrl+D)", 3, 2, false},
    {ID_MENU, 0xE700, L"Menu", L"Menu (Alt)", 4, 99, false},
};
static const int kCount = _countof(kItems);

struct Colors { COLORREF bar, text, label, off, line, hot, down, accent; };
static const Colors kLight = {RGB(255, 255, 255), RGB(27, 28, 31), RGB(80, 83, 89), RGB(172, 175, 180), RGB(213, 216, 221),
                              RGB(236, 238, 242), RGB(222, 225, 231), RGB(200, 39, 43)};
static const Colors kDark = {RGB(32, 33, 36), RGB(255, 255, 255), RGB(190, 193, 199), RGB(104, 107, 113), RGB(67, 69, 75),
                             RGB(52, 54, 58), RGB(68, 70, 76), RGB(255, 138, 132)};

static bool g_labels = true, g_started, g_tracking;
static BarState g_state;
static int g_hot = -1, g_pressed = -1, g_held = -1;
static RECT g_rects[kCount];  // in the bar; empty: no room
static HWND g_tip;
static UINT g_dpi;
static HFONT g_icons, g_small, g_text;

static int Px(int v) { return MulDiv(v, g_dpi, 96); }

int BarHeight(HWND window) {
    if (!(GetWindowLongW(window, GWL_STYLE) & WS_CAPTION)) return 0;
    return MulDiv(g_labels ? 60 : 42, GetDpiForWindow(window), 96);
}
void BarLabels(bool on) { g_labels = on; }
void BarStart() { g_started = true; }

// Where the bar is, relative to the window.
static RECT Place(HWND window) {
    RECT w;
    POINT c{0, 0};
    GetWindowRect(window, &w);
    ClientToScreen(window, &c);
    int x = c.x - w.left, y = c.y - w.top;
    return {x, y - BarHeight(window), w.right - w.left - x, y};
}

static void MakeFonts(HDC dc, UINT dpi) {
    if (g_dpi == dpi) return;
    g_dpi = dpi;
    for (HFONT f : {g_icons, g_small, g_text})
        if (f) DeleteObject(f);
    auto make = [](int px, const wchar_t* face) {
        return CreateFontW(-Px(px), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
    };
    g_icons = make(20, L"Segoe Fluent Icons");  // Windows 11
    wchar_t face[LF_FACESIZE] = L"";
    HGDIOBJ old = SelectObject(dc, g_icons);
    GetTextFaceW(dc, _countof(face), face);
    SelectObject(dc, old);
    if (lstrcmpiW(face, L"Segoe Fluent Icons")) {
        DeleteObject(g_icons);
        g_icons = make(20, L"Segoe MDL2 Assets");  // Windows 10, same codes
    }
    g_small = make(12, L"Segoe UI");
    g_text = make(14, L"Segoe UI");
}

static int TextWidth(HDC dc, const std::wstring& s) {
    SIZE z{};
    HGDIOBJ old = SelectObject(dc, g_text);
    GetTextExtentPoint32W(dc, s.c_str(), int(s.size()), &z);
    SelectObject(dc, old);
    return z.cx;
}
static int PageBoxWidth(HDC dc) { return max(Px(30), TextWidth(dc, std::wstring(std::to_wstring(g_state.pages).size(), L'0')) + Px(14)); }
static std::wstring OfPages() { return g_state.pages ? L"/ " + std::to_wstring(g_state.pages) : L""; }

static void Arrange(HDC dc, int width, int height) {
    int widths[kCount], gap = Px(13), pad = Px(6), lowest = 0;
    for (int i = 0; i < kCount; i++) {
        widths[i] = Px(g_labels ? 56 : 42);
        if (kItems[i].id == ID_GOTO) widths[i] = PageBoxWidth(dc) + TextWidth(dc, OfPages()) + Px(16);
        if (kItems[i].id == ID_ZOOMMENU) widths[i] = TextWidth(dc, L"0000%") + Px(22);
    }
    // Leave out the least important until the rest fits.
    for (;; lowest++) {
        int total = 2 * pad, group = -1;
        for (int i = 0; i < kCount; i++) {
            if (kItems[i].keep < lowest) continue;
            if (group >= 0 && kItems[i].group != group) total += gap;
            group = kItems[i].group;
            total += widths[i];
        }
        if (total <= width || lowest >= 99) break;
    }
    auto set = [&](int i, int x) { g_rects[i] = {x, Px(4), x + widths[i], height - Px(5)}; };
    int x = pad, group = -1;
    for (int i = 0; i < kCount; i++) {
        g_rects[i] = {};
        if (kItems[i].group >= kRight || kItems[i].keep < lowest) continue;
        if (group >= 0 && kItems[i].group != group) x += gap;
        group = kItems[i].group;
        set(i, x);
        x += widths[i];
    }
    x = width - pad;
    group = -1;
    for (int i = kCount - 1; i >= 0 && kItems[i].group >= kRight; i--) {
        if (kItems[i].keep < lowest) continue;
        if (group >= 0 && kItems[i].group != group) x -= gap;
        group = kItems[i].group;
        x -= widths[i];
        set(i, x);
    }
}

// GDI has no smooth corners.
static void FillRound(DWORD* bits, int bw, int bh, RECT r, int radius, COLORREF color) {
    GdiFlush();
    for (int y = max(0, int(r.top)); y < min(bh, int(r.bottom)); y++)
        for (int x = max(0, int(r.left)); x < min(bw, int(r.right)); x++) {
            double dx = max({r.left + radius - x - 0.5, x + 0.5 - (r.right - radius), 0.0});
            double dy = max({r.top + radius - y - 0.5, y + 0.5 - (r.bottom - radius), 0.0});
            double a = min(1.0, max(0.0, radius - std::sqrt(dx * dx + dy * dy) + 0.5));
            DWORD& p = bits[size_t(y) * bw + x];
            auto mix = [&](int shift, int to) {
                int from = p >> shift & 255;
                return DWORD(from + (to - from) * a + 0.5) << shift;
            };
            p = mix(16, GetRValue(color)) | mix(8, GetGValue(color)) | mix(0, GetBValue(color));
        }
}

static bool Enabled(int i) { return g_state.pages || !kItems[i].document; }

static void DrawItem(HDC dc, DWORD* bits, int bw, int bh, int i, const Colors& c) {
    const Item& k = kItems[i];
    RECT r = g_rects[i];
    bool on = Enabled(i);
    bool down = on && (i == g_held || (i == g_pressed && i == g_hot) || (k.id == ID_OUTLINE && g_state.contents) ||
                       (k.id == ID_FITWIDTH && g_state.fitWidth) || (k.id == ID_FIND && g_state.search));
    bool hot = on && i == g_hot && (g_pressed < 0 || g_pressed == i);
    const UINT f = DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
    SetTextColor(dc, on ? c.text : c.off);
    if (!k.icon) {
        bool page = k.id == ID_GOTO;
        int middle = (r.top + r.bottom) / 2, line = max(1, Px(1));
        RECT box{r.left + Px(4), middle - Px(14), r.right - Px(4), middle + Px(14)};
        if (page) box.right = box.left + PageBoxWidth(dc);
        RECT in = box;
        InflateRect(&in, -line, -line);
        FillRound(bits, bw, bh, box, Px(5), on ? c.label : c.line);
        FillRound(bits, bw, bh, in, Px(5) - line, down ? c.down : hot ? c.hot : c.bar);
        if (!on) return;
        SelectObject(dc, g_text);
        std::wstring t = page ? std::to_wstring(g_state.page) : std::to_wstring(g_state.zoom) + L"%";
        DrawTextW(dc, t.c_str(), -1, &box, f);
        RECT rest{box.right + Px(6), r.top, r.right + Px(8), r.bottom};
        if (page) DrawTextW(dc, OfPages().c_str(), -1, &rest, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        return;
    }
    if (down || hot) {
        RECT b = r;
        InflateRect(&b, -Px(1), 0);
        FillRound(bits, bw, bh, b, Px(6), down ? c.down : c.hot);
    }
    bool light = k.id == ID_DARK && g_state.dark, alert = k.id == ID_OCR && g_state.noText && on;
    wchar_t icon[2] = {light ? wchar_t(0xE706) : k.icon, 0};
    if (alert) SetTextColor(dc, c.accent);
    RECT top = r;
    if (g_labels) top = {r.left, r.top + Px(5), r.right, r.top + Px(31)};
    // Drawn twice: the font's lines are faint, and its bold is too heavy.
    SelectObject(dc, g_icons);
    DrawTextW(dc, icon, 1, &top, f);
    DrawTextW(dc, icon, 1, &top, f);
    if (!g_labels) return;
    if (on && !alert) SetTextColor(dc, c.label);
    RECT name{r.left - Px(4), r.top + Px(31), r.right + Px(4), r.bottom - Px(2)};
    SelectObject(dc, g_small);
    DrawTextW(dc, light ? L"Light" : k.label, -1, &name, f);
}

static void Draw(HWND window, bool changed) {
    static HDC mem;
    static DWORD* bits;
    static HBITMAP bmp;
    static int bw, bh;
    static bool drawn;
    if (!BarHeight(window) || IsIconic(window)) return;
    RECT at = Place(window);
    int w = at.right - at.left, h = at.bottom - at.top;
    if (w <= 0) return;
    HDC dc = GetWindowDC(window);
    const Colors& c = g_state.dark ? kDark : kLight;
    if (!g_started) {
        SetDCBrushColor(dc, c.bar);
        FillRect(dc, &at, HBRUSH(GetStockObject(DC_BRUSH)));
        ReleaseDC(window, dc);
        return;
    }
    if (!mem) mem = CreateCompatibleDC(dc);
    UINT dpi = GetDpiForWindow(window);
    if (w != bw || h != bh) {
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof bi.bmiHeader, w, -h, 1, 32, BI_RGB};
        void* p = nullptr;
        HBITMAP b = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
        if (!b) { ReleaseDC(window, dc); return; }
        SelectObject(mem, b);
        if (bmp) DeleteObject(bmp);
        bmp = b;
        bits = static_cast<DWORD*>(p);
        bw = w;
        bh = h;
        drawn = false;
    }
    if (changed || !drawn || dpi != g_dpi) {
        drawn = true;
        SelectObject(mem, GetStockObject(SYSTEM_FONT));  // so that the others can be deleted
        MakeFonts(mem, dpi);
        Arrange(mem, w, h);
        auto fill = [&](RECT r, COLORREF color) {
            SetDCBrushColor(mem, color);
            FillRect(mem, &r, HBRUSH(GetStockObject(DC_BRUSH)));
        };
        fill({0, 0, w, h}, c.bar);
        fill({0, h - 1, w, h}, c.line);
        SetBkMode(mem, TRANSPARENT);
        int last = -1;
        for (int i = 0; i < kCount; i++) {
            if (IsRectEmpty(&g_rects[i])) continue;
            if (last >= 0 && kItems[i].group != kItems[last].group && kItems[i].group != kRight) {
                int x = g_rects[i].left - Px(7);
                fill({x, Px(12), x + 1, h - Px(13)}, c.line);
            }
            last = i;
            DrawItem(mem, bits, w, h, i, c);
        }
    }
    BitBlt(dc, at.left, at.top, w, h, mem, 0, 0, SRCCOPY);
    ReleaseDC(window, dc);
}

void BarUpdate(HWND window, const BarState& state) {
    static bool first = true;
    if (state == g_state && g_started && !first) return;
    first = !g_started;
    g_state = state;
    Draw(window, true);
}

static int HitTest(HWND window, POINT screen) {
    if (!BarHeight(window)) return -1;
    RECT w, at = Place(window);
    GetWindowRect(window, &w);
    POINT p{screen.x - w.left - at.left, screen.y - w.top - at.top};
    for (int i = 0; i < kCount; i++)
        if (PtInRect(&g_rects[i], p)) return i;
    return -1;
}

static int Find(int id) {
    for (int i = 0; i < kCount; i++)
        if (kItems[i].id == id) return i;
    return -1;
}

bool BarButton(HWND window, int id, RECT& screen) {
    int i = Find(id);
    if (i < 0 || !BarHeight(window) || IsRectEmpty(&g_rects[i])) return false;
    RECT w, at = Place(window);
    GetWindowRect(window, &w);
    screen = g_rects[i];
    OffsetRect(&screen, w.left + at.left, w.top + at.top);
    return true;
}

static void HideTip(HWND window) {
    TOOLINFOW t{sizeof t};
    t.hwnd = window;
    if (g_tip) SendMessageW(g_tip, TTM_TRACKACTIVATE, FALSE, LPARAM(&t));
}

static void ShowTip(HWND window, int i) {
    RECT r;
    if (!BarButton(window, kItems[i].id, r)) return;
    TOOLINFOW t{sizeof t, TTF_TRACK | TTF_ABSOLUTE, window};
    t.lpszText = const_cast<wchar_t*>(kItems[i].tip);
    if (!g_tip) {
        INITCOMMONCONTROLSEX ic{sizeof ic, ICC_BAR_CLASSES};
        InitCommonControlsEx(&ic);
        g_tip = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TRANSPARENT, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, 0, 0, 0, 0,
                                window, nullptr, nullptr, nullptr);
        SendMessageW(g_tip, TTM_ADDTOOLW, 0, LPARAM(&t));
    }
    ThemeControl(g_tip, g_state.dark);
    SendMessageW(g_tip, TTM_UPDATETIPTEXTW, 0, LPARAM(&t));
    SendMessageW(g_tip, TTM_TRACKPOSITION, 0, MAKELPARAM(r.left, r.bottom + Px(8)));
    SendMessageW(g_tip, TTM_TRACKACTIVATE, TRUE, LPARAM(&t));
}

static void SetHot(HWND window, int i) {
    if (i == g_hot) return;
    g_hot = i;
    HideTip(window);
    Draw(window, true);
}

void BarHold(HWND window, int id) {
    g_held = Find(id);
    HideTip(window);
    Draw(window, true);
}

static void Click(HWND window, int i) {
    int id = kItems[i].id;
    if (id == ID_FIND && g_state.search) id = ID_CLOSEFIND;
    PostMessageW(window, WM_COMMAND, id, 0);
}

bool BarMessage(HWND window, UINT msg, WPARAM wp, LPARAM lp, LRESULT& result) {
    POINT at{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    result = 0;
    switch (msg) {
        case WM_NCPAINT:
        case WM_NCACTIVATE:
            result = DefWindowProcW(window, msg, wp, lp);
            Draw(window, false);
            return true;
        case WM_NCCALCSIZE:
            result = DefWindowProcW(window, msg, wp, lp);
            // The first rectangle is the client area in both forms of this message.
            if (!IsIconic(window)) {
                RECT& r = *reinterpret_cast<RECT*>(lp);
                r.top = min(r.top + BarHeight(window), r.bottom);
            }
            return true;
        case WM_NCHITTEST: {
            result = DefWindowProcW(window, msg, wp, lp);
            if (result == HTCLIENT || (result >= HTSIZEFIRST && result <= HTSIZELAST) || !BarHeight(window)) return true;
            RECT w, r = Place(window);
            GetWindowRect(window, &w);
            OffsetRect(&r, w.left, w.top);
            if (PtInRect(&r, at)) result = HTOBJECT;
            return true;
        }
        case WM_NCMOUSEMOVE: {
            int i = wp == HTOBJECT ? HitTest(window, at) : -1;
            bool moved = i != g_hot;
            SetHot(window, i);
            if (i >= 0 && (moved || !g_tracking)) {
                TRACKMOUSEEVENT t{sizeof t, TME_LEAVE | TME_HOVER | TME_NONCLIENT, window, HOVER_DEFAULT};
                g_tracking = TrackMouseEvent(&t) != 0;
            }
            return false;
        }
        case WM_NCMOUSEHOVER:
            if (g_hot >= 0 && g_pressed < 0 && g_held < 0) ShowTip(window, g_hot);
            return true;
        case WM_NCMOUSELEAVE:
            g_tracking = false;
            if (g_pressed < 0) SetHot(window, -1);
            return false;
        case WM_NCLBUTTONDOWN:
        case WM_NCLBUTTONDBLCLK: {  // quick clicks on the same button
            if (wp != HTOBJECT) return false;
            int i = HitTest(window, at);
            HideTip(window);
            if (i < 0 || !Enabled(i)) return true;
            g_hot = i;
            if (kItems[i].id == ID_MENU || kItems[i].id == ID_ZOOMMENU) {  // menus open at once
                Click(window, i);
                return true;
            }
            SetCapture(window);
            g_pressed = i;
            Draw(window, true);
            return true;
        }
        case WM_NCRBUTTONDOWN:
        case WM_NCRBUTTONUP:
        case WM_NCRBUTTONDBLCLK: return wp == HTOBJECT;
        case WM_MOUSEMOVE:
        case WM_LBUTTONUP: {
            if (g_pressed < 0) return false;
            ClientToScreen(window, &at);
            int i = HitTest(window, at), pressed = g_pressed;
            SetHot(window, i);
            if (msg == WM_MOUSEMOVE) return true;
            ReleaseCapture();
            if (i == pressed) Click(window, i);
            return true;
        }
        case WM_CAPTURECHANGED:
            if (g_pressed < 0) return false;
            g_pressed = g_hot = -1;  // the next move finds out again
            Draw(window, true);
            return true;
        case WM_BAR_WHERE: {
            RECT r;
            if (!BarButton(window, int(wp), r)) return true;
            POINT p{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
            ScreenToClient(window, &p);
            result = MAKELPARAM(p.x, p.y);
            return true;
        }
    }
    return false;
}
