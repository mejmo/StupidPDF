// The PDFium side. Runs in a sandbox: it gets a file to read and bitmaps to draw on, and nothing else.
// Requests come from our own window and are trusted; see protocol.h for the way back.
#include <emmintrin.h>
#include <algorithm>
#include <cmath>
#include <list>
#include <memory>
#include "fpdf_annot.h"
#include "fpdf_doc.h"
#include "fpdf_edit.h"
#include "fpdf_flatten.h"
#include "fpdf_formfill.h"
#include "fpdf_progressive.h"
#include "fpdf_text.h"
#include "fpdfview.h"
#include "links.h"
#include "sandbox.h"

static const size_t kMaxOpenPages = 8;
static const int kDarkGain = 209;  // black becomes light gray, not glaring white
static const LONGLONG kLoadToMemory = 32 << 20;  // smaller files are read whole, leaving them unlocked
static const double kMaxOutlineMs = 5000;

static double NowMs() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return c.QuadPart * 1000.0 / f.QuadPart;
}

// The bytes of a PDF, shared by the document on screen and the one being printed.
struct File {
    HANDLE h = INVALID_HANDLE_VALUE;
    std::vector<unsigned char> memory;
    FPDF_FILEACCESS access{};
    ~File() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }

    static int ReadBlock(void* param, unsigned long pos, unsigned char* buf, unsigned long size) {
        OVERLAPPED o{};
        o.Offset = pos;
        DWORD got = 0;
        return ReadFile(HANDLE(param), buf, size, &got, &o) && got == size;
    }
    OpenResult Read() {
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(h, &size)) return OPEN_NOTFOUND;
        if (size.QuadPart == 0 || size.QuadPart > MAXDWORD) return OPEN_BAD;
        access = {DWORD(size.QuadPart), ReadBlock, h};
        if (size.QuadPart > kLoadToMemory) return OPEN_OK;
        memory.resize(size_t(size.QuadPart));
        if (!ReadBlock(h, 0, memory.data(), DWORD(size.QuadPart))) return OPEN_NOTFOUND;
        CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
        return OPEN_OK;
    }
    FPDF_DOCUMENT Load(const std::string& password) {
        const char* pass = password.empty() ? nullptr : password.c_str();
        return memory.empty() ? FPDF_LoadCustomDocument(&access, pass) : FPDF_LoadMemDocument64(memory.data(), memory.size(), pass);
    }
};

static std::shared_ptr<File> g_file, g_printFile;
static std::string g_password;
static FPDF_DOCUMENT g_doc, g_printDoc;
static FPDF_FORMHANDLE g_form;  // only used to draw filled-in form fields
static FPDF_FORMFILLINFO g_formInfo;
static std::list<std::pair<int, FPDF_PAGE>> g_pages;  // most recently used first
static FPDF_PAGE g_printPage;
static int g_printIndex = -1;

// ---- document ----

static void ClosePage(FPDF_PAGE p) {
    if (g_form) FORM_OnBeforeClosePage(p, g_form);
    FPDF_ClosePage(p);
}

// PDFium requires these callbacks to exist, but nothing here is interactive.
static void OpenForm() {
    if (FPDF_GetFormType(g_doc) == FORMTYPE_NONE) return;
    g_formInfo = {};
    g_formInfo.version = 1;
    g_formInfo.FFI_Invalidate = [](FPDF_FORMFILLINFO*, FPDF_PAGE, double, double, double, double) {};
    g_formInfo.FFI_SetCursor = [](FPDF_FORMFILLINFO*, int) {};
    g_formInfo.FFI_SetTimer = [](FPDF_FORMFILLINFO*, int, TimerCallback) { return 0; };
    g_formInfo.FFI_KillTimer = [](FPDF_FORMFILLINFO*, int) {};
    g_formInfo.FFI_GetLocalTime = [](FPDF_FORMFILLINFO*) { return FPDF_SYSTEMTIME{}; };
    g_formInfo.FFI_GetPage = [](FPDF_FORMFILLINFO*, FPDF_DOCUMENT, int) -> FPDF_PAGE { return nullptr; };
    g_formInfo.FFI_GetCurrentPage = [](FPDF_FORMFILLINFO*, FPDF_DOCUMENT) -> FPDF_PAGE { return nullptr; };
    g_formInfo.FFI_GetRotation = [](FPDF_FORMFILLINFO*, FPDF_PAGE) { return 0; };
    g_formInfo.FFI_ExecuteNamedAction = [](FPDF_FORMFILLINFO*, FPDF_BYTESTRING) {};
    g_form = FPDFDOC_InitFormFillEnvironment(g_doc, &g_formInfo);
    if (g_form) FPDF_SetFormFieldHighlightAlpha(g_form, 0);
}

static void CloseDoc() {
    for (auto& p : g_pages) ClosePage(p.second);
    g_pages.clear();
    if (g_form) FPDFDOC_ExitFormFillEnvironment(g_form);
    g_form = nullptr;
    if (g_doc) FPDF_CloseDocument(g_doc);
    g_doc = nullptr;
    g_file.reset();
}

static OpenResult Load(HANDLE h, const std::string& password) {
    g_file = std::make_shared<File>();
    g_file->h = h;
    g_password = password;
    if (OpenResult r = g_file->Read(); r != OPEN_OK) return r;
    g_doc = g_file->Load(password);
    if (!g_doc) return FPDF_GetLastError() == FPDF_ERR_PASSWORD ? OPEN_PASSWORD : OPEN_BAD;
    return FPDF_GetPageCount(g_doc) > 0 ? OPEN_OK : OPEN_BAD;
}

static void PutSize(Writer& out, FPDF_DOCUMENT doc, int i) {
    FS_SIZEF s{};
    if (!FPDF_GetPageSizeByIndexF(doc, i, &s) || !(s.width > 0) || !(s.height > 0)) s = {612, 792};
    out.Put(s.width);
    out.Put(s.height);
}

// As many as can be done in the time given, but at least one.
static void Sizes(Writer& out, FPDF_DOCUMENT doc, int first, int count, double ms) {
    size_t at = out.data.size();
    out.Put(DWORD(0));
    int n = doc ? (std::min)(FPDF_GetPageCount(doc), kMaxPages) : 0, done = 0;
    for (double end = NowMs() + ms; done < count && first + done < n;) {
        PutSize(out, doc, first + done++);
        if (NowMs() > end || SandboxCancelled()) break;
    }
    memcpy(&out.data[at], &done, sizeof done);
}

static FPDF_PAGE Page(int i) {
    for (auto it = g_pages.begin(); it != g_pages.end(); ++it)
        if (it->first == i) {
            g_pages.splice(g_pages.begin(), g_pages, it);
            return g_pages.front().second;
        }
    FPDF_PAGE p = g_doc ? FPDF_LoadPage(g_doc, i) : nullptr;
    if (!p) return nullptr;
    if (g_form) FORM_OnAfterLoadPage(p, g_form);
    g_pages.emplace_front(i, p);
    if (g_pages.size() > kMaxOpenPages) {
        ClosePage(g_pages.back().second);
        g_pages.pop_back();
    }
    return p;
}

// ---- drawing ----

struct View {
    int page, w, h;  // w, h: full page in pixels
    RECT area;       // the part to draw
    int rotation;
};

// Turns light colors dark and the other way round, keeping their hue. Pictures stay as they are,
// unless they make up most of the page: then it is a scan.
static void Darken(const View& t, FPDF_PAGE page, unsigned char* bits, int w, int h) {
    std::vector<RECT> keep;
    double covered = 0;
    int n = FPDFPage_CountObjects(page);
    for (int i = 0; i < n && keep.size() < 500; i++) {
        FPDF_PAGEOBJECT o = FPDFPage_GetObject(page, i);
        float l, b, r, top;
        if (FPDFPageObj_GetType(o) != FPDF_PAGEOBJ_IMAGE || !FPDFPageObj_GetBounds(o, &l, &b, &r, &top)) continue;
        int x0, y0, x1, y1;
        FPDF_PageToDevice(page, -t.area.left, -t.area.top, t.w, t.h, t.rotation, l, top, &x0, &y0);
        FPDF_PageToDevice(page, -t.area.left, -t.area.top, t.w, t.h, t.rotation, r, b, &x1, &y1);
        RECT c{(std::min)(x0, x1), (std::min)(y0, y1), (std::max)(x0, x1), (std::max)(y0, y1)};
        covered += (double(c.right) - c.left) * (double(c.bottom) - c.top);
        keep.push_back(c);
    }
    if (covered > 0.6 * t.w * t.h) keep.clear();
    std::vector<char> skip(w);
    for (int y = 0; y < h; y++) {
        bool any = false;
        for (auto& c : keep)
            if (y >= c.top && y < c.bottom && c.left < w && c.right > 0) {
                if (!any) std::fill(skip.begin(), skip.end(), char(0));
                any = true;
                std::fill(skip.begin() + (std::max)(0L, c.left), skip.begin() + (std::max)(0L, (std::min)(LONG(w), c.right)), char(1));
            }
        unsigned char* p = bits + size_t(y) * w * 4;
        int x = 0;
        if (!any) {  // four pixels at a time
            const __m128i zero = _mm_setzero_si128(), low = _mm_set1_epi32(0xFF), full = _mm_set1_epi16(255);
            const __m128i gain = _mm_set1_epi16(kDarkGain), paper = _mm_set1_epi16(kDarkPaper);
            for (; x + 4 <= w; x += 4, p += 16) {
                __m128i c = _mm_loadu_si128(reinterpret_cast<__m128i*>(p));
                __m128i g = _mm_srli_epi32(c, 8), r = _mm_srli_epi32(c, 16);
                __m128i hi = _mm_and_si128(_mm_max_epu8(c, _mm_max_epu8(g, r)), low), lo = _mm_and_si128(_mm_min_epu8(c, _mm_min_epu8(g, r)), low);
                __m128i sum = _mm_add_epi32(hi, lo);
                sum = _mm_or_si128(sum, _mm_slli_epi32(sum, 16));
                auto turn = [&](__m128i v, __m128i k) {
                    v = _mm_add_epi16(v, _mm_sub_epi16(full, k));
                    return _mm_add_epi16(_mm_srli_epi16(_mm_mullo_epi16(v, gain), 8), paper);
                };
                _mm_storeu_si128(reinterpret_cast<__m128i*>(p), _mm_packus_epi16(turn(_mm_unpacklo_epi8(c, zero), _mm_unpacklo_epi32(sum, sum)),
                                                                                  turn(_mm_unpackhi_epi8(c, zero), _mm_unpackhi_epi32(sum, sum))));
            }
        }
        for (; x < w; x++, p += 4) {
            if (any && skip[x]) continue;
            int shift = 255 - (std::max)({p[0], p[1], p[2]}) - (std::min)({p[0], p[1], p[2]});
            for (int k = 0; k < 3; k++) p[k] = (unsigned char)(((p[k] + shift) * kDarkGain >> 8) + kDarkPaper);
        }
    }
}

static void Gray(unsigned char* p, size_t pixels) {
    for (; pixels; pixels--, p += 4) p[0] = p[1] = p[2] = (unsigned char)((p[0] * 29 + p[1] * 150 + p[2] * 77) >> 8);
}

// Printing ignores form fields and notes unless they are made part of the page.
static FPDF_PAGE PrintPage(int i) {
    if (i == g_printIndex) return g_printPage;
    if (g_printPage) FPDF_ClosePage(g_printPage);
    g_printIndex = i;
    g_printPage = g_printDoc ? FPDF_LoadPage(g_printDoc, i) : nullptr;
    if (g_printPage && FPDFPage_GetAnnotCount(g_printPage) > 0 && FPDFPage_Flatten(g_printPage, FLAT_PRINT) == FLATTEN_SUCCESS) {
        FPDF_ClosePage(g_printPage);
        g_printPage = FPDF_LoadPage(g_printDoc, i);
    }
    return g_printPage;
}

static void Render(Reader& in, Writer& out, bool print) {
    auto handle = in.Get<unsigned long long>();
    View t = in.Get<View>();
    bool special = in.Get<int>() != 0;  // dark on the screen, gray on paper
    int w = t.area.right - t.area.left, h = t.area.bottom - t.area.top;
    Pixels px(handle, size_t(w) * h * 4, true);
    if (!px.bits) { out.Put(0); return; }
    FPDF_BITMAP fb = FPDFBitmap_CreateEx(w, h, FPDFBitmap_BGRx, px.bits, w * 4);
    FPDFBitmap_FillRect(fb, 0, 0, w, h, 0xFFFFFFFF);
    bool done = true;
    if (FPDF_PAGE page = print ? PrintPage(t.page) : Page(t.page)) {
        IFSDK_PAUSE pause{1, [](IFSDK_PAUSE*) -> FPDF_BOOL { return SandboxCancelled(); }, nullptr};
        int s = FPDF_RenderPageBitmap_Start(fb, page, -t.area.left, -t.area.top, t.w, t.h, t.rotation, print ? FPDF_PRINTING : FPDF_ANNOT, &pause);
        done = s != FPDF_RENDER_TOBECONTINUED;
        FPDF_RenderPage_Close(page);
        if (done && !print && g_form) FPDF_FFLDraw(g_form, fb, page, -t.area.left, -t.area.top, t.w, t.h, t.rotation, FPDF_ANNOT);
        if (done && special && !print) Darken(t, page, px.bits, w, h);
        if (done && special && print) Gray(px.bits, size_t(w) * h);
    }
    FPDFBitmap_Destroy(fb);
    out.Put(int(done));
}

// ---- text ----

static void Text(Reader& in, Writer& out) {
    int i = in.Get<int>();
    // keep: leave the page open for rendering. Passes over the whole document don't, as that would
    // push out the pages being looked at.
    bool keep = in.Get<int>() != 0;
    bool open = keep || std::any_of(g_pages.begin(), g_pages.end(), [&](auto& p) { return p.first == i; });
    FPDF_PAGE page = open ? Page(i) : g_doc ? FPDF_LoadPage(g_doc, i) : nullptr;
    FPDF_TEXTPAGE tp = page ? FPDFText_LoadPage(page) : nullptr;
    int n = tp ? (std::max)(0, (std::min)(FPDFText_CountChars(tp), int(kMaxGlyphs))) : 0;
    out.data.reserve(4 + size_t(n) * 20);
    out.Put(DWORD(n));
    if (tp) {
        // PDFium converts coordinates to whole pixels only, so derive the exact transform at 64x scale.
        const double S = 64, U = 1000;
        int W = int(FPDF_GetPageWidthF(page) * S), H = int(FPDF_GetPageHeightF(page) * S);
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        FPDF_PageToDevice(page, 0, 0, W, H, 0, 0, 0, &x0, &y0);
        FPDF_PageToDevice(page, 0, 0, W, H, 0, U, 0, &x1, &y1);
        FPDF_PageToDevice(page, 0, 0, W, H, 0, 0, U, &x2, &y2);
        double a = (x1 - x0) / U / S, b = (y1 - y0) / U / S, c = (x2 - x0) / U / S, e = (y2 - y0) / U / S;
        for (int k = 0; k < n; k++) {
            Glyph g{char32_t(FPDFText_GetUnicode(tp, k)), 0, 0, 0, 0};
            FS_RECTF r{};
            if (FPDFText_IsGenerated(tp, k) != 1 && FPDFText_GetLooseCharBox(tp, k, &r)) {
                double ax = x0 / S + a * r.left + c * r.top, ay = y0 / S + b * r.left + e * r.top;
                double bx = x0 / S + a * r.right + c * r.bottom, by = y0 / S + b * r.right + e * r.bottom;
                g.l = float((std::min)(ax, bx));
                g.r = float((std::max)(ax, bx));
                g.t = float((std::min)(ay, by));
                g.b = float((std::max)(ay, by));
            }
            out.Box(g);
        }
        FPDFText_ClosePage(tp);
    }
    if (page && !open) FPDF_ClosePage(page);
}

// ---- links and contents ----

static Target ReadDest(FPDF_DEST dest) {
    Target t;
    if (!dest) return t;
    t.page = FPDFDest_GetDestPageIndex(g_doc, dest);
    FPDF_BOOL hx = 0, hy = 0, hz = 0;
    FS_FLOAT x = 0, y = 0, z = 0;
    if (FPDFDest_GetLocationInPage(dest, &hx, &hy, &hz, &x, &y, &z) && hy) {
        t.hasPos = true;
        t.x = hx ? x : 0;
        t.y = y;
        return t;
    }
    unsigned long n = 0;
    FS_FLOAT p[4] = {};
    unsigned long view = FPDFDest_GetView(dest, &n, p);
    if ((view == PDFDEST_VIEW_FITH || view == PDFDEST_VIEW_FITBH) && n >= 1) { t.hasPos = true; t.y = p[0]; }
    if (view == PDFDEST_VIEW_FITR && n >= 4) { t.hasPos = true; t.x = p[0]; t.y = p[3]; }
    return t;
}

static void Put(Writer& out, const Target& t) {
    out.Put(t.page);
    out.Put(int(t.hasPos));
    out.Put(t.x);
    out.Put(t.y);
}

// Only places in this document and web addresses; PDFs can also ask to start programs or open files.
// budget: characters that may still be read.
static void ReadAction(FPDF_ACTION action, Target& to, std::wstring& url, size_t& budget) {
    unsigned long type = action ? FPDFAction_GetType(action) : 0;
    if (type == PDFACTION_GOTO) to = ReadDest(FPDFAction_GetDest(g_doc, action));
    if (type == PDFACTION_URI) {
        size_t n = FPDFAction_GetURIPath(g_doc, action, nullptr, 0);
        if (!n || n > kMaxUrl || n > budget) return;
        budget -= n;
        std::string s(n, '\0');
        FPDFAction_GetURIPath(g_doc, action, s.data(), (unsigned long)s.size());
        s.resize(strlen(s.c_str()));
        url.resize(s.size());
        url.resize(MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), url.data(), int(url.size())));
    }
}

// The box of a page rectangle as displayed, in points.
static Glyph ToBox(FPDF_PAGE page, double l, double t, double r, double b) {
    const double S = 64;
    int W = int(FPDF_GetPageWidthF(page) * S), H = int(FPDF_GetPageHeightF(page) * S), x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    FPDF_PageToDevice(page, 0, 0, W, H, 0, l, t, &x0, &y0);
    FPDF_PageToDevice(page, 0, 0, W, H, 0, r, b, &x1, &y1);
    return {0, float((std::min)(x0, x1) / S), float((std::min)(y0, y1) / S), float((std::max)(x0, x1) / S), float((std::max)(y0, y1) / S)};
}

static void Links(Reader& in, Writer& out) {
    DWORD count = 0;
    out.Put(count);
    size_t budget = kMaxLinkText;
    auto add = [&](const Link& k) {
        out.Box(k.box);
        Put(out, k.to);
        out.Text(k.url);
        count++;
    };
    FPDF_PAGE page = Page(in.Get<int>());
    if (!page) return;
    int pos = 0;
    FPDF_LINK link;
    while (count < kMaxLinks && FPDFLink_Enumerate(page, &pos, &link)) {
        Link k;
        FS_RECTF r{};
        if (!FPDFLink_GetAnnotRect(link, &r)) continue;
        k.to = ReadDest(FPDFLink_GetDest(g_doc, link));
        if (k.to.page < 0) ReadAction(FPDFLink_GetAction(link), k.to, k.url, budget);
        k.box = ToBox(page, r.left, r.top, r.right, r.bottom);
        if (k.to.page >= 0 || !k.url.empty()) add(k);
    }
    // Addresses that are merely written in the text.
    if (FPDF_TEXTPAGE tp = FPDFText_LoadPage(page)) {
        if (FPDF_PAGELINK web = FPDFLink_LoadWebLinks(tp)) {
            int n = FPDFLink_CountWebLinks(web);
            for (int i = 0; i < n && count < kMaxLinks; i++) {
                Link k;
                int len = FPDFLink_GetURL(web, i, nullptr, 0);
                if (len <= 1 || size_t(len) > kMaxUrl) continue;
                k.url.resize(len);
                FPDFLink_GetURL(web, i, reinterpret_cast<unsigned short*>(k.url.data()), len);
                k.url.resize(wcslen(k.url.c_str()));
                for (int j = 0, m = FPDFLink_CountRects(web, i); j < m && count < kMaxLinks && budget >= k.url.size(); j++) {
                    double l, t, r, b;
                    if (!FPDFLink_GetRect(web, i, j, &l, &t, &r, &b)) continue;
                    k.box = ToBox(page, l, t, r, b);
                    budget -= k.url.size();
                    add(k);
                }
            }
            FPDFLink_CloseWebLinks(web);
        }
        FPDFText_ClosePage(tp);
    }
    memcpy(out.data.data(), &count, sizeof count);
}

static void Outline(Writer& out) {
    DWORD count = 0;
    out.Put(count);
    if (!g_doc) return;
    // Limits, as a damaged file can link its entries in a circle.
    size_t budget = kMaxOutlineText;
    bool full = false;
    double end = NowMs() + kMaxOutlineMs;
    auto walk = [&](auto& self, FPDF_BOOKMARK parent, int level) -> void {
        for (auto b = FPDFBookmark_GetFirstChild(g_doc, parent); b; b = FPDFBookmark_GetNextSibling(g_doc, b)) {
            if (full || count >= kMaxOutlineItems || NowMs() > end || SandboxCancelled()) return;
            std::wstring title(FPDFBookmark_GetTitle(b, nullptr, 0) / 2, L'\0'), url;
            if (title.size() > budget) { full = true; return; }
            budget -= title.size();
            if (!title.empty()) FPDFBookmark_GetTitle(b, title.data(), (unsigned long)(title.size() * 2));
            Target to = ReadDest(FPDFBookmark_GetDest(g_doc, b));
            if (to.page < 0) ReadAction(FPDFBookmark_GetAction(b), to, url, budget);
            out.Put(level);
            Put(out, to);
            out.Text(std::wstring(title.c_str(), wcsnlen(title.c_str(), (std::min)(title.size(), kMaxTitle))));
            out.Text(url);
            count++;
            if (level < kMaxOutlineLevel) self(self, b, level + 1);
        }
    };
    walk(walk, nullptr, 0);
    memcpy(out.data.data(), &count, sizeof count);
}

// ---- requests ----

DWORD StartPdf() {
    wchar_t exe[MAX_PATH * 4];
    GetModuleFileNameW(nullptr, exe, _countof(exe));
    std::wstring dll(exe);
    dll = dll.substr(0, dll.find_last_of(L'\\') + 1) + L"pdfium.dll";
    if (!LoadLibraryExW(dll.c_str(), nullptr, 0)) return GetLastError();
    FPDF_LIBRARY_CONFIG cfg{};
    cfg.version = 2;
    FPDF_InitLibraryWithConfig(&cfg);
    return 0;
}

static void ClosePrint() {
    if (g_printPage) FPDF_ClosePage(g_printPage);
    if (g_printDoc) FPDF_CloseDocument(g_printDoc);
    g_printPage = nullptr;
    g_printDoc = nullptr;
    g_printIndex = -1;
    g_printFile.reset();
}

void HandlePdf(Op op, Reader& in, Writer& out) {
    switch (op) {
        case Op::Open: {
            CloseDoc();
            HANDLE h = HANDLE(in.Get<unsigned long long>());
            std::wstring p = in.Text(4096);
            std::string password;
            for (wchar_t c : p) password += char(c);  // each holds one byte of UTF-8
            OpenResult r = Load(h, password);
            if (r != OPEN_OK) CloseDoc();
            else OpenForm();
            out.Put(int(r));
            out.Put(g_doc ? (std::min)(FPDF_GetPageCount(g_doc), kMaxPages) : 0);
            Sizes(out, g_doc, 0, INT_MAX, 8);
            break;
        }
        case Op::Sizes:
        case Op::PrintSizes: {
            int first = in.Get<int>(), count = in.Get<int>();
            Sizes(out, op == Op::Sizes ? g_doc : g_printDoc, first, count, in.Get<double>());
            break;
        }
        case Op::Render: Render(in, out, false); break;
        case Op::PrintRender: Render(in, out, true); break;
        case Op::Text: Text(in, out); break;
        case Op::Links: Links(in, out); break;
        case Op::Outline: Outline(out); break;
        case Op::Place: {
            int page = in.Get<int>();
            float x = in.Get<float>(), y = in.Get<float>();
            FPDF_PAGE p = Page(page);
            Glyph g = p ? ToBox(p, x, y, x, y) : Glyph{};
            out.Put(g.l);
            out.Put(g.t);
            break;
        }
        // Prints from a second copy of the document: annotations are flattened into it, and the user is free
        // to open something else meanwhile.
        case Op::PrintOpen:
            ClosePrint();
            g_printFile = g_file;
            if (g_doc) g_printDoc = g_printFile->Load(g_password);
            out.Put(int(g_printDoc != nullptr));
            break;
        case Op::PrintClose: ClosePrint(); break;
        default: break;
    }
}
