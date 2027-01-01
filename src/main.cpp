// StupidPDF: window, scrolling, zooming and text selection. See engine.h for the PDF side.
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>
#include "engine.h"
#include "print.h"
#include "resource.h"

using std::max;
using std::min;

static const wchar_t kApp[] = L"StupidPDF";
static const wchar_t kRegKey[] = L"Software\\StupidPDF";
static const COLORREF kBackground = RGB(82, 86, 89);
static const double kMaxWhole = 16e6;  // pages with more pixels than this are kept blurry + a sharp visible part
static const double kMinZoom = 0.1, kMaxZoom = 32;
enum { TIMER_HINT = 1, TIMER_DRAG };

enum class Fit { Auto, Width, Page, None };

static HINSTANCE g_inst;
static HWND g_wnd;
static Engine g_eng;
static std::wstring g_path, g_message, g_hint;
static std::wstring g_bench;  // --bench: write timings to this file and quit

// Layout. Document coordinates are pixels at the current zoom.
static std::vector<PageSize> g_sizes;
static std::vector<LONGLONG> g_tops;
static LONGLONG g_docH;
static int g_docW, g_cw, g_ch, g_dpi = 96;
static double g_zoom = 1;  // 1 = 100%
static Fit g_fit = Fit::Auto;
static LONGLONG g_sx, g_sy;
static bool g_inLayout;

// Where to return to once a reload has finished.
struct Anchor { int page; double x, y; int cx, cy; };
static bool g_reloading;
static Anchor g_reloadAnchor;

static TextPos g_selA, g_selB;  // anchor and moving end
static bool g_selecting, g_panning;
static POINT g_panFrom;
static LONGLONG g_panX, g_panY;
static int g_menuPage = -1;
static bool g_printing, g_closeAfterPrint;

// Search bar. The text box is a real control; the rest of the bar is painted.
static HWND g_edit;
static bool g_searchOpen, g_hasMatch;
static Match g_match;       // the current one
static int g_pendingFind;   // +1 / -1: go there once found; 0: nothing to do
static TextPos g_findFrom;  // where a new search starts looking

static HDC g_back;
static HBITMAP g_backBmp;
static int g_backW, g_backH;

static int Px(int v) { return MulDiv(v, g_dpi, 96); }
static double Scale() { return g_zoom * g_dpi / 72; }
static int PageCount() { return int(g_sizes.size()); }
static int PageW(int i) { return max(1, int(lround(g_sizes[i].w * Scale()))); }
static int PageH(int i) { return max(1, int(lround(g_sizes[i].h * Scale()))); }

static int PageAt(LONGLONG y) {
    auto it = std::upper_bound(g_tops.begin(), g_tops.end(), y);
    return max(0, int(it - g_tops.begin()) - 1);
}
static int CurrentPage() {
    if (!PageCount()) return 0;
    if (g_sy > 0 && g_sy >= g_docH - g_ch) return PageCount() - 1;
    return PageAt(g_sy + g_ch / 3);
}
static RECT PageRect(int i) {
    int w = PageW(i), x = int((max(g_docW, g_cw) - w) / 2 - g_sx), y = int(g_tops[i] - g_sy);
    return {x, y, x + w, y + PageH(i)};
}

// ---- layout and scrolling ----

static void UpdateTitle() {
    std::wstring t = kApp;
    if (!g_path.empty()) {
        std::wstring name = g_path.substr(g_path.find_last_of(L"\\/") + 1);
        if (PageCount())
            name += L"  \x2013  " + std::to_wstring(CurrentPage() + 1) + L" / " + std::to_wstring(PageCount()) + L"  \x2013  " +
                    std::to_wstring(lround(g_zoom * 100)) + L"%";
        t = name + L"  \x2013  " + kApp;
    }
    static std::wstring last;
    if (t != last) SetWindowTextW(g_wnd, t.c_str());
    last = t;
}

static void UpdateWants() {
    std::vector<Want> wants;
    std::vector<int> text;
    if (!PageCount()) return;
    int first = PageAt(g_sy), last = PageAt(g_sy + g_ch - 1), cur = CurrentPage();
    RECT view{0, 0, g_cw, g_ch};
    auto add = [&](int i, bool prefetch) {
        int w = PageW(i), h = PageH(i);
        double px = double(w) * h;
        int bw = w, bh = h;
        if (px > kMaxWhole) {
            double f = std::sqrt(4e6 / px);
            bw = max(1, int(w * f));
            bh = max(1, int(h * f));
        }
        RECT all{0, 0, bw, bh};
        wants.push_back({i, false, prefetch, bw, bh, all, all});
        if (px <= kMaxWhole || prefetch) return;
        RECT r = PageRect(i), need;
        if (!IntersectRect(&need, &r, &view)) return;
        OffsetRect(&need, -r.left, -r.top);
        RECT area = need, whole{0, 0, w, h};
        InflateRect(&area, g_cw / 4, g_ch / 4);
        IntersectRect(&area, &area, &whole);
        wants.push_back({i, true, false, w, h, area, need});
    };
    add(cur, false);
    for (int i = first; i <= last; i++) {
        if (i != cur) add(i, false);
        text.push_back(i);
    }
    for (int i : {last + 1, first - 1, last + 2})
        if (i >= 0 && i < PageCount()) add(i, true);
    g_eng.SetWants(std::move(wants), std::move(text), cur);
}

// SCROLLINFO is 32-bit; very long documents at high zoom are not.
static int ScrollDiv() { return int(g_docH >> 30) + 1; }

static void ScrollTo(LONGLONG x, LONGLONG y) {
    g_sx = max(0LL, min(x, LONGLONG(g_docW) - g_cw));
    // The search bar covers the top, so allow scrolling the first lines out from under it.
    g_sy = max(g_searchOpen ? -LONGLONG(Px(52)) : 0LL, min(y, g_docH - g_ch));
    int div = ScrollDiv();
    SCROLLINFO si{sizeof si, SIF_ALL | SIF_DISABLENOSCROLL};
    si.nMax = int(g_docH / div);
    si.nPage = g_ch / div + 1;
    si.nPos = int(max(0LL, g_sy) / div);
    SetScrollInfo(g_wnd, SB_VERT, &si, TRUE);
    // Only with a fixed zoom: in the fit modes the bar would change the size being fitted to.
    SCROLLINFO sh{sizeof sh, SIF_ALL};
    if (g_fit == Fit::None && g_docW > g_cw) {
        sh.nMax = g_docW - 1;
        sh.nPage = g_cw;
        sh.nPos = int(g_sx);
    }
    SetScrollInfo(g_wnd, SB_HORZ, &sh, TRUE);
    UpdateWants();
    UpdateTitle();
    InvalidateRect(g_wnd, nullptr, FALSE);
}

static Anchor MakeAnchor(int cx, int cy) {
    if (!PageCount()) return {0, 0, 0, cx, cy};
    int p = PageAt(g_sy + cy);
    RECT r = PageRect(p);
    if (cy >= r.bottom && p + 1 < PageCount()) r = PageRect(++p);  // in the gap above the next page
    return {p, (cx - r.left) / Scale(), (cy - r.top) / Scale(), cx, cy};
}

// Recomputes page positions, then puts the anchor's point of the page back where it was on screen.
static void Layout(const Anchor& a) {
    if (!PageCount() || g_cw <= 0 || g_ch <= 0) return;
    g_inLayout = true;
    int page = min(a.page, PageCount() - 1), gap = Px(8);
    if (g_fit != Fit::None) {
        PageSize s = g_sizes[page];
        double k = g_dpi / 72.0, zw = (g_cw - 2 * gap) / (s.w * k), zh = (g_ch - 2 * gap) / (s.h * k);
        double z = g_fit == Fit::Page ? min(zw, zh) : g_fit == Fit::Auto ? min(zw, 1.5) : zw;
        g_zoom = max(kMinZoom, min(z, kMaxZoom));
    }
    g_tops.resize(g_sizes.size());
    LONGLONG y = gap;
    int w = 0;
    for (int i = 0; i < PageCount(); i++) {
        g_tops[i] = y;
        y += PageH(i) + gap;
        w = max(w, PageW(i));
    }
    // One page at a time: leave room for the last page to reach the top.
    if (g_fit == Fit::Page) y = max(y, g_tops.back() - gap + g_ch);
    g_docH = y;
    g_docW = w + 2 * gap;
    LONGLONG x = (max(g_docW, g_cw) - PageW(page)) / 2 + LONGLONG(a.x * Scale()) - a.cx;
    if (g_fit != Fit::None) x = (g_docW - g_cw) / 2;
    ScrollTo(x, g_tops[page] + LONGLONG(floor(a.y * Scale() + 0.5)) - a.cy);
    g_inLayout = false;
    // A scrollbar that appeared or went away changed the client area.
    RECT rc;
    GetClientRect(g_wnd, &rc);
    if (rc.right != g_cw || rc.bottom != g_ch) {
        g_cw = rc.right;
        g_ch = rc.bottom;
        if (g_fit != Fit::None) Layout(a);  // ends there: the fit modes have no horizontal bar
        else ScrollTo(g_sx, g_sy);
    }
}

static void SetZoom(double z, int cx, int cy) {
    if (!PageCount()) return;
    Anchor a = MakeAnchor(cx, cy);
    g_fit = Fit::None;
    g_zoom = max(kMinZoom, min(z, kMaxZoom));
    Layout(a);
}

static void GoToPage(int i) {
    if (!PageCount()) return;
    i = max(0, min(i, PageCount() - 1));
    if (g_fit != Fit::None) Layout({i, 0, double(-Px(8)) / Scale(), 0, 0});  // pages can differ in size
    ScrollTo(g_sx, g_tops[i] - Px(8));
}

// Back to the top of a page above. Near the end several pages can be fully visible, so "current - 1"
// may already be on screen.
static void PreviousPage() {
    int i = CurrentPage() - 1;
    while (i > 0 && g_tops[i] - Px(8) >= g_sy) i--;
    GoToPage(i);
}

static void SetFit(Fit f) {
    if (!PageCount()) return;
    int p = CurrentPage();
    Anchor a = MakeAnchor(g_cw / 2, 0);
    g_fit = f;
    if (f == Fit::Page) GoToPage(p);
    else Layout(a);
}

// ---- hint shown at the bottom of the window ----

static void ShowHint(std::wstring s, int ms = 3500) {
    g_hint = std::move(s);
    KillTimer(g_wnd, TIMER_HINT);
    if (ms) SetTimer(g_wnd, TIMER_HINT, ms, nullptr);
    InvalidateRect(g_wnd, nullptr, FALSE);
}

// ---- text selection ----

static bool HasSelection() { return PageCount() && !(g_selA == g_selB); }

// The gap between characters nearest to a point in the window.
static TextPos HitText(int x, int y) {
    TextPos pos;
    pos.page = PageAt(g_sy + y);
    auto layer = g_eng.Text(pos.page);
    if (!layer) return pos;
    RECT r = PageRect(pos.page);
    double px = (x - r.left) / Scale(), py = (y - r.top) / Scale(), best = 1e30;
    for (size_t i = 0; i < layer->glyphs.size(); i++) {
        const Glyph& g = layer->glyphs[i];
        if (!g.HasBox()) continue;
        double dx = max(0.0, max(g.l - px, px - g.r)), dy = max(0.0, max(g.t - py, py - g.b));
        double d = dx + dy * 5;  // prefer the same line over a nearer word on another
        if (d < best) {
            best = d;
            pos.index = int(i) + (px > (g.l + g.r) / 2 ? 1 : 0);
        }
    }
    return pos;
}

static bool OverText(int x, int y) {
    if (!PageCount()) return false;
    int p = PageAt(g_sy + y);
    auto layer = g_eng.Text(p);
    if (!layer) return false;
    RECT r = PageRect(p);
    double px = (x - r.left) / Scale(), py = (y - r.top) / Scale();
    for (auto& g : layer->glyphs)
        if (g.HasBox() && px >= g.l - 2 && px <= g.r + 2 && py >= g.t - 1 && py <= g.b + 1) return true;
    return false;
}

static void SelectWord(TextPos p) {
    auto layer = g_eng.Text(p.page);
    if (!layer || layer->glyphs.empty()) return;
    auto& g = layer->glyphs;
    auto isWord = [&](int i) { return i >= 0 && i < int(g.size()) && (g[i].ch > 0xFFFF || IsCharAlphaNumericW(wchar_t(g[i].ch)) || g[i].ch == '_'); };
    int a = min(p.index, int(g.size()) - 1);
    if (!isWord(a) && isWord(a - 1)) a--;
    int b = a + 1;
    if (isWord(a)) {
        while (isWord(a - 1)) a--;
        while (isWord(b)) b++;
    }
    g_selA = {p.page, a};
    g_selB = {p.page, b};
}

static void CopySelection() {
    if (!HasSelection()) return;
    TextPos a = min(g_selA, g_selB), b = max(g_selA, g_selB);
    if (b.page - a.page > 50) ShowHint(L"Copying\x2026", 0);
    g_eng.Copy(a, b);
}

static void PutOnClipboard(const std::wstring& s) {
    if (s.empty()) { ShowHint(L"Nothing to copy"); return; }
    bool ok = false;
    for (int i = 0; i < 10 && !ok; i++) {  // another program may hold it briefly
        if (i) Sleep(10);
        ok = OpenClipboard(g_wnd);
    }
    if (ok) {
        EmptyClipboard();
        size_t bytes = (s.size() + 1) * sizeof(wchar_t);
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (h) {
            memcpy(GlobalLock(h), s.c_str(), bytes);
            GlobalUnlock(h);
        }
        ok = h && SetClipboardData(CF_UNICODETEXT, h);
        CloseClipboard();
    }
    ShowHint(ok ? L"Copied" : L"Could not copy: the clipboard is in use", 1200);
}

static const std::vector<OcrLanguage>& Languages() {
    static std::vector<OcrLanguage> v = OcrLanguages();
    return v;
}

// The one chosen last, or Windows' preference.
static size_t CurrentLanguage() {
    wchar_t tag[64] = L"";
    DWORD size = sizeof tag;
    RegGetValueW(HKEY_CURRENT_USER, kRegKey, L"OcrLanguage", RRF_RT_REG_SZ, nullptr, tag, &size);
    for (size_t i = 0; i < Languages().size(); i++)
        if (Languages()[i].tag == tag) return i;
    return 0;
}

static void StartOcr(int page) {
    if (Languages().empty()) {
        ShowHint(L"Windows has no OCR language installed. Add one in Settings > Time & language.", 6000);
        return;
    }
    const OcrLanguage& l = Languages()[CurrentLanguage()];
    ShowHint(L"Recognizing text on page " + std::to_wstring(page + 1) + L"\x2026  (" + l.name + L")", 0);
    g_eng.Ocr(page, l.tag);
}

static HFONT UiFont() {
    static HFONT font;
    static int dpi;
    if (dpi != g_dpi) {
        if (font) DeleteObject(font);
        font = CreateFontW(-MulDiv(10, g_dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        dpi = g_dpi;
    }
    return font;
}

// ---- search ----

struct SearchBar { RECT all, edit, count, prev, next, close; };

static SearchBar BarLayout() {
    int h = Px(44), pad = Px(8), w = min(Px(400), g_cw), x = g_cw - w, b = Px(28);
    SearchBar s;
    s.all = {x, 0, g_cw, h};
    s.close = {g_cw - pad - b, pad, g_cw - pad, h - pad};
    s.next = {s.close.left - b, pad, s.close.left, h - pad};
    s.prev = {s.next.left - b, pad, s.next.left, h - pad};
    s.count = {s.prev.left - Px(104), pad, s.prev.left, h - pad};
    s.edit = {x + pad, pad + Px(3), max(x + pad, int(s.count.left)), h - pad - Px(3)};
    return s;
}

static void PlaceSearchBar() {
    if (!g_edit || !g_searchOpen) return;
    RECT e = BarLayout().edit;
    SendMessageW(g_edit, WM_SETFONT, WPARAM(UiFont()), TRUE);
    SetWindowPos(g_edit, nullptr, e.left, e.top, e.right - e.left, e.bottom - e.top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

static void ShowMatch(const Match& m) {
    g_match = m;
    g_hasMatch = true;
    g_pendingFind = 0;
    if (g_fit == Fit::Page && CurrentPage() != m.page) GoToPage(m.page);
    RECT r = PageRect(m.page);
    int l = r.left + int(m.box.l * Scale()), t = r.top + int(m.box.t * Scale());
    int right = r.left + int(m.box.r * Scale()), b = r.top + int(m.box.b * Scale());
    LONGLONG x = g_sx, y = g_sy;
    if (t < Px(44) || b > g_ch) y += t - g_ch / 3;  // the bar covers the top
    if (l < 0 || right > g_cw) x += l - g_cw / 3;
    ScrollTo(x, y);
    InvalidateRect(g_wnd, nullptr, FALSE);
}

static void FindStep(int dir) {
    Match m;
    TextPos from = g_hasMatch ? TextPos{g_match.page, g_match.from} : g_findFrom;
    FindResult r = g_eng.Find(from, dir > 0, !g_hasMatch, m);
    if (r == FIND_OK) ShowMatch(m);
    g_pendingFind = r == FIND_WAIT ? dir : 0;
}

// jump: go to the first match, as opposed to only marking them.
static void StartSearch(bool jump) {
    if (!PageCount()) return;
    wchar_t text[256] = L"";
    GetWindowTextW(g_edit, text, _countof(text));
    g_findFrom = g_hasMatch ? TextPos{g_match.page, g_match.from} : TextPos{CurrentPage(), 0};
    g_hasMatch = false;
    g_pendingFind = jump && *text ? 1 : 0;
    g_eng.Search(text, g_findFrom.page);
    InvalidateRect(g_wnd, nullptr, FALSE);
}

static void OpenSearch() {
    if (!PageCount()) return;
    if (!g_edit) {
        g_edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_BORDER | ES_AUTOHSCROLL, 0, 0, 0, 0, g_wnd, nullptr, g_inst, nullptr);
        SendMessageW(g_edit, EM_SETLIMITTEXT, 250, 0);
        SendMessageW(g_edit, EM_SETCUEBANNER, TRUE, LPARAM(L"Find"));
    }
    bool was = g_searchOpen;
    g_searchOpen = true;
    PlaceSearchBar();
    SetFocus(g_edit);
    SendMessageW(g_edit, EM_SETSEL, 0, -1);
    if (!was) StartSearch(false);
}

static void CloseSearch() {
    if (!g_searchOpen) return;
    g_searchOpen = false;
    ShowWindow(g_edit, SW_HIDE);
    SetFocus(g_wnd);
    if (g_hasMatch) {  // leave it selected, ready to copy
        g_selA = {g_match.page, g_match.from};
        g_selB = {g_match.page, g_match.to};
    }
    g_hasMatch = false;
    g_pendingFind = 0;
    g_eng.Search(L"", 0);
    if (PageCount()) ScrollTo(g_sx, g_sy);
    InvalidateRect(g_wnd, nullptr, FALSE);
}

static void OnFound() {
    SearchStatus st = g_eng.Status();
    if (!g_searchOpen || !PageCount()) return;
    if (g_pendingFind) FindStep(g_pendingFind);
    if (st.done && !st.total && GetWindowTextLengthW(g_edit)) {
        auto layer = g_eng.Text(CurrentPage());
        if (layer && !layer->HasText()) ShowHint(L"This page has no text to search. Press Ctrl+R to recognize it.");
    }
    InvalidateRect(g_wnd, nullptr, FALSE);
}

// Keys typed in the search box. Returns true if handled here.
static bool SearchKey(const MSG& m) {
    if (m.message != WM_KEYDOWN) return m.message == WM_CHAR && m.wParam == 0x7F;  // Ctrl+Backspace would insert a box
    bool shift = GetKeyState(VK_SHIFT) < 0;
    if (m.wParam == VK_RETURN) { FindStep(shift ? -1 : 1); return true; }
    if (m.wParam == VK_ESCAPE) { CloseSearch(); return true; }
    return false;
}

// Keys that keep their shortcut meaning in the search box; the rest edit its text.
static bool IsGlobalKey(const MSG& m) {
    if (m.message != WM_KEYDOWN && m.message != WM_SYSKEYDOWN) return false;
    switch (m.wParam) {
        case VK_UP: case VK_DOWN: case VK_PRIOR: case VK_NEXT: case VK_F3: case VK_F5: case VK_F11: return true;
        case VK_LEFT: case VK_RIGHT: case VK_HOME: case VK_END: case VK_SPACE: case VK_INSERT: case 'A': case 'C': return false;
    }
    return GetKeyState(VK_CONTROL) < 0;
}

// ---- printing ----

static void StartPrinting() {
    if (!PageCount()) return;
    if (g_printing) {
        ShowHint(L"Still printing. Wait for it to finish, or press Esc to cancel.");
        return;
    }
    PrintJob job;
    PrintDialogResult r = ShowPrintDialog(g_wnd, g_inst, g_path.substr(g_path.find_last_of(L"\\/") + 1), PageCount(), CurrentPage(), job);
    if (r == PRINTDLG_FAILED) {
        std::wstring t = L"The printer could not be used. Check that it is connected and turned on.";
        if (job.error) t += L"\n\nWindows error " + std::to_wstring(job.error);
        MessageBoxW(g_wnd, t.c_str(), kApp, MB_ICONWARNING);
    }
    if (r != PRINTDLG_START) return;
    g_printing = true;
    g_eng.Print(std::move(job));
}

static void OnPrint(PrintState state, int done, int total) {
    if (state == PRINT_PROGRESS) {
        ShowHint(L"Printing " + std::to_wstring(min(done + 1, total)) + L" of " + std::to_wstring(total) + L"\x2026  (Esc to cancel)", 0);
        return;
    }
    g_printing = false;
    if (state == PRINT_FAILED) {
        g_hint.clear();
        MessageBoxW(g_wnd, L"Printing failed. Check the printer and try again.", kApp, MB_ICONWARNING);
    } else {
        ShowHint(state == PRINT_DONE ? L"Sent to the printer" : L"Printing cancelled", 2500);
    }
    if (g_closeAfterPrint) TerminateProcess(GetCurrentProcess(), 0);
}

// ---- painting ----

static HDC OnePixel(HDC dc, COLORREF color) {
    HDC m = CreateCompatibleDC(dc);
    SelectObject(m, CreateCompatibleBitmap(dc, 1, 1));
    SetPixel(m, 0, 0, color);
    return m;
}

// Highlights glyphs [from, to) of a page shown at r.
static void PaintRange(HDC dc, const TextLayer& layer, int from, int to, const RECT& r, HDC color, BYTE alpha) {
    to = min(to, int(layer.glyphs.size()));
    double k = Scale();
    auto fill = [&](const Glyph& g) {
        int l = r.left + int(floor(g.l * k)), t = r.top + int(floor(g.t * k));
        int w = r.left + int(ceil(g.r * k)) - l, h = r.top + int(ceil(g.b * k)) - t;
        if (l > g_cw || t > g_ch || l + w < 0 || t + h < 0) return;
        AlphaBlend(dc, l, t, w, h, color, 0, 0, 1, 1, {AC_SRC_OVER, 0, alpha, 0});
    };
    // Join the characters of a line into one box, so the highlight has no seams.
    Glyph run{};
    for (int i = from; i < to; i++) {
        const Glyph& g = layer.glyphs[i];
        if (!g.HasBox()) continue;
        float h = min(g.b - g.t, run.b - run.t);
        bool sameLine = run.HasBox() && min(g.b, run.b) - max(g.t, run.t) > h * 0.5f;
        if (sameLine && g.l > run.l - 1 && g.l - run.r < h * 1.5f) {
            run.r = max(run.r, g.r);
            run.t = min(run.t, g.t);
            run.b = max(run.b, g.b);
        } else {
            if (run.HasBox()) fill(run);
            run = g;
        }
    }
    if (run.HasBox()) fill(run);
}

static void PaintHighlights(HDC dc, int page, const RECT& r) {
    TextPos a = min(g_selA, g_selB), b = max(g_selA, g_selB);
    bool selected = !(a == b) && page >= a.page && page <= b.page;
    if (!selected && !g_searchOpen) return;
    auto layer = g_eng.Text(page);
    if (!layer) return;
    static HDC blue = OnePixel(dc, RGB(0, 110, 230)), yellow = OnePixel(dc, RGB(255, 214, 0)), orange = OnePixel(dc, RGB(255, 110, 0));
    if (g_searchOpen)
        for (auto& m : g_eng.Matches(page)) {
            bool current = g_hasMatch && m.page == g_match.page && m.from == g_match.from;
            PaintRange(dc, *layer, m.from, m.to, r, current ? orange : yellow, current ? 150 : 110);
        }
    if (selected) PaintRange(dc, *layer, page == a.page ? a.index : 0, page == b.page ? b.index : INT_MAX, r, blue, 90);
}

static void PaintSearchBar(HDC dc) {
    SearchBar s = BarLayout();
    static HBRUSH dark = CreateSolidBrush(RGB(32, 33, 36));
    FillRect(dc, &s.all, dark);
    std::wstring text;
    SearchStatus st = g_eng.Status();
    if (GetWindowTextLengthW(g_edit)) {
        if (!st.done) text = st.total ? std::to_wstring(st.total) + L"\x2026" : L"Searching\x2026";
        else if (!st.total) text = L"No results";
        else if (g_hasMatch) text = std::to_wstring(g_eng.Ordinal(g_match)) + L" / " + std::to_wstring(st.total);
        else text = std::to_wstring(st.total) + L" found";
    }
    const UINT f = DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX;
    DrawTextW(dc, text.c_str(), -1, &s.count, f | DT_END_ELLIPSIS);
    DrawTextW(dc, L"\x25B2", -1, &s.prev, f);
    DrawTextW(dc, L"\x25BC", -1, &s.next, f);
    DrawTextW(dc, L"\x2715", -1, &s.close, f);
}

static void FinishBench() {
    FILETIME created, x, y, z, now;
    GetProcessTimes(GetCurrentProcess(), &created, &x, &y, &z);
    GetSystemTimePreciseAsFileTime(&now);
    auto t = [](FILETIME f) { return (ULONGLONG(f.dwHighDateTime) << 32 | f.dwLowDateTime) / 10000.0; };
    char s[64];
    int n = wsprintfA(s, "%d\r\n", int(t(now) - t(created) + 0.5));
    HANDLE h = CreateFileW(g_bench.c_str(), FILE_APPEND_DATA, 0, nullptr, OPEN_ALWAYS, 0, nullptr);
    DWORD w;
    WriteFile(h, s, n, &w, nullptr);
    CloseHandle(h);
    TerminateProcess(GetCurrentProcess(), 0);
}

static void Paint() {
    PAINTSTRUCT ps;
    HDC wdc = BeginPaint(g_wnd, &ps);
    if (!g_back) g_back = CreateCompatibleDC(wdc);
    if (g_cw > g_backW || g_ch > g_backH) {
        g_backW = max(g_cw, g_backW);
        g_backH = max(g_ch, g_backH);
        HBITMAP old = g_backBmp;
        g_backBmp = CreateCompatibleBitmap(wdc, g_backW, g_backH);
        SelectObject(g_back, g_backBmp);
        if (old) DeleteObject(old);
    }
    HDC dc = g_back;
    static HDC src = CreateCompatibleDC(wdc);
    static HBRUSH bg = CreateSolidBrush(kBackground);
    RECT rc{0, 0, g_cw, g_ch};
    FillRect(dc, &rc, bg);
    SetStretchBltMode(dc, COLORONCOLOR);
    SelectObject(dc, UiFont());
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(240, 240, 240));

    bool sharp = PageCount() > 0;
    if (PageCount()) {
        int last = PageAt(g_sy + g_ch - 1);
        for (int i = PageAt(g_sy); i <= last; i++) {
            RECT r = PageRect(i), vis;
            if (!IntersectRect(&vis, &r, &rc)) continue;
            int w = r.right - r.left, h = r.bottom - r.top;
            auto whole = g_eng.Bitmap(i, false);
            if (!whole || whole->partial) sharp = false;
            if (!whole) {
                FillRect(dc, &r, HBRUSH(GetStockObject(WHITE_BRUSH)));
            } else {
                HGDIOBJ old = SelectObject(src, whole->hbm);
                if (whole->w == w && whole->h == h)
                    BitBlt(dc, r.left, r.top, w, h, src, 0, 0, SRCCOPY);
                else
                    StretchBlt(dc, r.left, r.top, w, h, src, 0, 0, whole->w, whole->h, SRCCOPY);
                SelectObject(src, old);
            }
            auto part = g_eng.Bitmap(i, true);
            if (part && part->w == w && part->h == h) {
                const RECT& a = part->area;
                HGDIOBJ old = SelectObject(src, part->hbm);
                BitBlt(dc, r.left + a.left, r.top + a.top, a.right - a.left, a.bottom - a.top, src, 0, 0, SRCCOPY);
                SelectObject(src, old);
            }
            PaintHighlights(dc, i, r);
        }
    } else if (!g_message.empty()) {
        RECT m = rc;
        InflateRect(&m, -Px(20), 0);
        RECT size = m;
        DrawTextW(dc, g_message.c_str(), -1, &size, DT_CENTER | DT_WORDBREAK | DT_CALCRECT | DT_NOPREFIX);
        m.top = (g_ch - (size.bottom - size.top)) / 2;
        DrawTextW(dc, g_message.c_str(), -1, &m, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
    }
    if (!g_hint.empty()) {
        RECT t{};
        DrawTextW(dc, g_hint.c_str(), -1, &t, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
        int w = t.right + Px(28), h = t.bottom + Px(16);
        RECT b{(g_cw - w) / 2, g_ch - h - Px(20), (g_cw + w) / 2, g_ch - Px(20)};
        static HBRUSH dark = CreateSolidBrush(RGB(32, 33, 36));
        FillRect(dc, &b, dark);
        DrawTextW(dc, g_hint.c_str(), -1, &b, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    if (g_searchOpen) PaintSearchBar(dc);
    BitBlt(wdc, 0, 0, g_cw, g_ch, dc, 0, 0, SRCCOPY);
    EndPaint(g_wnd, &ps);
    if (sharp && !g_bench.empty()) {
        GdiFlush();
        FinishBench();
    }
}

// ---- opening files and dialogs ----

static void OpenFile(const std::wstring& path, const std::string& password = {}) {
    wchar_t full[32768];
    DWORD n = GetFullPathNameW(path.c_str(), _countof(full), full, nullptr);
    g_path = n && n < _countof(full) ? full : path;
    g_sizes.clear();
    g_message.clear();
    g_selA = g_selB = {};
    g_selecting = g_panning = g_hasMatch = false;
    g_pendingFind = 0;
    g_eng.Open(g_path, password);
    UpdateTitle();
    InvalidateRect(g_wnd, nullptr, FALSE);
}

static void OpenDialog() {
    wchar_t file[32768] = L"";
    OPENFILENAMEW o{sizeof o};
    o.hwndOwner = g_wnd;
    o.lpstrFilter = L"PDF documents\0*.pdf\0All files\0*.*\0";
    o.lpstrFile = file;
    o.nMaxFile = _countof(file);
    o.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&o)) {
        g_reloading = false;
        g_fit = Fit::Auto;
        OpenFile(file);
    }
}

struct Input { const wchar_t *title, *label; bool secret; std::wstring value; };

static INT_PTR CALLBACK InputProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INITDIALOG) {
        auto* in = reinterpret_cast<Input*>(lp);
        SetWindowLongPtrW(h, DWLP_USER, lp);
        SetWindowTextW(h, in->title);
        SetDlgItemTextW(h, IDC_LABEL, in->label);
        if (in->secret) SendDlgItemMessageW(h, IDC_INPUT, EM_SETPASSWORDCHAR, 0x25CF, 0);
        return TRUE;
    }
    if (msg == WM_COMMAND && (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL)) {
        auto* in = reinterpret_cast<Input*>(GetWindowLongPtrW(h, DWLP_USER));
        wchar_t s[512] = L"";
        GetDlgItemTextW(h, IDC_INPUT, s, _countof(s));
        in->value = s;
        EndDialog(h, LOWORD(wp) == IDOK);
        return TRUE;
    }
    return FALSE;
}

static bool Ask(Input& in) {
    return DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_INPUT), g_wnd, InputProc, LPARAM(&in)) == 1;
}

static void OnOpened(OpenResult r) {
    std::wstring name = g_path.substr(g_path.find_last_of(L"\\/") + 1);
    g_sizes.clear();
    switch (r) {
        case OPEN_OK:
            g_sizes = g_eng.Sizes();
            g_hint.clear();
            if (g_reloading) Layout(g_reloadAnchor);
            else Layout({0, 0, -1e6, 0, 0});
            g_reloading = false;
            if (g_searchOpen) StartSearch(false);
            return;
        case OPEN_PASSWORD: {
            static std::wstring asked;
            Input in{L"Password required", asked == g_path ? L"Wrong password. Try again:" : L"This PDF is protected. Password:", true};
            asked = g_path;
            if (Ask(in)) {
                char utf8[2048] = "";
                WideCharToMultiByte(CP_UTF8, 0, in.value.c_str(), -1, utf8, sizeof utf8, nullptr, nullptr);
                OpenFile(g_path, utf8);
                return;
            }
            asked.clear();
            g_message = name + L" is password protected.\n\nPress F5 to try again.";
            break;
        }
        case OPEN_NOTFOUND: g_message = L"Can\x2019t read " + name + L".\n\nIt may have been moved, or you may not have permission to open it."; break;
        case OPEN_NOENGINE: g_message = L"pdfium.dll is missing.\n\nReinstall StupidPDF."; break;
        default: g_message = L"Can\x2019t open " + name + L".\n\nIt is damaged, or not a PDF."; break;
    }
    UpdateTitle();
    InvalidateRect(g_wnd, nullptr, FALSE);
}

static void ToggleFullScreen(bool off = false) {
    static bool on;
    static WINDOWPLACEMENT old{sizeof old};
    if (off && !on) return;
    DWORD style = GetWindowLongW(g_wnd, GWL_STYLE);
    on = !on;
    if (on) {
        MONITORINFO mi{sizeof mi};
        GetWindowPlacement(g_wnd, &old);
        GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongW(g_wnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        RECT r = mi.rcMonitor;
        SetWindowPos(g_wnd, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    } else {
        SetWindowLongW(g_wnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(g_wnd, &old);
        SetWindowPos(g_wnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }
}

static void Command(int id) {
    int page = CurrentPage(), line = Px(48);
    LONGLONG screen = max(1, g_ch - Px(40));
    switch (id) {
        case ID_OPEN: OpenDialog(); return;
        case ID_CLOSE: PostMessageW(g_wnd, WM_CLOSE, 0, 0); return;
        case ID_FULLSCREEN: ToggleFullScreen(); return;
        case ID_RELOAD:
            if (g_path.empty()) return;
            if (PageCount()) {
                g_reloading = true;
                g_reloadAnchor = MakeAnchor(g_cw / 2, 0);
            }
            OpenFile(g_path);
            return;
        case ID_ESCAPE:
            if (g_printing) {
                g_eng.CancelPrint();
            } else if (g_searchOpen) {
                CloseSearch();
            } else if (HasSelection()) {
                g_selB = g_selA;
                InvalidateRect(g_wnd, nullptr, FALSE);
            } else {
                ToggleFullScreen(true);
            }
            return;
    }
    if (!PageCount()) return;
    if (id >= ID_OCR_LANGUAGE && id < ID_OCR_LANGUAGE + int(Languages().size())) {
        const std::wstring& tag = Languages()[id - ID_OCR_LANGUAGE].tag;
        RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, L"OcrLanguage", REG_SZ, tag.c_str(), DWORD((tag.size() + 1) * sizeof(wchar_t)));
        id = ID_OCR;
    }
    switch (id) {
        case ID_COPY: CopySelection(); break;
        case ID_FIND: OpenSearch(); break;
        case ID_PRINT: StartPrinting(); break;
        case ID_FINDNEXT:
        case ID_FINDPREV:
            if (!g_searchOpen) OpenSearch();
            if (GetWindowTextLengthW(g_edit)) FindStep(id == ID_FINDNEXT ? 1 : -1);
            break;
        case ID_SELECTALL:
            g_selA = {0, 0};
            g_selB = {PageCount() - 1, INT_MAX};
            InvalidateRect(g_wnd, nullptr, FALSE);
            break;
        case ID_OCR: StartOcr(g_menuPage >= 0 ? g_menuPage : page); break;
        case ID_ZOOMIN: SetZoom(g_zoom * 1.25, g_cw / 2, g_ch / 2); break;
        case ID_ZOOMOUT: SetZoom(g_zoom / 1.25, g_cw / 2, g_ch / 2); break;
        case ID_ZOOM100: SetZoom(1, g_cw / 2, g_ch / 2); break;
        case ID_FITWIDTH: SetFit(Fit::Width); break;
        case ID_FITPAGE: SetFit(Fit::Page); break;
        case ID_GOTO: {
            std::wstring label = L"Page (1\x2013" + std::to_wstring(PageCount()) + L"):";
            Input in{L"Go to page", label.c_str(), false};
            if (Ask(in)) {
                int n = _wtoi(in.value.c_str());
                if (n > 0) GoToPage(n - 1);
            }
            break;
        }
        case ID_LINEUP: ScrollTo(g_sx, g_sy - line); break;
        case ID_LINEDOWN: ScrollTo(g_sx, g_sy + line); break;
        case ID_LEFT:
            if (g_docW > g_cw && g_fit == Fit::None) ScrollTo(g_sx - line, g_sy);
            else PreviousPage();
            break;
        case ID_RIGHT:
            if (g_docW > g_cw && g_fit == Fit::None) ScrollTo(g_sx + line, g_sy);
            else GoToPage(page + 1);
            break;
        case ID_PAGEUP:
            if (g_fit == Fit::Page) PreviousPage();
            else ScrollTo(g_sx, g_sy - screen);
            break;
        case ID_PAGEDOWN:
            if (g_fit == Fit::Page) GoToPage(page + 1);
            else ScrollTo(g_sx, g_sy + screen);
            break;
        case ID_HOME: GoToPage(0); break;
        case ID_END: ScrollTo(g_sx, g_docH); break;
    }
}

static void ContextMenu(int x, int y) {
    bool doc = PageCount() > 0;
    HMENU m = CreatePopupMenu();
    auto add = [&](int id, const wchar_t* s, bool on) { AppendMenuW(m, MF_STRING | (on ? 0 : MF_GRAYED), id, s); };
    add(ID_COPY, L"&Copy\tCtrl+C", HasSelection());
    add(ID_SELECTALL, L"Select &all\tCtrl+A", doc);
    add(ID_FIND, L"&Find\x2026\tCtrl+F", doc);
    add(ID_OCR, L"&Recognize text on this page\tCtrl+R", doc);
    if (doc && Languages().size() > 1) {
        HMENU sub = CreatePopupMenu();
        for (size_t i = 0; i < Languages().size(); i++)
            AppendMenuW(sub, MF_STRING | (i == CurrentLanguage() ? MF_CHECKED : 0), ID_OCR_LANGUAGE + i, Languages()[i].name.c_str());
        AppendMenuW(m, MF_POPUP, UINT_PTR(sub), L"Recognize text &in");
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    add(ID_FITWIDTH, L"Fit &width\tCtrl+1", doc);
    add(ID_FITPAGE, L"Fit pag&e\tCtrl+2", doc);
    add(ID_ZOOM100, L"Actual &size\tCtrl+0", doc);
    add(ID_GOTO, L"&Go to page\x2026\tCtrl+G", doc);
    add(ID_FULLSCREEN, L"F&ull screen\tF11", true);
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    add(ID_OPEN, L"&Open\x2026\tCtrl+O", true);
    add(ID_PRINT, L"&Print\x2026\tCtrl+P", doc);
    if (x == -1 && y == -1) {  // from the keyboard
        POINT p{g_cw / 2, g_ch / 2};
        ClientToScreen(g_wnd, &p);
        x = p.x;
        y = p.y;
    }
    POINT p{x, y};
    ScreenToClient(g_wnd, &p);
    int page = doc ? PageAt(g_sy + p.y) : -1;
    int id = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, x, y, 0, g_wnd, nullptr);
    DestroyMenu(m);
    g_menuPage = page;
    if (id) Command(id);
    g_menuPage = -1;
}

// ---- window ----

static void SavePlacement() {
    if (!(GetWindowLongW(g_wnd, GWL_STYLE) & WS_CAPTION)) ToggleFullScreen(true);
    WINDOWPLACEMENT wp{sizeof wp};
    GetWindowPlacement(g_wnd, &wp);
    RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, L"Placement", REG_BINARY, &wp, sizeof wp);
}

static void ShowFirst(int show) {
    WINDOWPLACEMENT wp{};
    DWORD size = sizeof wp;
    if (RegGetValueW(HKEY_CURRENT_USER, kRegKey, L"Placement", RRF_RT_REG_BINARY, nullptr, &wp, &size) == ERROR_SUCCESS &&
        size == sizeof wp && wp.length == sizeof wp) {
        bool maximized = wp.showCmd == SW_SHOWMAXIMIZED;
        wp.showCmd = show == SW_SHOWNORMAL || show == SW_SHOWDEFAULT ? (maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL) : show;
        wp.flags = 0;
        SetWindowPlacement(g_wnd, &wp);  // moves it back on screen if that monitor is gone
        return;
    }
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTOPRIMARY), &mi);
    RECT a = mi.rcWork;
    int w = min(Px(960), int(a.right - a.left)), h = (a.bottom - a.top) * 94 / 100;
    SetWindowPos(g_wnd, nullptr, (a.left + a.right - w) / 2, (a.top + a.bottom - h) / 2, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(g_wnd, show);
}

static void DragSelect(int x, int y) {
    g_selB = HitText(x, y);
    InvalidateRect(g_wnd, nullptr, FALSE);
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
    switch (msg) {
        case WM_PAINT: Paint(); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_SIZE: {
            if (wp == SIZE_MINIMIZED || g_inLayout) return 0;
            Anchor a = MakeAnchor(g_cw / 2, 0);
            g_cw = LOWORD(lp);
            g_ch = HIWORD(lp);
            a.cx = g_cw / 2;
            Layout(a);
            PlaceSearchBar();
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case WM_DPICHANGED: {
            Anchor a = MakeAnchor(g_cw / 2, 0);
            g_dpi = LOWORD(wp);
            auto* r = reinterpret_cast<RECT*>(lp);
            Layout(a);
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            PlaceSearchBar();
            return 0;
        }
        case WM_GETMINMAXINFO:
            reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = {Px(240), Px(200)};
            return 0;

        case WM_COMMAND:
            if (!lp) Command(LOWORD(wp));
            else if (HWND(lp) == g_edit && HIWORD(wp) == EN_CHANGE) StartSearch(true);
            return 0;
        case WM_CONTEXTMENU:
            if (!g_selecting) ContextMenu(mx, my);
            return 0;

        case WM_VSCROLL:
        case WM_HSCROLL: {
            if (!PageCount()) return 0;
            bool v = msg == WM_VSCROLL;
            SCROLLINFO si{sizeof si, SIF_TRACKPOS};
            GetScrollInfo(h, v ? SB_VERT : SB_HORZ, &si);
            LONGLONG pos = v ? g_sy : g_sx, page = v ? g_ch * 9 / 10 : g_cw * 9 / 10;
            switch (LOWORD(wp)) {
                case SB_LINEUP: pos -= Px(48); break;
                case SB_LINEDOWN: pos += Px(48); break;
                case SB_PAGEUP: pos -= page; break;
                case SB_PAGEDOWN: pos += page; break;
                case SB_THUMBTRACK: pos = LONGLONG(si.nTrackPos) * (v ? ScrollDiv() : 1); break;
                case SB_TOP: pos = 0; break;
                case SB_BOTTOM: pos = v ? g_docH : g_docW; break;
                default: return 0;
            }
            if (v) ScrollTo(g_sx, pos);
            else ScrollTo(pos, g_sy);
            return 0;
        }
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL: {
            if (!PageCount()) return 0;
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            if (msg == WM_MOUSEWHEEL && (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL)) {
                POINT p{mx, my};
                ScreenToClient(h, &p);
                SetZoom(g_zoom * pow(1.2, delta / 120.0), p.x, p.y);
                return 0;
            }
            UINT lines = 3;
            SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
            int step = lines == WHEEL_PAGESCROLL ? g_ch : int(lines) * Px(40);
            LONGLONG by = MulDiv(delta, step, 120);
            if (msg == WM_MOUSEHWHEEL) ScrollTo(g_sx + by, g_sy);
            else if (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) ScrollTo(g_sx - by, g_sy);
            else ScrollTo(g_sx, g_sy - by);
            if (g_selecting) {
                POINT p{mx, my};
                ScreenToClient(h, &p);
                DragSelect(p.x, p.y);
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            SetFocus(h);
            if (!PageCount() || g_panning) return 0;
            POINT at{mx, my};
            if (SearchBar bar = BarLayout(); g_searchOpen && PtInRect(&bar.all, at)) {
                if (PtInRect(&bar.close, at)) { CloseSearch(); return 0; }
                SetFocus(g_edit);
                int dir = PtInRect(&bar.next, at) ? 1 : PtInRect(&bar.prev, at) ? -1 : 0;
                if (dir && GetWindowTextLengthW(g_edit)) FindStep(dir);
                return 0;
            }
            TextPos p = HitText(mx, my);
            auto layer = g_eng.Text(p.page);
            if (layer && !layer->HasText()) ShowHint(L"This page has no text to select. Press Ctrl+R to recognize it.");
            if (!(wp & MK_SHIFT)) g_selA = p;
            g_selB = p;
            g_selecting = true;
            SetCapture(h);
            SetTimer(h, TIMER_DRAG, 30, nullptr);
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            POINT at{mx, my};
            if (SearchBar bar = BarLayout(); g_searchOpen && PtInRect(&bar.all, at)) return SendMessageW(h, WM_LBUTTONDOWN, wp, lp);  // quick clicks on an arrow
            if (PageCount() && OverText(mx, my)) {
                SelectWord(HitText(mx, my));
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MBUTTONDOWN:
            if (!PageCount() || g_selecting) return 0;
            g_panning = true;
            g_panFrom = {mx, my};
            g_panX = g_sx;
            g_panY = g_sy;
            SetCapture(h);
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
            return 0;
        case WM_MOUSEMOVE:
            if (g_selecting) DragSelect(mx, my);
            else if (g_panning) ScrollTo(g_panX + g_panFrom.x - mx, g_panY + g_panFrom.y - my);
            return 0;
        case WM_LBUTTONUP:
        case WM_MBUTTONUP:
            if (msg == WM_LBUTTONUP ? g_selecting : g_panning) ReleaseCapture();
            return 0;
        case WM_CAPTURECHANGED:
            g_selecting = g_panning = false;
            KillTimer(h, TIMER_DRAG);
            return 0;
        case WM_TIMER:
            if (wp == TIMER_HINT) {
                KillTimer(h, TIMER_HINT);
                g_hint.clear();
                InvalidateRect(h, nullptr, FALSE);
            } else if (wp == TIMER_DRAG && g_selecting) {  // scroll while dragging past the edge
                POINT p;
                GetCursorPos(&p);
                ScreenToClient(h, &p);
                int dy = p.y < 0 ? p.y : p.y > g_ch ? p.y - g_ch : 0;
                int dx = p.x < 0 ? p.x : p.x > g_cw ? p.x - g_cw : 0;
                if (dx || dy) {
                    ScrollTo(g_sx + (g_fit == Fit::None ? dx / 2 : 0), g_sy + dy);
                    DragSelect(p.x, p.y);
                }
            }
            return 0;
        case WM_SETCURSOR:
            if (HWND(wp) == h && LOWORD(lp) == HTCLIENT) {
                POINT p;
                GetCursorPos(&p);
                ScreenToClient(h, &p);
                RECT bar = BarLayout().all;
                bool overBar = g_searchOpen && PtInRect(&bar, p);
                SetCursor(LoadCursorW(nullptr, g_selecting || (OverText(p.x, p.y) && !overBar) ? IDC_IBEAM : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_DROPFILES: {
            wchar_t file[32768];
            if (DragQueryFileW(HDROP(wp), 0, file, _countof(file))) {
                g_reloading = false;
                g_fit = Fit::Auto;
                OpenFile(file);
                SetForegroundWindow(h);
            }
            DragFinish(HDROP(wp));
            return 0;
        }

        case WM_ENG_OPENED: OnOpened(OpenResult(wp)); return 0;
        case WM_ENG_SIZES: {
            if (!PageCount()) return 0;
            Anchor a = MakeAnchor(g_cw / 2, 0);
            auto s = g_eng.Sizes();
            if (s.size() != g_sizes.size()) return 0;  // another document is on its way
            g_sizes = std::move(s);
            Layout(a);
            return 0;
        }
        case WM_ENG_RENDERED:
        case WM_ENG_TEXT: InvalidateRect(h, nullptr, FALSE); return 0;
        case WM_ENG_PRINT: OnPrint(PrintState(wp), int(lp >> 32), int(lp & 0xFFFFFFFF)); return 0;
        case WM_ENG_FOUND: OnFound(); return 0;
        case WM_ENG_COPIED: {
            std::unique_ptr<std::wstring> s(reinterpret_cast<std::wstring*>(lp));
            PutOnClipboard(*s);
            return 0;
        }
        case WM_ENG_OCR:
            if (lp == OCR_OK) {
                g_selA = g_selB = {};
                if (g_searchOpen) StartSearch(false);
                ShowHint(Languages().size() > 1 ? L"Text recognized. Wrong letters? Right-click to choose the language."
                                                : L"Text recognized. You can select and copy it now.", 5000);
            } else {
                ShowHint(lp == OCR_NOTHING      ? L"No text found on this page."
                         : lp == OCR_NOLANGUAGE ? L"Windows has no OCR language installed. Add one in Settings > Time & language."
                                                : L"Text recognition failed.");
            }
            return 0;

        case WM_CLOSE:
            SavePlacement();
            // Nothing else needs saving: leave at once rather than unwind the worker thread.
            ShowWindow(h, SW_HIDE);
            if (g_printing) {  // finish the job out of sight first
                g_closeAfterPrint = true;
                return 0;
            }
            TerminateProcess(GetCurrentProcess(), 0);
            return 0;
        case WM_ENDSESSION:
            if (wp) SavePlacement();
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    // Never load DLLs from the folder a PDF happens to be in.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    SetDllDirectoryW(L"");
    g_inst = inst;

    std::wstring file;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--bench") && i + 1 < argc) g_bench = argv[++i];
        else file = argv[i];
    }

    WNDCLASSEXW wc{sizeof wc};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));
    wc.lpszClassName = kApp;
    RegisterClassExW(&wc);
    g_wnd = CreateWindowExW(WS_EX_ACCEPTFILES, kApp, kApp, WS_OVERLAPPEDWINDOW | WS_VSCROLL | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                            CW_USEDEFAULT, CW_USEDEFAULT, nullptr, nullptr, inst, nullptr);
    if (!g_wnd) return 1;
    g_dpi = GetDpiForWindow(g_wnd);

    // The document loads while Windows is still busy showing the window.
    g_eng.Start(g_wnd);
    if (!file.empty()) OpenFile(file);
    else {
        g_message = L"Drop a PDF here, or press Ctrl+O to open one.";
        EnableScrollBar(g_wnd, SB_VERT, ESB_DISABLE_BOTH);
    }
    ShowFirst(show);

    HACCEL accel = LoadAcceleratorsW(inst, MAKEINTRESOURCEW(IDR_ACCEL));
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        bool typing = g_edit && m.hwnd == g_edit;
        if (typing && SearchKey(m)) continue;
        if ((!typing || IsGlobalKey(m)) && TranslateAcceleratorW(g_wnd, accel, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}
