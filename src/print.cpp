#include "print.h"
#include <commdlg.h>
#include <cderr.h>
#include <dlgs.h>
#include <winspool.h>
#include <algorithm>
#include "resource.h"

static const int kPerSheet[] = {1, 2, 4, 6, 9, 16};

bool ParsePages(const std::wstring& text, int pageCount, std::vector<int>& out) {
    out.clear();
    size_t i = 0;
    auto blanks = [&] { while (i < text.size() && iswspace(text[i])) i++; };
    auto number = [&](int& n) {
        size_t start = i;
        for (n = 0; i < text.size() && text[i] >= '0' && text[i] <= '9' && n < 100000000; i++) n = n * 10 + (text[i] - '0');
        return i > start;
    };
    for (;;) {
        while (i < text.size() && (iswspace(text[i]) || text[i] == ',' || text[i] == ';')) i++;
        if (i == text.size()) return !out.empty();
        int a = 1, b;
        bool hasA = number(a);
        if (!hasA) a = 1;
        b = a;
        blanks();
        if (i < text.size() && (text[i] == '-' || text[i] == 0x2013)) {
            i++;
            blanks();
            bool hasB = number(b);
            if (!hasB) b = pageCount;  // "8-": to the end
            if (!hasA && !hasB) return false;
        } else if (!hasA) {
            return false;
        }
        if (a < 1 || b < 1 || a > pageCount || b > pageCount) return false;
        for (int p = a;; p += a <= b ? 1 : -1) {  // "5-1" prints backwards
            out.push_back(p - 1);
            if (p == b) break;
        }
    }
}

SheetPlan PlanSheet(int n, PrintOrientation orientation, PageSize page, bool now, double w, double h) {
    SheetPlan best{now, 1, 1};
    double bestScale = -1;
    for (bool landscape : {false, true}) {
        if (orientation != ORIENT_AUTO && landscape != (orientation == ORIENT_LANDSCAPE)) continue;
        double sw = landscape == now ? w : h, sh = landscape == now ? h : w;
        for (int cols = 1; cols <= n; cols++) {
            int rows = n / cols;
            if (cols * rows != n || cols > rows * 2 || rows > cols * 2) continue;  // 2x3, but not 1x6
            double scale = (std::min)(sw / cols / page.w, sh / rows / page.h);
            if (scale > bestScale * 1.001) {
                bestScale = scale;
                best = {landscape, cols, rows};
            }
        }
    }
    return best;
}

// ---- dialog ----

namespace {
struct Options {  // remembered until the program is closed
    int perSheet = 0, orientation = 0, color = 0, size = 0;
};
Options g_last;
HGLOBAL g_devMode, g_devNames;

struct State {
    int pageCount, current;
    PrintJob* job;
    short paper = 0;  // 0: as set in the printer's properties
};
}  // namespace

static int Sel(HWND h, int id) { return int(SendDlgItemMessageW(h, id, CB_GETCURSEL, 0, 0)); }

static bool ReadPages(HWND h, const State& s, std::vector<int>& out) {
    if (IsDlgButtonChecked(h, IDC_P_CURRENT)) {
        out = {s.current};
        return true;
    }
    if (IsDlgButtonChecked(h, IDC_P_RANGE)) {
        wchar_t t[1024] = L"";
        GetDlgItemTextW(h, IDC_P_PAGES, t, _countof(t));
        return ParsePages(t, s.pageCount, out);
    }
    out.resize(s.pageCount);
    for (int i = 0; i < s.pageCount; i++) out[i] = i;
    return true;
}

static void UpdateInfo(HWND h, const State& s) {
    std::vector<int> pages;
    std::wstring t;
    if (ReadPages(h, s, pages)) {
        int n = kPerSheet[(std::max)(0, Sel(h, IDC_P_PERSHEET))], count = int(pages.size()), sides = (count + n - 1) / n;
        t = std::to_wstring(count) + (count == 1 ? L" page" : L" pages");
        if (n > 1) t += L" on " + std::to_wstring(sides) + (sides == 1 ? L" side" : L" sides");
    }
    SetDlgItemTextW(h, IDC_P_INFO, t.c_str());
}

static void ResetPapers(HWND h) {
    SendDlgItemMessageW(h, IDC_P_PAPER, CB_RESETCONTENT, 0, 0);
    SendDlgItemMessageW(h, IDC_P_PAPER, CB_ADDSTRING, 0, LPARAM(L"As set in printer properties"));
    SendDlgItemMessageW(h, IDC_P_PAPER, CB_SETCURSEL, 0, 0);
}

// Filled only when opened: asking a network printer can take a while.
static void LoadPapers(HWND h) {
    HWND box = GetDlgItem(h, IDC_P_PAPER);
    if (SendMessageW(box, CB_GETCOUNT, 0, 0) > 1) return;
    wchar_t printer[512] = L"";
    GetDlgItemTextW(h, cmb4, printer, _countof(printer));
    int n = DeviceCapabilitiesW(printer, nullptr, DC_PAPERS, nullptr, nullptr);
    if (n <= 0) return;
    std::vector<WORD> ids(n);
    std::vector<wchar_t> names(size_t(n) * 64);
    if (DeviceCapabilitiesW(printer, nullptr, DC_PAPERNAMES, nullptr, nullptr) != n) return;
    DeviceCapabilitiesW(printer, nullptr, DC_PAPERS, LPWSTR(ids.data()), nullptr);
    DeviceCapabilitiesW(printer, nullptr, DC_PAPERNAMES, names.data(), nullptr);
    for (int i = 0; i < n; i++) {
        std::wstring name(&names[size_t(i) * 64], wcsnlen(&names[size_t(i) * 64], 64));
        LRESULT at = SendMessageW(box, CB_ADDSTRING, 0, LPARAM(name.c_str()));
        SendMessageW(box, CB_SETITEMDATA, at, ids[i]);
    }
}

static UINT_PTR CALLBACK PrintHook(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* s = static_cast<State*>(GetPropW(h, L"StupidPDF"));
    if (msg == WM_INITDIALOG) {
        s = reinterpret_cast<State*>(reinterpret_cast<PRINTDLGW*>(lp)->lCustData);
        SetPropW(h, L"StupidPDF", s);
        auto fill = [&](int id, std::initializer_list<const wchar_t*> items, int sel) {
            for (auto* t : items) SendDlgItemMessageW(h, id, CB_ADDSTRING, 0, LPARAM(t));
            SendDlgItemMessageW(h, id, CB_SETCURSEL, sel, 0);
        };
        fill(IDC_P_PERSHEET, {L"1", L"2", L"4", L"6", L"9", L"16"}, g_last.perSheet);
        fill(IDC_P_ORIENT, {L"Automatic", L"Portrait", L"Landscape"}, g_last.orientation);
        fill(IDC_P_COLOR, {L"Color", L"Grayscale"}, g_last.color);
        fill(IDC_P_SIZE, {L"Fit to paper", L"Actual size"}, g_last.size);
        ResetPapers(h);
        SendDlgItemMessageW(h, IDC_P_PAPER, CB_SETDROPPEDWIDTH, 320, 0);
        CheckRadioButton(h, IDC_P_ALL, IDC_P_RANGE, IDC_P_ALL);
        std::wstring label = L"C&urrent page (" + std::to_wstring(s->current + 1) + L")";
        SetDlgItemTextW(h, IDC_P_CURRENT, label.c_str());
        SendDlgItemMessageW(h, IDC_P_PAGES, EM_SETLIMITTEXT, 1000, 0);
        UpdateInfo(h, *s);
        return FALSE;
    }
    if (msg == WM_NCDESTROY) RemovePropW(h, L"StupidPDF");
    if (msg != WM_COMMAND || !s) return FALSE;

    int id = LOWORD(wp), code = HIWORD(wp);
    if (id == cmb4 && code == CBN_SELCHANGE) ResetPapers(h);
    if (id == IDC_P_PAPER && code == CBN_DROPDOWN) LoadPapers(h);
    if (id == IDC_P_PAGES && code == EN_CHANGE) CheckRadioButton(h, IDC_P_ALL, IDC_P_RANGE, IDC_P_RANGE);
    if (id == IDC_P_RANGE && code == BN_CLICKED) SetFocus(GetDlgItem(h, IDC_P_PAGES));
    if (id >= IDC_P_ALL && id <= IDC_P_PERSHEET) UpdateInfo(h, *s);
    if (id == IDOK) {
        PrintJob& j = *s->job;
        if (!ReadPages(h, *s, j.pages)) {
            std::wstring t = L"Type page numbers from 1 to " + std::to_wstring(s->pageCount) + L", for example: 1-3, 5, 8-";
            MessageBoxW(h, t.c_str(), L"Print", MB_ICONINFORMATION);
            SetFocus(GetDlgItem(h, IDC_P_PAGES));
            return TRUE;  // stay open
        }
        g_last = {Sel(h, IDC_P_PERSHEET), Sel(h, IDC_P_ORIENT), Sel(h, IDC_P_COLOR), Sel(h, IDC_P_SIZE)};
        int p = Sel(h, IDC_P_PAPER);
        s->paper = p > 0 ? short(SendDlgItemMessageW(h, IDC_P_PAPER, CB_GETITEMDATA, p, 0)) : 0;
    }
    return FALSE;
}

// Merges our choices into the printer settings and lets the driver check them.
static bool ApplySettings(const wchar_t* printer, const State& s, PrintJob& job) {
    HANDLE hp = nullptr;
    if (!OpenPrinterW(LPWSTR(printer), &hp, nullptr)) return false;
    LONG size = DocumentPropertiesW(nullptr, hp, LPWSTR(printer), nullptr, nullptr, 0);
    bool ok = size > 0;
    if (ok) {
        std::vector<BYTE> standard(size), merged(size);
        auto* def = reinterpret_cast<DEVMODEW*>(standard.data());
        ok = DocumentPropertiesW(nullptr, hp, LPWSTR(printer), def, nullptr, DM_OUT_BUFFER) == IDOK;
        if (ok && job.devmode.empty()) job.devmode = standard;
        if (ok) {
            DEVMODEW* dm = job.Mode();
            // "Automatic" gives way to an orientation chosen in the printer's own properties.
            if (job.orientation == ORIENT_AUTO && (dm->dmFields & DM_ORIENTATION) && dm->dmOrientation != def->dmOrientation)
                job.orientation = dm->dmOrientation == DMORIENT_LANDSCAPE ? ORIENT_LANDSCAPE : ORIENT_PORTRAIT;
            if (job.orientation != ORIENT_AUTO) {
                dm->dmFields |= DM_ORIENTATION;
                dm->dmOrientation = job.orientation == ORIENT_LANDSCAPE ? DMORIENT_LANDSCAPE : DMORIENT_PORTRAIT;
            }
            if (job.gray) {
                dm->dmFields |= DM_COLOR;
                dm->dmColor = DMCOLOR_MONOCHROME;
            }
            if (s.paper) {
                dm->dmFields = (dm->dmFields & ~(DM_PAPERLENGTH | DM_PAPERWIDTH | DM_FORMNAME)) | DM_PAPERSIZE;
                dm->dmPaperSize = s.paper;
            }
            if (dm->dmFields & DM_COPIES) dm->dmCopies = 1;  // copies are made here
            if (DocumentPropertiesW(nullptr, hp, LPWSTR(printer), reinterpret_cast<DEVMODEW*>(merged.data()), dm,
                                    DM_IN_BUFFER | DM_OUT_BUFFER) == IDOK)
                job.devmode = merged;
        }
    }
    ClosePrinter(hp);
    return ok;
}

PrintDialogResult ShowPrintDialog(HWND owner, HINSTANCE inst, const std::wstring& title, int pageCount, int currentPage, PrintJob& job) {
    State state{pageCount, currentPage, &job};
    PRINTDLGW pd{};
    for (int attempt = 0;; attempt++) {
        pd = {};
        pd.lStructSize = sizeof pd;
        pd.hwndOwner = owner;
        pd.hDevMode = g_devMode;
        pd.hDevNames = g_devNames;
        pd.Flags = PD_ALLPAGES | PD_NOSELECTION | PD_NOPAGENUMS | PD_HIDEPRINTTOFILE | PD_COLLATE | PD_ENABLEPRINTHOOK | PD_ENABLEPRINTTEMPLATE;
        pd.nCopies = 1;
        pd.hInstance = inst;
        pd.lpPrintTemplateName = MAKEINTRESOURCEW(IDD_PRINT);
        pd.lpfnPrintHook = PrintHook;
        pd.lCustData = LPARAM(&state);
        bool ok = PrintDlgW(&pd);
        g_devMode = pd.hDevMode;
        g_devNames = pd.hDevNames;
        if (ok) break;
        DWORD error = CommDlgExtendedError();
        if (!error) return PRINTDLG_CANCEL;
        // The printer used last time may have been removed: start over with the default one.
        if (g_devMode) GlobalFree(g_devMode);
        if (g_devNames) GlobalFree(g_devNames);
        g_devMode = g_devNames = nullptr;
        if (error == PDERR_NODEFAULTPRN) return PRINTDLG_CANCEL;  // Windows has already said so
        if (attempt) return PRINTDLG_FAILED;
    }

    job.perSheet = kPerSheet[g_last.perSheet];
    job.orientation = PrintOrientation(g_last.orientation);
    job.gray = g_last.color == 1;
    job.actualSize = g_last.size == 1;
    job.copies = (std::max)(1, int(pd.nCopies));
    job.collate = (pd.Flags & PD_COLLATE) != 0;

    std::wstring driver, printer;
    if (!pd.hDevNames) return PRINTDLG_FAILED;
    auto* names = static_cast<DEVNAMES*>(GlobalLock(pd.hDevNames));
    driver = reinterpret_cast<wchar_t*>(names) + names->wDriverOffset;
    printer = reinterpret_cast<wchar_t*>(names) + names->wDeviceOffset;
    GlobalUnlock(pd.hDevNames);
    if (pd.hDevMode) {
        auto* dm = static_cast<BYTE*>(GlobalLock(pd.hDevMode));
        auto* mode = reinterpret_cast<DEVMODEW*>(dm);
        job.devmode.assign(dm, dm + mode->dmSize + mode->dmDriverExtra);
        GlobalUnlock(pd.hDevMode);
    }
    if (!ApplySettings(printer.c_str(), state, job)) return PRINTDLG_FAILED;

    job.dc = CreateDCW(driver.c_str(), printer.c_str(), nullptr, job.Mode());
    if (!job.dc) return PRINTDLG_FAILED;
    DOCINFOW doc{sizeof doc};
    doc.lpszDocName = title.c_str();
    // Here rather than on the worker thread, as "Microsoft Print to PDF" now asks where to save.
    if (StartDocW(job.dc, &doc) <= 0) {
        DWORD error = GetLastError();
        DeleteDC(job.dc);
        job.dc = nullptr;
        job.error = error;
        return error == ERROR_CANCELLED || error == ERROR_PRINT_CANCELLED ? PRINTDLG_CANCEL : PRINTDLG_FAILED;
    }
    return PRINTDLG_START;
}
