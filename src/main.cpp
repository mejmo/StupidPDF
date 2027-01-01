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
#include "links.h"
#include "print.h"
#include "resource.h"
#include "sandbox.h"
#include "settings.h"
#include "theme.h"
#include "toolbar.h"
#include "update.h"

using std::max;
using std::min;

static const wchar_t kApp[] = L"StupidPDF";
static const COLORREF kBackground = RGB(82, 86, 89), kDarkBackground = RGB(46, 47, 50);
static const double kMaxWhole = 16e6;  // pages with more pixels than this are kept blurry + a sharp visible part
static const double kMinZoom = 0.1, kMaxZoom = 32;
enum { TIMER_HINT = 1, TIMER_DRAG, TIMER_REMEMBER, TIMER_BAR, TIMER_TREE, TIMER_UPDATE };

static const UINT WM_UPDATE = WM_APP + 100;  // wParam: latest version or 0, lParam: asked for by hand

enum class Fit { Auto, Width, Page, None };

static HINSTANCE g_inst;
static HWND g_wnd;
static HMENU g_menu;
static bool g_dark;
static bool g_labels = true;    // names under the icons of the toolbar
static int g_update;            // a newer version that is available
static bool g_barWaits = true;  // the toolbar is still empty
static Engine g_eng;
static std::wstring g_path, g_message, g_hint;
static std::wstring g_bench;  // --bench: write timings to this file and quit

// Layout. Document coordinates are pixels at the current zoom.
static std::vector<PageSize> g_sizes;
static std::vector<LONGLONG> g_tops;
static LONGLONG g_docH;
static int g_docW, g_cw, g_ch, g_dpi = 96;
static int g_ox;   // left edge of the document area: the width of the contents panel
static int g_rot;  // view rotation, in clockwise quarter turns
static double g_zoom = 1;  // 1 = 100%
static Fit g_fit = Fit::Auto;
static LONGLONG g_sx, g_sy;
static bool g_inLayout;

// Where to return to once a reload has finished.
struct Anchor { int page; double x, y; int cx, cy; };
static bool g_reloading;
static Anchor g_reloadAnchor;
static std::vector<Anchor> g_history;  // places jumped away from, for Back

// Table of contents
static HWND g_tree;
static std::vector<OutlineItem> g_outline;
static bool g_outlineOpen, g_outlineAsked, g_outlineRestore, g_fillingTree;
static std::vector<HTREEITEM> g_treeItems;  // as inserted: parents before their children
static size_t g_staleItems;                 // how many of them belong to the previous contents
static bool g_splitting;
static int g_outlinePage = -1;  // the page whose entry is marked

// Links
static bool g_overLink, g_downOnLink;
static Link g_downLink;
static POINT g_downAt;
static std::wstring g_hoverUrl;

// Start screen
static std::vector<Recent> g_recents;
static std::vector<RECT> g_recentRects;
static int g_hotRecent = -1;
static bool g_ocrAll;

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
// As seen: with the view rotation applied. g_sizes, text and links are all unrotated.
static PageSize SeenSize(int i) {
    PageSize s = g_sizes[i];
    if (g_rot & 1) std::swap(s.w, s.h);
    return s;
}
static Glyph Seen(const Glyph& g, int page) { return Rotated(g, g_rot, g_sizes[page].w, g_sizes[page].h); }
static int PageW(int i) { return max(1, int(lround(SeenSize(i).w * Scale()))); }
static int PageH(int i) { return max(1, int(lround(SeenSize(i).h * Scale()))); }
static std::wstring FileName(const std::wstring& path) { return path.substr(path.find_last_of(L"\\/") + 1); }

// Mouse position on the screen -> in the document area.
static POINT ViewPoint(int x, int y) {
    POINT p{x, y};
    ScreenToClient(g_wnd, &p);
    p.x -= g_ox;
    return p;
}
static POINT CursorPoint() {
    POINT p;
    GetCursorPos(&p);
    return ViewPoint(p.x, p.y);
}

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
        std::wstring name = FileName(g_path);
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
    if (first < last && PageRect(first).bottom <= 0) first++;  // only the gap below it is visible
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
        wants.push_back({i, false, prefetch, bw, bh, all, all, g_rot, g_dark});
        if (px <= kMaxWhole || prefetch) return;
        RECT r = PageRect(i), need;
        if (!IntersectRect(&need, &r, &view)) return;
        OffsetRect(&need, -r.left, -r.top);
        RECT area = need, whole{0, 0, w, h};
        InflateRect(&area, g_cw / 4, g_ch / 4);
        IntersectRect(&area, &area, &whole);
        wants.push_back({i, true, false, w, h, area, need, g_rot, g_dark});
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
        PageSize s = SeenSize(page);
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
    rc.right -= g_ox;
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

// ---- toolbar ----

static void UpdateBar() {
    BarState s;
    s.pages = PageCount();
    s.dark = g_dark;
    s.update = g_update != 0;
    if (s.pages) {
        int page = CurrentPage();
        auto layer = g_eng.Text(page);
        s.page = page + 1;
        s.zoom = int(lround(g_zoom * 100));
        s.contents = g_outlineOpen;
        s.fitWidth = g_fit == Fit::Width;
        s.search = g_searchOpen;
        s.noText = layer && !layer->HasText();
    }
    BarUpdate(g_wnd, s);
}

// Its icons need fonts, which take time to load. So at startup the bar is empty until the first page is on screen.
static void FillBar() {
    KillTimer(g_wnd, TIMER_BAR);
    if (!g_barWaits) return;
    g_barWaits = false;
    BarStart();
    UpdateBar();
    if (g_bench.empty()) SetTimer(g_wnd, TIMER_UPDATE, 3000, nullptr);  // no hurry
}

// ---- hint shown at the bottom of the window ----

static void ShowHint(std::wstring s, int ms = 3500) {
    g_hint = std::move(s);
    KillTimer(g_wnd, TIMER_HINT);
    if (ms) SetTimer(g_wnd, TIMER_HINT, ms, nullptr);
    InvalidateRect(g_wnd, nullptr, FALSE);
}

// ---- updates ----

static int Today() {
    FILETIME t;
    GetSystemTimeAsFileTime(&t);
    return int((ULONGLONG(t.dwHighDateTime) << 32 | t.dwLowDateTime) / 864000000000ULL);
}

static void NoteVersion(int latest) {
    g_update = latest > ParseVersion(TEXT(VERSION_TEXT)) ? latest : 0;
    UpdateBar();
}

// Once a day at most, and only while reading anyway. The answer is kept, so that the mark in the menu stays.
static void CheckDaily() {
    KillTimer(g_wnd, TIMER_UPDATE);
    if (!GetSetting(L"AutoUpdate", 1)) return;
    NoteVersion(GetSetting(L"LatestVersion", 0));
    if (GetSetting(L"UpdateChecked", 0) != Today()) AskForUpdate(g_wnd, WM_UPDATE, 0);
}

static void OnUpdate(int latest, bool byHand) {
    if (!latest) {
        if (byHand) ShowHint(L"Could not reach GitHub to check for updates.");
        return;
    }
    SetSetting(L"UpdateChecked", Today());
    SetSetting(L"LatestVersion", latest);
    NoteVersion(latest);
    if (!g_update) {
        if (byHand) ShowHint(L"You have the latest version.");
    } else if (byHand || GetSetting(L"UpdateTold", 0) != latest) {  // say it once; the mark in the menu stays
        SetSetting(L"UpdateTold", latest);
        ShowHint(L"StupidPDF " + VersionName(latest) + L" is available. You can get it from the menu.", 8000);
    }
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
        if (!layer->glyphs[i].HasBox()) continue;
        Glyph g = Seen(layer->glyphs[i], pos.page);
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
    for (auto& k : layer->glyphs) {
        if (!k.HasBox()) continue;
        Glyph g = Seen(k, p);
        if (px >= g.l - 2 && px <= g.r + 2 && py >= g.t - 1 && py <= g.b + 1) return true;
    }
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
    g_eng.Ocr(page, l.tag, g_rot);
}

static void StartOcrAll() {
    if (g_ocrAll) return;
    if (Languages().empty()) { StartOcr(0); return; }  // says why
    g_ocrAll = true;
    ShowHint(L"Recognizing text\x2026  (Esc to cancel)", 0);
    g_eng.OcrAll(Languages()[CurrentLanguage()].tag, g_rot);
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
    SetWindowPos(g_edit, nullptr, g_ox + e.left, e.top, e.right - e.left, e.bottom - e.top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

static void ShowMatch(const Match& m) {
    g_match = m;
    g_hasMatch = true;
    g_pendingFind = 0;
    if (g_fit == Fit::Page && CurrentPage() != m.page) GoToPage(m.page);
    RECT r = PageRect(m.page);
    Glyph box = Seen(m.box, m.page);
    int l = r.left + int(box.l * Scale()), t = r.top + int(box.t * Scale());
    int right = r.left + int(box.r * Scale()), b = r.top + int(box.b * Scale());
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

// Keys that keep their shortcut meaning in the search box and the contents panel.
static bool IsGlobalKey(const MSG& m) {
    if (m.message != WM_KEYDOWN && m.message != WM_SYSKEYDOWN) return false;
    if (m.wParam >= VK_F1 && m.wParam <= VK_F24) return true;
    if (m.wParam == VK_LEFT && m.message == WM_SYSKEYDOWN) return true;  // Back
    switch (m.wParam) {
        case VK_UP: case VK_DOWN: case VK_PRIOR: case VK_NEXT: return m.hwnd == g_edit;
        case VK_LEFT: case VK_RIGHT: case VK_HOME: case VK_END: case VK_SPACE: case VK_INSERT: case 'A': case 'C': return false;
    }
    return GetKeyState(VK_CONTROL) < 0;
}

// ---- jumping around ----

static void Remember() { g_history.push_back(MakeAnchor(g_cw / 2, 0)); }

static void GoBack() {
    if (g_history.empty()) return;
    Anchor a = g_history.back();
    g_history.pop_back();
    a.cx = g_cw / 2;
    Layout(a);
}

static void JumpTo(const Target& t) {
    if (t.page >= 0 && t.page < PageCount()) g_eng.GoTo(t);
}

// The engine has worked out where a target is: x, y in points from the top-left of the page.
static void OnGoTo(int page, int x, int y) {
    if (page >= PageCount()) return;
    Remember();
    if (g_fit == Fit::Page) { GoToPage(page); return; }
    Glyph g = Rotated({0, float(x), float(y), float(x), float(y)}, g_rot, g_sizes[page].w, g_sizes[page].h);
    LONGLONG top = g_tops[page] + LONGLONG(g.t * Scale());
    LONGLONG sx = g_sx;
    int px = int((max(g_docW, g_cw) - PageW(page)) / 2 + g.l * Scale());
    if (px < g_sx || px > g_sx + g_cw * 3 / 4) sx = px - Px(40);
    ScrollTo(sx, top - Px(8));
    g_outlinePage = CurrentPage();  // what was clicked stays marked, even if the end of the document is in the way
}

static void OpenUrl(const std::wstring& url) {
    // PDFs come from anywhere: only addresses for a browser or mail program, never files or programs.
    std::wstring clean = CleanUrl(url);
    if (clean.empty()) ShowHint(LinkHint(url));
    else ShellExecuteW(g_wnd, L"open", clean.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static bool LinkAt(int x, int y, Link& out) {
    if (!PageCount() || x < 0 || x >= g_cw || y < 0 || y >= g_ch) return false;
    int p = PageAt(g_sy + y);
    auto links = g_eng.Links(p);
    if (!links) return false;
    RECT r = PageRect(p);
    double px = (x - r.left) / Scale(), py = (y - r.top) / Scale();
    for (auto& k : *links) {
        Glyph g = Seen(k.box, p);
        if (px >= g.l && px <= g.r && py >= g.t && py <= g.b) { out = k; return true; }
    }
    return false;
}

static void Follow(const Link& k) {
    g_selA = g_selB = {};
    if (k.to.page >= 0) JumpTo(k.to);
    else OpenUrl(k.url);
}

static bool OpensAddress(const OutlineItem& o) { return o.to.page < 0 && !o.url.empty(); }

// Notes whether the mouse is over a link, and the address it would open.
static void Hover(POINT p) {
    RECT bar = BarLayout().all;
    bool overBar = g_searchOpen && PtInRect(&bar, p);
    Link k;
    g_overLink = !overBar && !g_selecting && LinkAt(p.x, p.y, k);
    std::wstring url = g_overLink && k.to.page < 0 ? LinkHint(k.url) : L"";
    if (url != g_hoverUrl) {
        g_hoverUrl = url;
        InvalidateRect(g_wnd, nullptr, FALSE);
    }
}

// The same for the contents, where an entry can open a web page. Without a position: the mouse isn't there.
static void HoverEntry(const POINT* p) {
    std::wstring url;
    TVHITTESTINFO hit{};
    TVITEMW item{TVIF_PARAM};
    if (p) hit.pt = *p;
    if (p && g_tree && !g_staleItems && (item.hItem = TreeView_HitTest(g_tree, &hit)) != nullptr && TreeView_GetItem(g_tree, &item) &&
        size_t(item.lParam) < g_outline.size() && OpensAddress(g_outline[item.lParam]))
        url = LinkHint(g_outline[item.lParam].url);
    if (url != g_hoverUrl) {
        g_hoverUrl = url;
        InvalidateRect(g_wnd, nullptr, FALSE);
    }
}

// Scrolling and zooming move links under a mouse that stays where it is.
static void UpdateHover() {
    POINT p;
    GetCursorPos(&p);
    if (WindowFromPoint(p) == g_wnd) {
        Hover(CursorPoint());
    } else if (g_tree && WindowFromPoint(p) == g_tree) {
        g_overLink = false;
        ScreenToClient(g_tree, &p);
        HoverEntry(&p);
    } else {
        g_overLink = false;
        g_hoverUrl.clear();
    }
}

// ---- contents panel ----

static int SplitterW() { return Px(5); }

static void PlaceOutline() {
    if (!g_tree) return;
    RECT rc;
    GetClientRect(g_wnd, &rc);
    int top = Px(6);
    SetWindowPos(g_tree, nullptr, 0, top, max(0, g_ox - SplitterW()), max(0, int(rc.bottom) - top), SWP_NOZORDER | SWP_NOACTIVATE | (g_outlineOpen ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
}

static void SetOutlineWidth(int px) {
    RECT rc;
    GetClientRect(g_wnd, &rc);
    Anchor a = MakeAnchor(g_cw / 2, 0);
    g_ox = px ? max(Px(120), min(px, max(Px(120), int(rc.right) * 2 / 3))) : 0;
    g_cw = rc.right - g_ox;
    g_ch = rc.bottom;
    a.cx = g_cw / 2;
    PlaceOutline();
    Layout(a);
    PlaceSearchBar();
    InvalidateRect(g_wnd, nullptr, FALSE);
}

static COLORREF PanelColor() { return g_dark ? RGB(32, 33, 36) : RGB(255, 255, 255); }

static void StyleOutline() {
    if (!g_tree) return;
    ThemeControl(g_tree, g_dark);
    TreeView_SetBkColor(g_tree, PanelColor());
    SendMessageW(g_tree, WM_SETFONT, WPARAM(UiFont()), FALSE);
    TreeView_SetItemHeight(g_tree, Px(30));
    TreeView_SetIndent(g_tree, Px(18));
    InvalidateRect(g_tree, nullptr, FALSE);
}

// One entry of the contents, in the style of the toolbar.
static LRESULT PaintOutlineItem(const NMTVCUSTOMDRAW* n) {
    if (n->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
    if (n->nmcd.dwDrawStage != CDDS_ITEMPREPAINT) return CDRF_DODEFAULT;
    auto item = HTREEITEM(n->nmcd.dwItemSpec);
    size_t i = size_t(n->nmcd.lItemlParam);
    RECT row, text;
    if (g_staleItems || i >= g_outline.size() || !TreeView_GetItemRect(g_tree, item, &row, FALSE) || !TreeView_GetItemRect(g_tree, item, &text, TRUE))
        return CDRF_DODEFAULT;
    static HDC mem = CreateCompatibleDC(nullptr);
    static HBITMAP bmp;
    static DWORD* bits;
    static int bw, bh, dpi;
    static HFONT bold, arrows, leaves;
    int w = row.right - row.left, h = row.bottom - row.top;
    if (w <= 0 || h <= 0) return CDRF_SKIPDEFAULT;
    if (w != bw || h != bh) {
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof bi.bmiHeader, w, -h, 1, 32, BI_RGB};
        void* p = nullptr;
        HBITMAP b = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
        if (!b) return CDRF_DODEFAULT;
        SelectObject(mem, b);
        if (bmp) DeleteObject(bmp);
        bmp = b;
        bits = static_cast<DWORD*>(p);
        bw = w;
        bh = h;
    }
    if (dpi != g_dpi) {
        SelectObject(mem, GetStockObject(SYSTEM_FONT));
        if (bold) DeleteObject(bold);
        if (arrows) DeleteObject(arrows);
        if (leaves) DeleteObject(leaves);
        LOGFONTW f;
        GetObjectW(UiFont(), sizeof f, &f);
        f.lfWeight = FW_SEMIBOLD;
        bold = CreateFontIndirectW(&f);
        arrows = IconFont(mem, Px(10));
        leaves = IconFont(mem, Px(13));
        dpi = g_dpi;
    }
    bool current = TreeView_GetSelection(g_tree) == item, hot = (n->nmcd.uItemState & CDIS_HOT) != 0;
    COLORREF ink = g_dark ? RGB(240, 240, 241) : RGB(27, 28, 31), soft = g_dark ? RGB(190, 193, 199) : RGB(80, 83, 89);
    RECT all{0, 0, w, h};
    SetDCBrushColor(mem, PanelColor());
    FillRect(mem, &all, HBRUSH(GetStockObject(DC_BRUSH)));
    if (current || hot) {
        COLORREF c = current ? (g_dark ? RGB(68, 70, 76) : RGB(222, 225, 231)) : g_dark ? RGB(52, 54, 58) : RGB(236, 238, 242);
        FillRound(bits, w, h, {Px(6), Px(1), w - Px(3), h - Px(1)}, Px(6), c);
    }
    SetBkMode(mem, TRANSPARENT);
    int x = text.left - row.left + Px(4);
    if (i + 1 < g_outline.size() && g_outline[i + 1].level > g_outline[i].level) {
        bool open = (TreeView_GetItemState(g_tree, item, TVIS_EXPANDED) & TVIS_EXPANDED) != 0;
        RECT a{x - Px(18), 0, x - Px(2), h};
        SelectObject(mem, arrows);
        SetTextColor(mem, soft);
        DrawTextW(mem, open ? L"\xE70D" : L"\xE76C", 1, &a, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    RECT t{x, 0, w - Px(10), h};
    if (OpensAddress(g_outline[i])) {  // leaves the document, which should be seen before the click
        RECT a{t.right - Px(16), 0, t.right, h};
        SelectObject(mem, leaves);
        SetTextColor(mem, soft);
        DrawTextW(mem, L"\xE8A7", 1, &a, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        t.right = a.left - Px(6);
    }
    SelectObject(mem, current ? bold : UiFont());
    SetTextColor(mem, current || !g_outline[i].level ? ink : soft);
    DrawTextW(mem, g_outline[i].title.c_str(), -1, &t, DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    BitBlt(n->nmcd.hdc, row.left, row.top, w, h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, GetStockObject(SYSTEM_FONT));  // UiFont() may be replaced
    return CDRF_SKIPDEFAULT;
}

// Marks the entry being read, once another page comes up.
static void FollowOutline() {
    int page = CurrentPage();
    if (!g_outlineOpen || page == g_outlinePage || g_staleItems || g_treeItems.empty() || g_treeItems.size() < g_outline.size()) return;
    g_outlinePage = page;
    auto at = [](size_t i) { return g_outline[i].to.page; };
    size_t best = g_outline.size();
    for (size_t i = 0; i < g_outline.size(); i++)
        if (at(i) >= 0 && at(i) <= page && (best == g_outline.size() || at(i) >= at(best))) best = i;
    HTREEITEM now = TreeView_GetSelection(g_tree), item = best < g_outline.size() ? g_treeItems[best] : nullptr;
    // Of several entries on that page, the one that was chosen stays.
    for (size_t i = 0; now && item && i < g_treeItems.size(); i++)
        if (g_treeItems[i] == now && at(i) == at(best)) return;
    // In a closed branch, mark the branch.
    for (HTREEITEM p = item; p && (p = TreeView_GetParent(g_tree, p)) != nullptr;)
        if (!(TreeView_GetItemState(g_tree, p, TVIS_EXPANDED) & TVIS_EXPANDED)) item = p;
    if (item != now) TreeView_SelectItem(g_tree, item);
}

static void CloseOutline() {
    if (!g_outlineOpen) return;
    g_outlineOpen = false;
    SetFocus(g_wnd);
    SetOutlineWidth(0);
}

// Windows takes about 0.1 ms to add or remove an entry, which would freeze the window for seconds when there are
// many. So this works for a moment only, and a timer calls it again until all is done.
static void FillTree() {
    static std::vector<HTREEITEM> parents, last;
    ULONGLONG end = GetTickCount64() + 30;
    g_fillingTree = true;
    SendMessageW(g_tree, WM_SETREDRAW, FALSE, 0);
    for (; g_staleItems && GetTickCount64() < end; g_staleItems--) {
        TreeView_DeleteItem(g_tree, g_treeItems.back());
        g_treeItems.pop_back();
    }
    while (!g_staleItems && g_treeItems.size() < g_outline.size() && GetTickCount64() < end) {
        size_t i = g_treeItems.size();
        const OutlineItem& o = g_outline[i];
        if (!i) {
            parents = {TVI_ROOT};
            last = {nullptr};
        }
        parents.resize(o.level + 1);
        last.resize(o.level + 1);
        TVINSERTSTRUCTW t{};
        t.hParent = parents[o.level];
        t.hInsertAfter = last[o.level] ? last[o.level] : TVI_FIRST;  // TVI_LAST would walk the list every time
        t.item.mask = TVIF_TEXT | TVIF_PARAM | TVIF_CHILDREN;
        t.item.pszText = const_cast<wchar_t*>(o.title.c_str());
        t.item.lParam = i;
        t.item.cChildren = i + 1 < g_outline.size() && g_outline[i + 1].level > o.level;
        HTREEITEM h = TreeView_InsertItem(g_tree, &t);
        g_treeItems.push_back(h);
        last[o.level] = h;
        parents.push_back(h);
        last.push_back(nullptr);
        // A single entry at the top is just the title: show what is in it.
        if (i == 1 && o.level && std::count_if(g_outline.begin(), g_outline.end(), [](auto& x) { return !x.level; }) == 1)
            TreeView_Expand(g_tree, TreeView_GetRoot(g_tree), TVE_EXPAND);
    }
    SendMessageW(g_tree, WM_SETREDRAW, TRUE, 0);
    g_fillingTree = false;
    if (g_staleItems || g_treeItems.size() < g_outline.size()) SetTimer(g_wnd, TIMER_TREE, USER_TIMER_MINIMUM, nullptr);
    else KillTimer(g_wnd, TIMER_TREE);
}

static void OnOutline() {
    g_outline = g_eng.Outline();
    bool asked = g_outlineAsked;
    g_outlineAsked = false;
    if (g_outline.empty()) {
        CloseOutline();
        if (asked) ShowHint(L"This PDF has no table of contents.");
        return;
    }
    if (!g_tree) {
        INITCOMMONCONTROLSEX ic{sizeof ic, ICC_TREEVIEW_CLASSES};
        InitCommonControlsEx(&ic);
        g_tree = CreateWindowExW(0, WC_TREEVIEWW, L"Contents", WS_CHILD | WS_TABSTOP | TVS_HASBUTTONS | TVS_LINESATROOT | TVS_SHOWSELALWAYS |
                                 TVS_NOHSCROLL | TVS_FULLROWSELECT | TVS_TRACKSELECT | TVS_INFOTIP, 0, 0, 0, 0, g_wnd, nullptr, g_inst, nullptr);
        TreeView_SetExtendedStyle(g_tree, TVS_EX_DOUBLEBUFFER, TVS_EX_DOUBLEBUFFER);
    }
    StyleOutline();
    g_outlinePage = -1;
    g_staleItems = g_treeItems.size();
    FillTree();
    g_outlineOpen = true;
    FollowOutline();  // before any key arrives, which would start from another entry
    SetOutlineWidth(Px(GetSetting(L"ContentsWidth", 260)));
    if (asked) SetFocus(g_tree);
}

static void ToggleOutline() {
    if (g_outlineOpen) { CloseOutline(); return; }
    g_outlineAsked = true;
    g_eng.LoadOutline();
}

static LRESULT OnTreeNotify(const NMHDR* n) {
    if (n->code == NM_CUSTOMDRAW) return PaintOutlineItem(reinterpret_cast<const NMTVCUSTOMDRAW*>(n));
    if (g_staleItems) return 0;  // entries of a document that is closed by now
    if (n->code == TVN_GETINFOTIPW) {  // for titles that don't fit; an address is shown by HoverEntry
        auto* t = reinterpret_cast<NMTVGETINFOTIPW*>(const_cast<NMHDR*>(n));
        size_t i = size_t(t->lParam);
        if (i < g_outline.size() && t->cchTextMax > 0) {
            lstrcpynW(t->pszText, g_outline[i].title.c_str(), t->cchTextMax);
        }
        return 0;
    }
    if (n->code == TVN_SELCHANGEDW && !g_fillingTree) {
        auto* t = reinterpret_cast<const NMTREEVIEWW*>(n);
        size_t i = size_t(t->itemNew.lParam);
        if (t->action != TVC_UNKNOWN && i < g_outline.size()) {
            g_outlinePage = CurrentPage();  // stay on this entry until the jump has been made
            if (g_outline[i].to.page >= 0) JumpTo(g_outline[i].to);
            else if (!g_outline[i].url.empty() && t->action == TVC_BYMOUSE) OpenUrl(g_outline[i].url);
        }
    }
    return 0;
}

// ---- view ----

static void Rotate(int by) {
    int page = CurrentPage();
    g_rot = (g_rot + by) & 3;
    Layout({page, 0, double(-Px(8)) / Scale(), 0, 0});
    GoToPage(page);
}

static void SetDark(bool on) {
    g_dark = on;
    SetSetting(L"Dark", on);
    ApplyTheme(g_wnd, on);
    StyleOutline();
    UpdateWants();
    InvalidateRect(g_wnd, nullptr, FALSE);
}

// ---- printing ----

static void StartPrinting() {
    if (!PageCount()) return;
    if (g_printing) {
        ShowHint(L"Still printing. Wait for it to finish, or press Esc to cancel.");
        return;
    }
    PrintJob job;
    PrintDialogResult r = ShowPrintDialog(g_wnd, g_inst, FileName(g_path), PageCount(), CurrentPage(), job);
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
static void PaintRange(HDC dc, int page, const TextLayer& layer, int from, int to, const RECT& r, HDC color, BYTE alpha) {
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
        if (!layer.glyphs[i].HasBox()) continue;
        Glyph g = Seen(layer.glyphs[i], page);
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
            PaintRange(dc, page, *layer, m.from, m.to, r, current ? orange : yellow, current ? 150 : 110);
        }
    if (selected) PaintRange(dc, page, *layer, page == a.page ? a.index : 0, page == b.page ? b.index : INT_MAX, r, blue, 90);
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

// The message, and below it the files opened lately.
static void PaintStart(HDC dc) {
    int shown = min(10, min(int(g_recents.size()), max(0, (g_ch - Px(190)) / Px(46))));
    RECT m{Px(20), 0, g_cw - Px(20), g_ch}, size = m;
    DrawTextW(dc, g_message.c_str(), -1, &size, DT_CENTER | DT_WORDBREAK | DT_CALCRECT | DT_NOPREFIX);
    int th = size.bottom - size.top, total = th + (shown ? Px(64) + shown * Px(46) : 0);
    m.top = max(Px(16), (g_ch - total) / 2);
    DrawTextW(dc, g_message.c_str(), -1, &m, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
    g_recentRects.clear();
    if (!shown) return;

    int w = min(Px(600), g_cw - Px(32)), x = (g_cw - w) / 2, y = m.top + th + Px(36);
    const COLORREF dim = g_dark ? RGB(150, 152, 156) : RGB(190, 194, 198);
    const UINT f = DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER;
    SetTextColor(dc, dim);
    RECT head{x + Px(12), y, x + w, y + Px(24)};
    DrawTextW(dc, L"Recent", -1, &head, f);
    y += Px(28);
    for (int i = 0; i < shown; i++, y += Px(46)) {
        RECT row{x, y, x + w, y + Px(44)};
        g_recentRects.push_back(row);
        if (i == g_hotRecent) {
            static HBRUSH hot = CreateSolidBrush(RGB(100, 105, 110)), hotDark = CreateSolidBrush(RGB(66, 68, 72));
            FillRect(dc, &row, g_dark ? hotDark : hot);
        }
        const std::wstring& p = g_recents[i].path;
        std::wstring name = FileName(p), folder = p.substr(0, p.size() - name.size());
        RECT a{x + Px(12), y + Px(3), x + w - Px(12), y + Px(23)}, b{x + Px(12), y + Px(21), x + w - Px(12), y + Px(41)};
        SetTextColor(dc, RGB(245, 245, 245));
        DrawTextW(dc, name.c_str(), -1, &a, f | DT_END_ELLIPSIS);
        SetTextColor(dc, dim);
        DrawTextW(dc, folder.c_str(), -1, &b, f | DT_PATH_ELLIPSIS);
    }
    SetTextColor(dc, RGB(240, 240, 240));
}

static int RecentAt(POINT p) {
    if (!PageCount() && !g_message.empty())
        for (size_t i = 0; i < g_recentRects.size(); i++)
            if (PtInRect(&g_recentRects[i], p)) return int(i);
    return -1;
}

static RECT HintBox(HDC dc, const std::wstring& text, UINT format) {
    RECT t{0, 0, max(1, g_cw - Px(44)), 0};
    DrawTextW(dc, text.c_str(), -1, &t, DT_CALCRECT | DT_NOPREFIX | (format & ~DT_END_ELLIPSIS));
    int w = min(int(t.right) + Px(28), g_cw - Px(16)), h = t.bottom + Px(16);
    return {(g_cw - w) / 2, g_ch - h - Px(20), (g_cw + w) / 2, g_ch - Px(20)};
}

static void PaintHint(HDC dc, const std::wstring& text, UINT format) {
    RECT b = HintBox(dc, text, format);
    static HBRUSH dark = CreateSolidBrush(RGB(32, 33, 36));
    FillRect(dc, &b, dark);
    if (!(format & DT_SINGLELINE)) InflateRect(&b, -Px(14), -Px(8));
    DrawTextW(dc, text.c_str(), -1, &b, DT_NOPREFIX | format);
}

// The address of the link under the mouse, on as many lines as its domain needs.
static void PaintAddress(HDC dc) {
    const UINT f = DT_WORDBREAK | DT_EDITCONTROL;  // together these break anywhere
    std::wstring text;
    for (size_t n = 1000; n > 10; n = n * 3 / 4) {
        text = ShortUrl(g_hoverUrl, n);
        RECT b = HintBox(dc, text, f);
        if (b.bottom - b.top <= g_ch / 3) break;
    }
    PaintHint(dc, text, f);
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
    static HBRUSH light = CreateSolidBrush(kBackground), darkBg = CreateSolidBrush(kDarkBackground);
    static HBRUSH darkPaper = CreateSolidBrush(RGB(kDarkPaper, kDarkPaper, kDarkPaper));
    HBRUSH bg = g_dark ? darkBg : light;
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
            if (whole && whole->rotation != g_rot) whole = nullptr;
            if (!whole || whole->partial) sharp = false;
            if (!whole) {
                FillRect(dc, &r, g_dark ? darkPaper : HBRUSH(GetStockObject(WHITE_BRUSH)));
            } else {
                HGDIOBJ old = SelectObject(src, whole->hbm);
                if (whole->w == w && whole->h == h)
                    BitBlt(dc, r.left, r.top, w, h, src, 0, 0, SRCCOPY);
                else
                    StretchBlt(dc, r.left, r.top, w, h, src, 0, 0, whole->w, whole->h, SRCCOPY);
                SelectObject(src, old);
            }
            auto part = g_eng.Bitmap(i, true);
            if (part && part->w == w && part->h == h && part->rotation == g_rot && part->dark == g_dark) {
                const RECT& a = part->area;
                HGDIOBJ old = SelectObject(src, part->hbm);
                BitBlt(dc, r.left + a.left, r.top + a.top, a.right - a.left, a.bottom - a.top, src, 0, 0, SRCCOPY);
                SelectObject(src, old);
            }
            PaintHighlights(dc, i, r);
        }
    } else if (!g_message.empty()) {
        PaintStart(dc);
    }
    // The address goes before any other message: it has to be seen before the click.
    if (!g_hoverUrl.empty()) PaintAddress(dc);
    else if (!g_hint.empty()) PaintHint(dc, g_hint, DT_END_ELLIPSIS | DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (g_searchOpen) PaintSearchBar(dc);
    BitBlt(wdc, g_ox, 0, g_cw, g_ch, dc, 0, 0, SRCCOPY);
    if (g_ox) {
        RECT s{0, 0, g_ox, g_ch}, line{g_ox - 1, 0, g_ox, g_ch};
        SetDCBrushColor(wdc, PanelColor());
        FillRect(wdc, &s, HBRUSH(GetStockObject(DC_BRUSH)));
        SetDCBrushColor(wdc, g_dark ? RGB(67, 69, 75) : RGB(213, 216, 221));
        FillRect(wdc, &line, HBRUSH(GetStockObject(DC_BRUSH)));
    }
    EndPaint(g_wnd, &ps);
    if (sharp && !g_bench.empty()) {
        GdiFlush();
        FinishBench();
    }
    FollowOutline();
    if (!g_barWaits) UpdateBar();
    else if (sharp) SetTimer(g_wnd, TIMER_BAR, 0, nullptr);
}

// ---- opening files and dialogs ----

static void OpenFile(const std::wstring& path, const std::string& password = {}) {
    g_path = path;
    g_sizes.clear();
    g_message.clear();
    g_selA = g_selB = {};
    g_selecting = g_panning = g_hasMatch = false;
    g_pendingFind = 0;
    g_ocrAll = false;
    g_hoverUrl.clear();
    g_history.clear();
    KillTimer(g_wnd, TIMER_REMEMBER);
    g_eng.Open(g_path, password);
    UpdateTitle();
    InvalidateRect(g_wnd, nullptr, FALSE);
}

// Notes where the open document is being read, for the next time it is opened.
static void RememberPlace() {
    if (!PageCount() || !g_bench.empty()) return;
    Anchor a = MakeAnchor(g_cw / 2, 0);
    SaveRecent({g_path, a.page, a.x, a.y, g_zoom, int(g_fit), g_rot, g_outlineOpen});
}

// Opens a document where it was left.
static void OpenPath(const std::wstring& path) {
    RememberPlace();
    static wchar_t full[32768];
    DWORD n = GetFullPathNameW(path.c_str(), _countof(full), full, nullptr);
    std::wstring p = n && n < _countof(full) ? full : path;
    g_fit = Fit::Auto;
    g_rot = 0;
    g_reloading = g_outlineRestore = false;
    for (auto& r : LoadRecents())
        if (!_wcsicmp(r.path.c_str(), p.c_str())) {
            g_fit = Fit(r.fit);
            g_zoom = max(kMinZoom, min(r.zoom, kMaxZoom));
            g_rot = r.rotation;
            g_outlineRestore = r.outline;
            g_reloadAnchor = {r.page, r.x, r.y, 0, 0};
            g_reloading = true;
            break;
        }
    OpenFile(p);
}

static void OpenDialog() {
    wchar_t file[32768] = L"";
    OPENFILENAMEW o{sizeof o};
    o.hwndOwner = g_wnd;
    o.lpstrFilter = L"PDF documents\0*.pdf\0All files\0*.*\0";
    o.lpstrFile = file;
    o.nMaxFile = _countof(file);
    o.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&o)) OpenPath(file);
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
    std::wstring name = FileName(g_path);
    g_sizes.clear();
    if (r != OPEN_OK) {
        FillBar();
        CloseOutline();
    }
    switch (r) {
        case OPEN_OK:
            g_sizes = g_eng.Sizes();
            g_hint.clear();
            g_reloadAnchor.cx = g_cw / 2;
            if (g_reloading) Layout(g_reloadAnchor);
            else Layout({0, 0, -1e6, 0, 0});
            g_reloading = false;
            if (g_outlineRestore) g_eng.LoadOutline();
            else CloseOutline();
            SetTimer(g_wnd, TIMER_REMEMBER, 1500, nullptr);  // later, to stay out of the way of the first page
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
        case OPEN_NOTFOUND:
            if (GetFileAttributesW(g_path.c_str()) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND) RemoveRecent(g_path);
            g_message = L"Can\x2019t read " + name + L".\n\nIt may have been moved, or you may not have permission to open it."; break;
        case OPEN_NOSANDBOX:
            g_message = L"Can\x2019t open " + name + L" safely.\n\nWindows could not set up the protected process that reads PDFs (error " +
                        std::to_wstring(g_eng.LastError()) + L"). Nothing was opened."; break;
        case OPEN_SLOW: g_message = name + L" takes too long to open.\n\nIt is probably damaged. Press F5 to try again."; break;
        case OPEN_CRASHED:
            // If it happened on a page in the middle, going back there would only repeat it.
            KillTimer(g_wnd, TIMER_REMEMBER);
            for (auto& k : LoadRecents())
                if (!_wcsicmp(k.path.c_str(), g_path.c_str())) { k.page = 0; k.x = k.y = 0; SaveRecent(k); break; }
            g_message = name + L" was closed, as reading it failed.\n\nIt may be damaged, or made to cause harm.\nPress F5 to try again from the first page.";
            break;
        case OPEN_NOENGINE: g_message = L"pdfium.dll is missing.\n\nReinstall StupidPDF."; break;
        default: g_message = L"Can\x2019t open " + name + L".\n\nIt is damaged, or not a PDF."; break;
    }
    g_recents = LoadRecents();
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

static void DropDown(int button);

static void Command(int id) {
    int page = CurrentPage(), line = Px(48);
    LONGLONG screen = max(1, g_ch - Px(40));
    if (id >= ID_RECENT && id < ID_RECENT + int(g_recents.size())) {
        OpenPath(std::wstring(g_recents[id - ID_RECENT].path));
        return;
    }
    switch (id) {
        case ID_OPEN: OpenDialog(); return;
        case ID_CLEARRECENT:
            ClearRecents();
            g_recents.clear();
            InvalidateRect(g_wnd, nullptr, FALSE);
            return;
        case ID_DARK: SetDark(!g_dark); return;
        case ID_LABELS:
            g_labels = !g_labels;
            SetSetting(L"ToolbarLabels", g_labels);
            BarLabels(g_labels);
            SetWindowPos(g_wnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
            return;
        case ID_MENU: DropDown(id); return;
        case ID_UPDATE: ShellExecuteW(g_wnd, L"open", kReleasePage, nullptr, nullptr, SW_SHOWNORMAL); return;
        case ID_CHECKUPDATE:
            ShowHint(L"Checking for updates\x2026", 0);
            AskForUpdate(g_wnd, WM_UPDATE, 1);
            return;
        case ID_AUTOUPDATE: {
            bool on = !GetSetting(L"AutoUpdate", 1);
            SetSetting(L"AutoUpdate", on);
            if (on) CheckDaily();
            else NoteVersion(0);
            return;
        }
        case ID_KEYS:
            MessageBoxW(g_wnd,
                        L"Ctrl+O\tOpen\nCtrl+P\tPrint\nF5\tReload the file\nCtrl+W\tClose\n\n"
                        L"Ctrl+F\tFind, then Enter or Shift+Enter\nCtrl+C\tCopy the selected text\nCtrl+A\tSelect all\n"
                        L"Ctrl+R\tRecognize text on this page\nCtrl+Shift+R\tRecognize text in the whole document\n\n"
                        L"Left, Right\tPrevious, next page\nCtrl+G\tGo to page\nAlt+Left\tBack to before a jump\nF9\tTable of contents\n\n"
                        L"Alt\tMenu\nCtrl+wheel\tZoom\nCtrl+0, 1, 2\tActual size, fit width, fit page\nCtrl+Left, Right\tRotate\nCtrl+D\tDark mode\nF11\tFull screen",
                        L"Keyboard shortcuts", MB_OK);
            return;
        case ID_ABOUT:
            MessageBoxW(g_wnd,
                        L"StupidPDF " VERSION_TEXT L"\nA fast PDF viewer.\n\n\x00A9 2027 DevelMagic s.r.o.\nApache License 2.0\n"
                        L"https://github.com/mejmo/StupidPDF\n\nBuilt with PDFium. The licenses are in the program\x2019s folder.",
                        L"About StupidPDF", MB_OK);
            return;
        case ID_CLOSE: PostMessageW(g_wnd, WM_CLOSE, 0, 0); return;
        case ID_FULLSCREEN: ToggleFullScreen(); return;
        case ID_RELOAD:
            if (g_path.empty()) return;
            if (PageCount()) {
                g_reloading = true;
                g_reloadAnchor = MakeAnchor(g_cw / 2, 0);
                g_outlineRestore = g_outlineOpen;
            }
            OpenFile(g_path);
            return;
        case ID_ESCAPE:
            if (g_printing) {
                g_eng.CancelPrint();
            } else if (g_ocrAll) {
                g_ocrAll = false;
                g_eng.CancelOcr();
                ShowHint(L"Stopped. Pages recognized so far can be searched and copied.");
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
        case ID_CLOSEFIND: CloseSearch(); break;
        case ID_ZOOMMENU: DropDown(id); break;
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
        case ID_OCRALL: StartOcrAll(); break;
        case ID_OUTLINE: ToggleOutline(); break;
        case ID_BACK: GoBack(); break;
        case ID_ROTATELEFT: Rotate(-1); break;
        case ID_ROTATERIGHT: Rotate(1); break;
        case ID_NEXTPAGE: GoToPage(page + 1); break;
        case ID_PREVPAGE: PreviousPage(); break;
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
                if (n > 0) {
                    Remember();
                    GoToPage(n - 1);
                }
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

static void FillLanguages(HMENU m) {
    while (DeleteMenu(m, 0, MF_BYPOSITION)) {}
    for (size_t i = 0; i < Languages().size(); i++)
        AppendMenuW(m, MF_STRING | (i == CurrentLanguage() ? MF_CHECKED : 0), ID_OCR_LANGUAGE + i, Languages()[i].name.c_str());
    if (Languages().empty()) AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"(no OCR languages installed)");
}

// Brings a menu up to date just before it opens.
static void PrepareMenu(HMENU m) {
    auto submenu = [](HMENU parent) {  // the first one
        for (int i = 0, n = GetMenuItemCount(parent); i < n; i++)
            if (HMENU s = GetSubMenu(parent, i)) return s;
        return HMENU(nullptr);
    };
    HMENU recent = submenu(g_menu), edit = nullptr;
    for (int i = 0, n = GetMenuItemCount(g_menu); i < n && !edit; i++)
        if (HMENU s = GetSubMenu(g_menu, i); s != recent) edit = s;
    if (m == submenu(edit)) {
        FillLanguages(m);
    } else if (m == recent) {
        g_recents = LoadRecents();
        while (DeleteMenu(m, 0, MF_BYPOSITION)) {}
        for (int i = 0; i < min(10, int(g_recents.size())); i++) {
            std::wstring t;
            for (wchar_t c : g_recents[i].path) t += c == L'&' ? std::wstring(L"&&") : std::wstring(1, c);
            if (t.size() > 90) t = t.substr(0, 30) + L"\x2026" + t.substr(t.size() - 58);
            if (i < 9) t = L"&" + std::to_wstring(i + 1) + L"  " + t;
            AppendMenuW(m, MF_STRING, ID_RECENT + i, t.c_str());
        }
        if (g_recents.empty()) AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"(none)");
        else {
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(m, MF_STRING, ID_CLEARRECENT, L"&Clear this list");
        }
    }
    if (m == g_menu) {
        DeleteMenu(m, ID_UPDATE, MF_BYCOMMAND);
        if (g_update) InsertMenuW(m, 0, MF_BYPOSITION | MF_STRING, ID_UPDATE, (L"&Update to " + VersionName(g_update) + L"\x2026").c_str());
    }
    bool doc = PageCount() > 0;
    for (int i = 0, n = GetMenuItemCount(m); i < n; i++) {
        int id = int(GetMenuItemID(m, i));
        bool on = doc, check = false;
        switch (id) {
            case ID_OPEN: case ID_CLOSE: case ID_FULLSCREEN: case ID_KEYS: case ID_ABOUT: on = true; break;
            case ID_RELOAD: on = !g_path.empty(); break;
            case ID_DARK: on = true; check = g_dark; break;
            case ID_LABELS: on = true; check = g_labels; break;
            case ID_UPDATE: case ID_CHECKUPDATE: on = true; break;
            case ID_AUTOUPDATE: on = true; check = GetSetting(L"AutoUpdate", 1) != 0; break;
            case ID_COPY: on = HasSelection(); break;
            case ID_BACK: on = doc && !g_history.empty(); break;
            case ID_OUTLINE: check = g_outlineOpen; break;
            case ID_FITWIDTH: check = doc && g_fit == Fit::Width; break;
            case ID_FITPAGE: check = doc && g_fit == Fit::Page; break;
            case ID_OCRALL: on = doc && !g_ocrAll; break;
            default: if (id < ID_OPEN || id >= ID_OCR_LANGUAGE) continue;  // separators, submenus and lists
        }
        EnableMenuItem(m, i, MF_BYPOSITION | (on ? MF_ENABLED : MF_GRAYED));
        CheckMenuItem(m, i, MF_BYPOSITION | (check ? MF_CHECKED : MF_UNCHECKED));
    }
}

// Opens the menu that belongs to a button of the toolbar.
static void DropDown(int button) {
    HMENU m;
    if (button == ID_MENU) {
        if (!g_menu) g_menu = GetSubMenu(LoadMenuW(g_inst, MAKEINTRESOURCEW(IDR_MENU)), 0);
        m = g_menu;
    } else {
        m = CreatePopupMenu();
        AppendMenuW(m, MF_STRING, ID_FITWIDTH, L"Fit &width\tCtrl+1");
        AppendMenuW(m, MF_STRING, ID_FITPAGE, L"Fit &page\tCtrl+2");
        AppendMenuW(m, MF_STRING, ID_ZOOM100, L"Actual &size\tCtrl+0");
    }
    TPMPARAMS t{sizeof t};
    RECT& r = t.rcExclude;
    if (!BarButton(g_wnd, button, r)) {  // full screen
        GetClientRect(g_wnd, &r);
        MapWindowPoints(g_wnd, nullptr, reinterpret_cast<POINT*>(&r), 2);
        r.bottom = r.top;
    }
    BarHold(g_wnd, button);
    bool right = button == ID_MENU;
    int id = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_VERTICAL | (right ? TPM_RIGHTALIGN : 0), right ? r.right : r.left, r.bottom, g_wnd, &t);
    BarHold(g_wnd, 0);
    if (!right) DestroyMenu(m);
    // A click on the button closes its menu, and would open it again.
    POINT p;
    MSG click;
    GetCursorPos(&p);
    if (!id && PtInRect(&r, p)) PeekMessageW(&click, g_wnd, WM_NCLBUTTONDOWN, WM_NCLBUTTONDOWN, PM_REMOVE);
    if (id) Command(id);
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
        FillLanguages(sub);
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
        POINT p{g_ox + g_cw / 2, g_ch / 2};
        ClientToScreen(g_wnd, &p);
        x = p.x;
        y = p.y;
    }
    POINT p = ViewPoint(x, y);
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
    if (LRESULT r; BarMessage(h, msg, wp, lp, r)) return r;
    int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
    if (msg >= WM_MOUSEFIRST && msg <= WM_MBUTTONDBLCLK) mx -= g_ox;  // from here on in the document area
    switch (msg) {
        case WM_SYSCOMMAND:
            // Alt or F10 opens the menu, and Alt with a letter what used to be in the menu bar under it.
            if ((wp & 0xFFF0) == SC_KEYMENU && (!lp || (lp < 128 && strchr("fevghFEVGH", int(lp))))) {
                if (!lp || lp == 'f' || lp == 'F') PostMessageW(h, WM_KEYDOWN, VK_DOWN, 0);
                else PostMessageW(h, WM_CHAR, lp, 0);
                DropDown(ID_MENU);
                return 0;
            }
            break;
        case WM_INITMENUPOPUP:
            if (!HIWORD(lp)) PrepareMenu(HMENU(wp));
            return 0;
        case WM_NOTIFY:
            if (reinterpret_cast<NMHDR*>(lp)->hwndFrom == g_tree) return OnTreeNotify(reinterpret_cast<NMHDR*>(lp));
            break;
        case WM_PAINT:
            UpdateHover();
            Paint();
            return 0;
        case WM_ERASEBKGND: return 1;
        case WM_SIZE: {
            if (wp == SIZE_MINIMIZED || g_inLayout) return 0;
            Anchor a = MakeAnchor(g_cw / 2, 0);
            if (g_ox) g_ox = min(g_ox, max(Px(120), LOWORD(lp) * 2 / 3));
            g_cw = max(1, LOWORD(lp) - g_ox);
            g_ch = HIWORD(lp);
            a.cx = g_cw / 2;
            PlaceOutline();
            Layout(a);
            PlaceSearchBar();
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        case WM_DPICHANGED: {
            Anchor a = MakeAnchor(g_cw / 2, 0);
            if (g_ox) g_ox = MulDiv(g_ox, LOWORD(wp), g_dpi);
            g_dpi = LOWORD(wp);
            StyleOutline();
            auto* r = reinterpret_cast<RECT*>(lp);
            Layout(a);
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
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
            if (HWND(wp) == h && !g_selecting) ContextMenu(mx, my);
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
                POINT p = ViewPoint(GET_X_LPARAM(lp), my);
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
                POINT p = ViewPoint(GET_X_LPARAM(lp), my);
                DragSelect(p.x, p.y);
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            SetFocus(h);
            if (g_ox && mx < 0) {  // the splitter
                g_splitting = true;
                SetCapture(h);
                return 0;
            }
            POINT at{mx, my};
            if (int i = RecentAt(at); i >= 0) {
                OpenPath(std::wstring(g_recents[i].path));
                return 0;
            }
            if (!PageCount() || g_panning) return 0;
            if (SearchBar bar = BarLayout(); g_searchOpen && PtInRect(&bar.all, at)) {
                if (PtInRect(&bar.close, at)) { CloseSearch(); return 0; }
                SetFocus(g_edit);
                int dir = PtInRect(&bar.next, at) ? 1 : PtInRect(&bar.prev, at) ? -1 : 0;
                if (dir && GetWindowTextLengthW(g_edit)) FindStep(dir);
                return 0;
            }
            TextPos p = HitText(mx, my);
            auto layer = g_eng.Text(p.page);
            g_downOnLink = !(wp & MK_SHIFT) && LinkAt(mx, my, g_downLink);
            g_downAt = at;
            if (layer && !layer->HasText() && !g_downOnLink) ShowHint(L"This page has no text to select. Press Ctrl+R to recognize it.");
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
            if (g_splitting) SetOutlineWidth(mx + g_ox + SplitterW() / 2);
            else if (g_selecting) DragSelect(mx, my);
            else if (g_panning) ScrollTo(g_panX + g_panFrom.x - mx, g_panY + g_panFrom.y - my);
            else if (int i = RecentAt({mx, my}); i != g_hotRecent) {
                g_hotRecent = i;
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP:
        case WM_MBUTTONUP:
            if (msg == WM_LBUTTONUP && g_splitting) {
                SetSetting(L"ContentsWidth", MulDiv(g_ox, 96, g_dpi));
                ReleaseCapture();
            } else if (msg == WM_LBUTTONUP ? g_selecting : g_panning) {
                bool click = msg == WM_LBUTTONUP && g_downOnLink && abs(mx - g_downAt.x) < Px(4) && abs(my - g_downAt.y) < Px(4);
                ReleaseCapture();
                g_downOnLink = false;
                if (click) Follow(Link(g_downLink));
            }
            return 0;
        case WM_CAPTURECHANGED:
            g_selecting = g_panning = g_splitting = false;
            KillTimer(h, TIMER_DRAG);
            return 0;
        case WM_TIMER:
            if (wp == TIMER_HINT) {
                KillTimer(h, TIMER_HINT);
                g_hint.clear();
                InvalidateRect(h, nullptr, FALSE);
            } else if (wp == TIMER_BAR) {
                FillBar();
            } else if (wp == TIMER_UPDATE) {
                CheckDaily();
            } else if (wp == TIMER_TREE) {
                FillTree();
            } else if (wp == TIMER_REMEMBER) {
                KillTimer(h, TIMER_REMEMBER);
                RememberPlace();
            } else if (wp == TIMER_DRAG && g_selecting) {  // scroll while dragging past the edge
                POINT p = CursorPoint();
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
                POINT p = CursorPoint();
                if (g_ox && p.x < 0) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                    return TRUE;
                }
                RECT bar = BarLayout().all;
                bool overBar = g_searchOpen && PtInRect(&bar, p);
                Hover(p);
                bool hand = g_overLink || RecentAt(p) >= 0;
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : g_selecting || (OverText(p.x, p.y) && !overBar) ? IDC_IBEAM : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_DROPFILES: {
            wchar_t file[32768];
            if (DragQueryFileW(HDROP(wp), 0, file, _countof(file))) {
                OpenPath(file);
                SetForegroundWindow(h);
            }
            DragFinish(HDROP(wp));
            return 0;
        }

        case WM_UPDATE: OnUpdate(int(wp), lp != 0); return 0;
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
        case WM_ENG_OUTLINE: OnOutline(); return 0;
        case WM_ENG_BADPAGE: ShowHint(L"Page " + std::to_wstring(wp + 1) + L" takes too long to read and was left out.", 6000); return 0;
        case WM_ENG_GOTO: OnGoTo(int(wp), int(lp >> 32), int(lp & 0xFFFFFFFF)); return 0;
        case WM_ENG_OCRALL:
            if (!g_ocrAll) return 0;
            if (int(wp) < int(lp)) {
                ShowHint(L"Recognizing text: page " + std::to_wstring(wp) + L" of " + std::to_wstring(lp) + L"\x2026  (Esc to cancel)", 0);
                return 0;
            }
            g_ocrAll = false;
            if (g_searchOpen) StartSearch(false);
            ShowHint(L"Text recognized in the whole document.", 5000);
            return 0;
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
            RememberPlace();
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
            if (wp) {
                RememberPlace();
                SavePlacement();
            }
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// Nothing here needs these, but someone who gets in through a PDF would. Programs may still be started and code
// generated, as opening links and printer drivers depend on it.
static void Harden() {
    PROCESS_MITIGATION_IMAGE_LOAD_POLICY images{};
    images.NoRemoteImages = images.NoLowMandatoryLabelImages = 1;
    SetProcessMitigationPolicy(ProcessImageLoadPolicy, &images, sizeof images);
    PROCESS_MITIGATION_EXTENSION_POINT_DISABLE_POLICY extensions{};
    extensions.DisableExtensionPoints = 1;
    SetProcessMitigationPolicy(ProcessExtensionPointDisablePolicy, &extensions, sizeof extensions);
    PROCESS_MITIGATION_FONT_DISABLE_POLICY fonts{};
    fonts.DisableNonSystemFonts = 1;
    SetProcessMitigationPolicy(ProcessFontDisablePolicy, &fonts, sizeof fonts);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    if (int r = SandboxMain(); r >= 0) return r;  // this process only reads a PDF for another one
    // Never load DLLs from the folder a PDF happens to be in.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    SetDllDirectoryW(L"");
    Harden();
    g_inst = inst;

    std::wstring file;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--bench") && i + 1 < argc) g_bench = argv[++i];
        else if (!wcscmp(argv[i], L"--uninstall")) {
            RemoveSandboxProfile();
            return 0;
        } else file = argv[i];
    }

    g_eng.Prepare();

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
    BarLabels(g_labels = GetSetting(L"ToolbarLabels", 1) != 0);
    g_dark = GetSetting(L"Dark", 0) != 0;
    if (g_dark) ApplyTheme(g_wnd, true);
    UpdateBar();

    // The document loads while Windows is still busy showing the window.
    g_eng.Start(g_wnd);
    if (!file.empty()) OpenPath(file);
    else {
        g_message = L"Drop a PDF here, or press Ctrl+O to open one.";
        g_recents = LoadRecents();
        EnableScrollBar(g_wnd, SB_VERT, ESB_DISABLE_BOTH);
        FillBar();
    }
    if (g_barWaits) SetTimer(g_wnd, TIMER_BAR, 400, nullptr);  // in case the first page is a slow one
    ShowFirst(show);

    HACCEL accel = LoadAcceleratorsW(inst, MAKEINTRESOURCEW(IDR_ACCEL));
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        bool inTree = g_tree && m.hwnd == g_tree;
        bool typing = inTree || (g_edit && m.hwnd == g_edit);
        if (typing && !inTree && SearchKey(m)) continue;
        if (inTree && m.message == WM_MOUSEMOVE) {
            POINT p{GET_X_LPARAM(m.lParam), GET_Y_LPARAM(m.lParam)};
            HoverEntry(&p);
        }
        if (inTree && m.message == WM_MOUSELEAVE) {
            HoverEntry(nullptr);
            UpdateHover();  // it may be over a link by now
        }
        if (inTree && m.message == WM_KEYDOWN && (m.wParam == VK_ESCAPE || m.wParam == VK_RETURN)) {
            SetFocus(g_wnd);
            continue;
        }
        if ((!typing || IsGlobalKey(m)) && TranslateAcceleratorW(g_wnd, accel, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}
