#include "engine.h"
#include <emmintrin.h>
#include <algorithm>
#include <cmath>
#include <list>
#include <thread>
#include "fpdf_annot.h"
#include "fpdf_doc.h"
#include "fpdf_edit.h"
#include "fpdf_flatten.h"
#include "fpdf_formfill.h"
#include "fpdf_progressive.h"
#include "fpdf_text.h"
#include "fpdfview.h"
#include "links.h"
#include "print.h"

static const size_t kBitmapBudget = 256u << 20;
static const size_t kMaxTextLayers = 64;
static const size_t kMaxOpenPages = 8;
// Far more than real documents have. Without limits a small file can fill the memory.
static const size_t kMaxLinks = 5000;             // on a page
static const size_t kMaxLinkText = 1u << 20;      // characters in all addresses of a page
static const size_t kMaxOutlineItems = 20000;
static const size_t kMaxOutlineText = 4u << 20;   // characters in all titles and addresses, as they are in the file
static const size_t kMaxTitle = 500;              // characters kept of each
static const double kMaxOutlineMs = 5000;
static const int kDarkGain = 209;  // black becomes light gray, not glaring white
static const int kMaxOcrThreads = 3;  // for whole documents; leaves room for everything else
static const double kProgressMs = 150;  // how often a slow page is shown while it is drawn
static const LONGLONG kLoadToMemory = 32 << 20;  // smaller files are read whole, leaving them unlocked

using Key = std::pair<int, bool>;  // page, detail

static bool Covers(const RECT& outer, const RECT& in) {
    return outer.left <= in.left && outer.top <= in.top && outer.right >= in.right && outer.bottom >= in.bottom;
}

static double NowMs() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return c.QuadPart * 1000.0 / f.QuadPart;
}

void AppendText(std::wstring& out, const TextLayer& layer, int from, int to) {
    to = (std::min)(to, int(layer.glyphs.size()));
    for (int i = (std::max)(from, 0); i < to; i++) {
        char32_t c = layer.glyphs[i].ch;
        if (c == 0) continue;
        if (c == 2 || c == 0xFFFE) c = L'-';  // PDFium's marker for a hyphen at a line end
        if (c > 0xFFFF) {
            c -= 0x10000;
            out += wchar_t(0xD800 + (c >> 10));
            out += wchar_t(0xDC00 + (c & 0x3FF));
        } else {
            out += wchar_t(c);
        }
    }
}

// Appends a character in the form used for comparing: lower case, no accents, ligatures taken apart.
// Worker thread only.
static void FoldChar(char32_t c, std::wstring& out) {
    if (c < 128) { out += wchar_t(c >= 'A' && c <= 'Z' ? c + 32 : c); return; }
    if (c > 0xFFFF) {
        c -= 0x10000;
        out += wchar_t(0xD800 + (c >> 10));
        out += wchar_t(0xDC00 + (c & 0x3FF));
        return;
    }
    static std::map<char32_t, std::wstring> known;
    auto it = known.find(c);
    if (it == known.end()) {
        wchar_t in = wchar_t(c), buf[32];
        int n = NormalizeString(NormalizationKD, &in, 1, buf, _countof(buf));
        std::wstring f = n > 0 ? std::wstring(buf, n) : std::wstring(1, in);
        f.erase(std::remove_if(f.begin(), f.end(), [](wchar_t x) { return (x >= 0x300 && x < 0x370) || x == 0xAD; }), f.end());
        CharLowerBuffW(f.data(), DWORD(f.size()));
        it = known.emplace(c, f).first;
    }
    out += it->second;
}

static bool IsBlank(char32_t c) { return c <= 32 || c == 0xA0 || (c >= 0x2000 && c <= 0x200A) || c == 0x3000; }

// Folds a page. Any run of blanks and line breaks becomes one space, and words hyphenated at a line end
// are joined. index (optional) receives the glyph each character came from.
static std::wstring Fold(const std::vector<Glyph>& glyphs, std::vector<int>* index) {
    std::wstring out;
    bool joining = false;
    for (size_t i = 0; i < glyphs.size(); i++) {
        char32_t c = glyphs[i].ch;
        if (c == 0) continue;
        if (c == 2 || c == 0xFFFE) { joining = true; continue; }
        if (IsBlank(c)) {
            if (!joining && !out.empty() && out.back() != L' ') out += L' ';
        } else {
            joining = false;
            FoldChar(c, out);
        }
        if (index) index->resize(out.size(), int(i));
    }
    return out;
}

struct Engine::Impl {
    HWND hwnd = nullptr;
    std::mutex m;
    std::condition_variable cv;
    std::atomic<unsigned> epoch{0};  // bumped whenever the UI changes its mind

    // --- shared, guarded by m ---
    bool openPending = false;
    std::wstring path;
    std::string password;
    std::string openedPassword;  // of the document that is open now
    unsigned docId = 0;
    std::vector<Want> wants;
    std::vector<int> textWants;
    int current = 0;
    std::vector<PageSize> sizes;
    std::map<Key, std::shared_ptr<PageBitmap>> bitmaps;
    std::map<int, std::shared_ptr<TextLayer>> texts;
    struct OcrTask { int page; std::wstring language; int rotation; bool all; };
    std::vector<OcrTask> ocrQueue;  // single pages before those of a whole document
    int ocrRunning = 0;
    int ocrDone = 0, ocrTotal = 0;  // of a whole document; total 0: not running
    unsigned ocrBatch = 0;
    std::map<int, std::shared_ptr<std::vector<Link>>> links;
    bool outlineWanted = false;
    std::vector<OutlineItem> outline;
    std::unique_ptr<Target> gotoTarget;
    bool copying = false;
    TextPos copyFrom, copyTo;
    int copyPage = 0;
    std::wstring copyText;
    std::wstring query;
    unsigned searchId = 0;
    int searchStart = 0, searched = 0;  // pages done, counted from searchStart and wrapping around
    int matchCount = 0;
    std::map<int, std::vector<Match>> matches;                  // by page
    std::map<int, std::shared_ptr<std::wstring>> folded;        // page texts, so refining a search is instant
    std::atomic<bool> foundPosted{false};
    std::unique_ptr<PrintJob> newPrint;
    bool printing = false;
    std::atomic<bool> printCancel{false};

    // --- worker thread only ---
    FPDF_DOCUMENT doc = nullptr;
    FPDF_FORMHANDLE form = nullptr;  // only used to draw filled-in form fields
    FPDF_FORMFILLINFO formInfo{};
    std::shared_ptr<std::vector<unsigned char>> memory;  // shared with a print job
    HANDLE file = INVALID_HANDLE_VALUE;
    FPDF_FILEACCESS access{};
    int sizesKnown = 0;
    std::list<std::pair<int, FPDF_PAGE>> pages;  // most recently used first

    enum Kind { GOTO, OUTLINE, PRINTSTART, PRINT, RENDER, TEXT, OCR, SEARCH, COPY, SIZES, OPEN };
    struct Task { Kind kind; Want want; int page; };

    void Post(UINT msg, WPARAM w = 0, LPARAM l = 0) { PostMessageW(hwnd, msg, w, l); }

    bool Satisfied(const Want& w) {
        auto it = bitmaps.find({w.page, w.detail});
        return it != bitmaps.end() && !it->second->partial && it->second->w == w.w && it->second->h == w.h &&
               it->second->rotation == w.rotation && it->second->dark == w.dark && Covers(it->second->area, w.need);
    }

    bool Searching() const { return !query.empty() && searched < int(sizes.size()); }

    // Called with m held.
    bool Pick(Task& t) {
        if (newPrint) { t.kind = PRINTSTART; return true; }  // before the document can change
        if (openPending) { t.kind = OPEN; return true; }
        if (!doc) { t.kind = PRINT; return printing; }
        if (gotoTarget) { t.kind = GOTO; return true; }
        for (auto& w : wants)
            if (!w.prefetch && !Satisfied(w)) { t.kind = RENDER; t.want = w; return true; }
        for (int p : textWants)
            if (!texts.count(p) || !links.count(p)) { t.kind = TEXT; t.page = p; return true; }
        if (printing) { t.kind = PRINT; return true; }
        if (outlineWanted) { t.kind = OUTLINE; return true; }
        if (!ocrQueue.empty() && !ocrQueue.front().all) { t.kind = OCR; return true; }
        if (Searching()) { t.kind = SEARCH; return true; }
        if (copying) { t.kind = COPY; return true; }
        for (auto& w : wants)
            if (w.prefetch && !Satisfied(w)) { t.kind = RENDER; t.want = w; return true; }
        if (sizesKnown < int(sizes.size())) { t.kind = SIZES; return true; }
        if (!ocrQueue.empty() && ocrRunning < kMaxOcrThreads) { t.kind = OCR; return true; }
        return false;
    }

    void Run() {
        wchar_t exe[MAX_PATH * 4];
        GetModuleFileNameW(nullptr, exe, _countof(exe));
        std::wstring dll(exe);
        dll = dll.substr(0, dll.find_last_of(L'\\') + 1) + L"pdfium.dll";
        if (!LoadLibraryExW(dll.c_str(), nullptr, 0)) {
            Post(WM_ENG_OPENED, OPEN_NOENGINE);
            return;
        }
        FPDF_LIBRARY_CONFIG cfg{};
        cfg.version = 2;
        FPDF_InitLibraryWithConfig(&cfg);
        for (;;) {
            Task t{};
            {
                std::unique_lock<std::mutex> lk(m);
                cv.wait(lk, [&] { return Pick(t); });
            }
            switch (t.kind) {
                case PRINTSTART: StartPrint(); break;
                case PRINT: DoPrint(); break;
                case OPEN: DoOpen(); break;
                case RENDER: DoRender(t.want); break;
                case TEXT: DoText(t.page); break;
                case OCR: DoOcr(); break;
                case GOTO: DoGoTo(); break;
                case OUTLINE: DoOutline(); break;
                case SEARCH: DoSearch(); break;
                case COPY: DoCopy(); break;
                case SIZES: DoSizes(50); break;
            }
        }
    }

    // ---- document ----

    static int ReadBlock(void* param, unsigned long pos, unsigned char* buf, unsigned long size) {
        OVERLAPPED o{};
        o.Offset = pos;
        DWORD got = 0;
        return ReadFile(HANDLE(param), buf, size, &got, &o) && got == size;
    }

    void ClosePage(FPDF_PAGE p) {
        if (form) FORM_OnBeforeClosePage(p, form);
        FPDF_ClosePage(p);
    }

    // PDFium requires these callbacks to exist, but nothing here is interactive.
    void OpenForm() {
        if (FPDF_GetFormType(doc) == FORMTYPE_NONE) return;
        formInfo = {};
        formInfo.version = 1;
        formInfo.FFI_Invalidate = [](FPDF_FORMFILLINFO*, FPDF_PAGE, double, double, double, double) {};
        formInfo.FFI_SetCursor = [](FPDF_FORMFILLINFO*, int) {};
        formInfo.FFI_SetTimer = [](FPDF_FORMFILLINFO*, int, TimerCallback) { return 0; };
        formInfo.FFI_KillTimer = [](FPDF_FORMFILLINFO*, int) {};
        formInfo.FFI_GetLocalTime = [](FPDF_FORMFILLINFO*) { return FPDF_SYSTEMTIME{}; };
        formInfo.FFI_GetPage = [](FPDF_FORMFILLINFO*, FPDF_DOCUMENT, int) -> FPDF_PAGE { return nullptr; };
        formInfo.FFI_GetCurrentPage = [](FPDF_FORMFILLINFO*, FPDF_DOCUMENT) -> FPDF_PAGE { return nullptr; };
        formInfo.FFI_GetRotation = [](FPDF_FORMFILLINFO*, FPDF_PAGE) { return 0; };
        formInfo.FFI_ExecuteNamedAction = [](FPDF_FORMFILLINFO*, FPDF_BYTESTRING) {};
        form = FPDFDOC_InitFormFillEnvironment(doc, &formInfo);
        if (form) FPDF_SetFormFieldHighlightAlpha(form, 0);
    }

    void CloseDoc() {
        for (auto& p : pages) ClosePage(p.second);
        pages.clear();
        if (form) FPDFDOC_ExitFormFillEnvironment(form);
        form = nullptr;
        if (doc) FPDF_CloseDocument(doc);
        doc = nullptr;
        memory.reset();
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        file = INVALID_HANDLE_VALUE;
    }

    OpenResult Load(const std::wstring& p, const std::string& pw) {
        file = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
        LARGE_INTEGER size{};
        if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size)) return OPEN_NOTFOUND;
        if (size.QuadPart == 0 || size.QuadPart > MAXDWORD) return OPEN_BAD;
        const char* pass = pw.empty() ? nullptr : pw.c_str();
        if (size.QuadPart <= kLoadToMemory) {
            memory = std::make_shared<std::vector<unsigned char>>(size_t(size.QuadPart));
            if (!ReadBlock(file, 0, memory->data(), DWORD(size.QuadPart))) return OPEN_NOTFOUND;
            CloseHandle(file);
            file = INVALID_HANDLE_VALUE;
            doc = FPDF_LoadMemDocument64(memory->data(), memory->size(), pass);
        } else {
            access.m_FileLen = DWORD(size.QuadPart);
            access.m_GetBlock = ReadBlock;
            access.m_Param = file;
            doc = FPDF_LoadCustomDocument(&access, pass);
        }
        if (!doc) return FPDF_GetLastError() == FPDF_ERR_PASSWORD ? OPEN_PASSWORD : OPEN_BAD;
        return FPDF_GetPageCount(doc) > 0 ? OPEN_OK : OPEN_BAD;
    }

    PageSize ReadSize(int i, PageSize fallback) {
        FS_SIZEF s{};
        if (!FPDF_GetPageSizeByIndexF(doc, i, &s) || !(s.width > 0) || !(s.height > 0)) return fallback;
        return {(std::max)(s.width, 1.f), (std::max)(s.height, 1.f)};
    }

    void DoOpen() {
        std::wstring p;
        std::string pw;
        {
            std::lock_guard<std::mutex> lk(m);
            p = path;
            pw = password;
            openedPassword = pw;
            openPending = false;
        }
        CloseDoc();
        OpenResult r = Load(p, pw);
        if (r != OPEN_OK) CloseDoc();
        else OpenForm();
        {
            std::lock_guard<std::mutex> lk(m);
            sizes.clear();
            sizesKnown = 0;
            // Assume all pages look like the first; DoSizes corrects that, so long documents open at once.
            if (doc) sizes.assign(FPDF_GetPageCount(doc), ReadSize(0, {612, 792}));
        }
        if (doc) DoSizes(8, false);
        Post(WM_ENG_OPENED, r);
    }

    void DoSizes(double budgetMs, bool notify = true) {
        double end = NowMs() + budgetMs;
        unsigned e = epoch;
        std::vector<PageSize> found;
        int first = sizesKnown, n;
        PageSize assumed;
        {
            std::lock_guard<std::mutex> lk(m);
            n = int(sizes.size());
            assumed = sizes[0];
        }
        while (first + int(found.size()) < n) {
            found.push_back(ReadSize(first + int(found.size()), assumed));
            if (NowMs() > end || (notify && epoch != e)) break;
        }
        bool changed = false;
        std::lock_guard<std::mutex> lk(m);
        for (auto& s : found) {
            PageSize& old = sizes[sizesKnown++];
            if (old.w != s.w || old.h != s.h) { old = s; changed = true; }
        }
        if (changed && notify) Post(WM_ENG_SIZES);
    }

    FPDF_PAGE Page(int i) {
        for (auto it = pages.begin(); it != pages.end(); ++it)
            if (it->first == i) {
                pages.splice(pages.begin(), pages, it);
                return pages.front().second;
            }
        FPDF_PAGE p = FPDF_LoadPage(doc, i);
        if (!p) return nullptr;
        if (form) FORM_OnAfterLoadPage(p, form);
        pages.emplace_front(i, p);
        if (pages.size() > kMaxOpenPages) {
            ClosePage(pages.back().second);
            pages.pop_back();
        }
        return p;
    }

    // ---- rendering ----

    struct Pause : IFSDK_PAUSE {
        Impl* impl;
        unsigned seen;
        double until;
    };

    static FPDF_BOOL NeedPause(IFSDK_PAUSE* p) {
        auto* s = static_cast<Pause*>(p);
        return s->impl->epoch != s->seen || NowMs() > s->until;
    }

    bool StillWanted(const Want& t) {
        std::lock_guard<std::mutex> lk(m);
        if (openPending) return false;
        for (auto& w : wants)
            if (w.page == t.page && w.detail == t.detail && w.w == t.w && w.h == t.h && w.rotation == t.rotation &&
                w.dark == t.dark && Covers(t.area, w.need)) return true;
        return false;
    }

    // An older, complete picture at another zoom is better than half a page, so never replace one.
    void ShowPartial(const Want& t, const std::shared_ptr<PageBitmap>& bmp) {
        {
            std::lock_guard<std::mutex> lk(m);
            if (openPending || t.detail || t.prefetch || t.dark) return;  // colors are turned dark last
            auto& slot = bitmaps[{t.page, false}];
            if (slot && slot != bmp && slot->rotation == t.rotation) return;
            bmp->partial = true;
            slot = bmp;
        }
        Post(WM_ENG_RENDERED, t.page);
    }

    // Turns light colors dark and the other way round, keeping their hue. Pictures stay as they are,
    // unless they make up most of the page: then it is a scan.
    void Darken(const Want& t, FPDF_PAGE page, unsigned char* bits, int w, int h) {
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
            covered += double(c.right - c.left) * (c.bottom - c.top);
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

    void DoRender(const Want& t) {
        auto bmp = std::make_shared<PageBitmap>();
        bmp->w = t.w;
        bmp->h = t.h;
        bmp->area = t.area;
        bmp->rotation = t.rotation;
        bmp->dark = t.dark;
        int w = t.area.right - t.area.left, h = t.area.bottom - t.area.top;
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
        bmp->hbm = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bmp->bits, nullptr, 0);
        if (bmp->hbm) {
            FPDF_BITMAP fb = FPDFBitmap_CreateEx(w, h, FPDFBitmap_BGRx, bmp->bits, w * 4);
            FPDFBitmap_FillRect(fb, 0, 0, w, h, 0xFFFFFFFF);
            bool done = true;
            if (FPDF_PAGE page = Page(t.page)) {
                Pause pause{};
                pause.version = 1;
                pause.NeedToPauseNow = NeedPause;
                pause.impl = this;
                pause.seen = epoch;
                pause.until = NowMs() + kProgressMs;
                int s = FPDF_RenderPageBitmap_Start(fb, page, -t.area.left, -t.area.top, t.w, t.h, t.rotation, FPDF_ANNOT, &pause);
                while (s == FPDF_RENDER_TOBECONTINUED) {
                    pause.seen = epoch;
                    if (!StillWanted(t)) { done = false; break; }
                    if (NowMs() > pause.until) {
                        ShowPartial(t, bmp);
                        pause.until = NowMs() + kProgressMs;
                    }
                    s = FPDF_RenderPage_Continue(page, &pause);
                }
                FPDF_RenderPage_Close(page);
                if (done && form) FPDF_FFLDraw(form, fb, page, -t.area.left, -t.area.top, t.w, t.h, t.rotation, FPDF_ANNOT);
                if (done && t.dark) Darken(t, page, static_cast<unsigned char*>(bmp->bits), w, h);
            }
            FPDFBitmap_Destroy(fb);
            if (!done) {
                std::lock_guard<std::mutex> lk(m);
                auto it = bitmaps.find({t.page, t.detail});
                if (it != bitmaps.end() && it->second == bmp) bitmaps.erase(it);
                return;
            }
        }
        // A failed bitmap is stored too, so it is not retried forever.
        {
            std::lock_guard<std::mutex> lk(m);
            if (openPending) return;
            bmp->partial = false;
            bitmaps[{t.page, t.detail}] = bmp;
            Evict();
        }
        Post(WM_ENG_RENDERED, t.page);
    }

    // Called with m held. Drops the bitmaps farthest from the current page that nobody asked for.
    void Evict() {
        size_t total = 0;
        for (auto& b : bitmaps) total += b.second->Bytes();
        while (total > kBitmapBudget) {
            auto victim = bitmaps.end();
            for (auto it = bitmaps.begin(); it != bitmaps.end(); ++it) {
                bool wanted = false;
                for (auto& w : wants) wanted |= w.page == it->first.first && w.detail == it->first.second;
                if (wanted) continue;
                if (victim == bitmaps.end() || abs(it->first.first - current) > abs(victim->first.first - current)) victim = it;
            }
            if (victim == bitmaps.end()) return;
            total -= victim->second->Bytes();
            bitmaps.erase(victim);
        }
    }

    // ---- text ----

    // keep: leave the page open for rendering. Passes over the whole document don't, as that would
    // push out the pages being looked at.
    std::shared_ptr<TextLayer> ExtractText(int i, bool keep) {
        auto layer = std::make_shared<TextLayer>();
        bool open = keep || std::any_of(pages.begin(), pages.end(), [&](auto& p) { return p.first == i; });
        FPDF_PAGE page = open ? Page(i) : FPDF_LoadPage(doc, i);
        if (!page) return layer;
        if (FPDF_TEXTPAGE tp = FPDFText_LoadPage(page)) {
            ReadGlyphs(page, tp, *layer);
            FPDFText_ClosePage(tp);
        }
        if (!open) FPDF_ClosePage(page);
        return layer;
    }

    static void ReadGlyphs(FPDF_PAGE page, FPDF_TEXTPAGE tp, TextLayer& layer) {

        // PDFium converts coordinates to whole pixels only, so derive the exact transform at 64x scale.
        const double S = 64, U = 1000;
        int W = int(FPDF_GetPageWidthF(page) * S), H = int(FPDF_GetPageHeightF(page) * S);
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        FPDF_PageToDevice(page, 0, 0, W, H, 0, 0, 0, &x0, &y0);
        FPDF_PageToDevice(page, 0, 0, W, H, 0, U, 0, &x1, &y1);
        FPDF_PageToDevice(page, 0, 0, W, H, 0, 0, U, &x2, &y2);
        double a = (x1 - x0) / U / S, b = (y1 - y0) / U / S, c = (x2 - x0) / U / S, e = (y2 - y0) / U / S;

        int n = (std::max)(0, FPDFText_CountChars(tp));
        layer.glyphs.reserve(n);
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
            layer.glyphs.push_back(g);
        }
    }

    // ---- links and contents ----

    Target ReadDest(FPDF_DEST dest) {
        Target t;
        if (!dest) return t;
        t.page = FPDFDest_GetDestPageIndex(doc, dest);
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

    // Only places in this document and web addresses; PDFs can also ask to start programs or open files.
    // budget: characters that may still be read.
    void ReadAction(FPDF_ACTION action, Target& to, std::wstring& url, size_t& budget) {
        unsigned long type = action ? FPDFAction_GetType(action) : 0;
        if (type == PDFACTION_GOTO) to = ReadDest(FPDFAction_GetDest(doc, action));
        if (type == PDFACTION_URI) {
            size_t n = FPDFAction_GetURIPath(doc, action, nullptr, 0);
            if (!n || n > kMaxUrl || n > budget) return;
            budget -= n;
            std::string s(n, '\0');
            FPDFAction_GetURIPath(doc, action, s.data(), (unsigned long)s.size());
            s.resize(strlen(s.c_str()));
            url.resize(s.size());
            url.resize(MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), url.data(), int(url.size())));
        }
    }

    // The box of a page rectangle as displayed, in points.
    static Glyph ToBox(FPDF_PAGE page, double l, double t, double r, double b) {
        const double S = 64;
        int W = int(FPDF_GetPageWidthF(page) * S), H = int(FPDF_GetPageHeightF(page) * S), x0, y0, x1, y1;
        FPDF_PageToDevice(page, 0, 0, W, H, 0, l, t, &x0, &y0);
        FPDF_PageToDevice(page, 0, 0, W, H, 0, r, b, &x1, &y1);
        return {0, float((std::min)(x0, x1) / S), float((std::min)(y0, y1) / S), float((std::max)(x0, x1) / S), float((std::max)(y0, y1) / S)};
    }

    std::shared_ptr<std::vector<Link>> ReadLinks(int index) {
        auto out = std::make_shared<std::vector<Link>>();
        FPDF_PAGE page = Page(index);
        if (!page) return out;
        int pos = 0;
        size_t budget = kMaxLinkText;
        FPDF_LINK link;
        while (out->size() < kMaxLinks && FPDFLink_Enumerate(page, &pos, &link)) {
            Link k;
            FS_RECTF r{};
            if (!FPDFLink_GetAnnotRect(link, &r)) continue;
            k.to = ReadDest(FPDFLink_GetDest(doc, link));
            if (k.to.page < 0) ReadAction(FPDFLink_GetAction(link), k.to, k.url, budget);
            k.box = ToBox(page, r.left, r.top, r.right, r.bottom);
            if (k.to.page >= 0 || !k.url.empty()) out->push_back(k);
        }
        // Addresses that are merely written in the text.
        if (FPDF_TEXTPAGE tp = FPDFText_LoadPage(page)) {
            if (FPDF_PAGELINK web = FPDFLink_LoadWebLinks(tp)) {
                int n = FPDFLink_CountWebLinks(web);
                for (int i = 0; i < n && out->size() < kMaxLinks; i++) {
                    Link k;
                    int len = FPDFLink_GetURL(web, i, nullptr, 0);
                    if (len <= 1 || size_t(len) > kMaxUrl) continue;
                    k.url.resize(len);
                    FPDFLink_GetURL(web, i, reinterpret_cast<unsigned short*>(k.url.data()), len);
                    k.url.resize(wcslen(k.url.c_str()));
                    for (int j = 0, m2 = FPDFLink_CountRects(web, i); j < m2 && out->size() < kMaxLinks && budget >= k.url.size(); j++) {
                        double l, t, r, b;
                        if (!FPDFLink_GetRect(web, i, j, &l, &t, &r, &b)) continue;
                        k.box = ToBox(page, l, t, r, b);
                        budget -= k.url.size();
                        out->push_back(k);
                    }
                }
                FPDFLink_CloseWebLinks(web);
            }
            FPDFText_ClosePage(tp);
        }
        return out;
    }

    void DoOutline() {
        std::vector<OutlineItem> items;
        // Limits, as a damaged file can link its entries in a circle.
        size_t budget = kMaxOutlineText;
        bool full = false;
        double end = NowMs() + kMaxOutlineMs;
        auto stop = [&] {
            if (full || items.size() >= kMaxOutlineItems || NowMs() > end) return true;
            std::lock_guard<std::mutex> lk(m);
            return openPending;
        };
        auto walk = [&](auto& self, FPDF_BOOKMARK parent, int level) -> void {
            for (auto b = FPDFBookmark_GetFirstChild(doc, parent); b && !stop(); b = FPDFBookmark_GetNextSibling(doc, b)) {
                OutlineItem it;
                it.level = level;
                it.title.resize(FPDFBookmark_GetTitle(b, nullptr, 0) / 2);
                if (it.title.size() > budget) { full = true; return; }
                budget -= it.title.size();
                if (!it.title.empty()) FPDFBookmark_GetTitle(b, it.title.data(), (unsigned long)(it.title.size() * 2));
                it.title = std::wstring(it.title.c_str(), wcsnlen(it.title.c_str(), kMaxTitle));
                it.to = ReadDest(FPDFBookmark_GetDest(doc, b));
                if (it.to.page < 0) ReadAction(FPDFBookmark_GetAction(b), it.to, it.url, budget);
                items.push_back(std::move(it));
                if (level < 30) self(self, b, level + 1);
            }
        };
        walk(walk, nullptr, 0);
        {
            std::lock_guard<std::mutex> lk(m);
            outlineWanted = false;
            if (openPending) return;
            outline = std::move(items);
        }
        Post(WM_ENG_OUTLINE);
    }

    void DoGoTo() {
        Target t;
        {
            std::lock_guard<std::mutex> lk(m);
            t = *gotoTarget;
            gotoTarget.reset();
            if (t.page < 0 || t.page >= int(sizes.size())) return;
        }
        int x = 0, y = 0;
        FPDF_PAGE page = t.hasPos ? Page(t.page) : nullptr;
        if (page) {
            Glyph g = ToBox(page, t.x, t.y, t.x, t.y);
            x = (std::max)(0, int(g.l));
            y = (std::max)(0, (std::min)(int(g.t), int(FPDF_GetPageHeightF(page))));
        }
        Post(WM_ENG_GOTO, t.page, LPARAM(x) << 32 | LPARAM(y));
    }

    void DoText(int page) {
        auto layer = ExtractText(page, true);
        auto found = ReadLinks(page);
        {
            std::lock_guard<std::mutex> lk(m);
            if (openPending) return;
            for (auto it = links.begin(); it != links.end() && links.size() >= kMaxTextLayers;)
                it = std::find(textWants.begin(), textWants.end(), it->first) != textWants.end() ? std::next(it) : links.erase(it);
            for (auto it = texts.begin(); it != texts.end() && texts.size() >= kMaxTextLayers;) {
                bool keep = it->second->ocr || std::find(textWants.begin(), textWants.end(), it->first) != textWants.end();
                it = keep ? std::next(it) : texts.erase(it);
            }
            auto& slot = texts[page];
            if (!slot || !slot->ocr) slot = layer;
            links[page] = found;
        }
        Post(WM_ENG_TEXT, page);
    }

    // Searches for a few milliseconds per call, so rendering can cut in at any time.
    void DoSearch() {
        double end = NowMs() + 8;
        do {
            std::wstring q;
            unsigned id;
            int page;
            std::shared_ptr<TextLayer> layer;
            std::shared_ptr<std::wstring> text;
            {
                std::lock_guard<std::mutex> lk(m);
                if (openPending || !Searching()) return;
                q = query;
                id = searchId;
                page = (searchStart + searched) % int(sizes.size());
                auto t = texts.find(page);
                if (t != texts.end()) layer = t->second;
                auto f = folded.find(page);
                if (f != folded.end()) text = f->second;
            }
            if (!text) {
                if (!layer) layer = ExtractText(page, false);
                text = std::make_shared<std::wstring>(Fold(layer->glyphs, nullptr));
            }
            std::vector<Glyph> typed;
            for (wchar_t c : q) typed.push_back({c});
            std::wstring needle = Fold(typed, nullptr);
            std::vector<Match> found;
            if (!needle.empty() && text->find(needle) != std::wstring::npos) {
                if (!layer) layer = ExtractText(page, false);
                std::vector<int> index;
                std::wstring t = Fold(layer->glyphs, &index);
                for (size_t at = t.find(needle); at != std::wstring::npos; at = t.find(needle, at + needle.size()))
                    found.push_back(MakeMatch(page, index[at], index[at + needle.size() - 1] + 1, *layer));
            }
            std::lock_guard<std::mutex> lk(m);
            if (openPending || searchId != id) return;
            folded[page] = text;
            matchCount += int(found.size());
            bool news = !found.empty();
            if (news) matches[page] = std::move(found);
            searched++;
            if ((news || !Searching()) && !foundPosted.exchange(true)) Post(WM_ENG_FOUND);
        } while (NowMs() < end);
    }

    static Match MakeMatch(int page, int from, int to, const TextLayer& layer) {
        Match r{page, from, to};
        for (int i = from; i < to; i++) {
            const Glyph& g = layer.glyphs[i];
            if (!g.HasBox()) continue;
            if (!r.box.HasBox()) { r.box = g; continue; }
            if (g.t >= r.box.b || g.b <= r.box.t) break;  // continues on the next line
            r.box.l = (std::min)(r.box.l, g.l);
            r.box.t = (std::min)(r.box.t, g.t);
            r.box.r = (std::max)(r.box.r, g.r);
            r.box.b = (std::max)(r.box.b, g.b);
        }
        return r;
    }

    // Called with m held.
    void ResetSearch() {
        searchId++;
        searched = matchCount = 0;
        matches.clear();
    }

    // Handles one page per call, so rendering can cut in while a whole book is being copied.
    void DoCopy() {
        TextPos from, to;
        int page;
        std::shared_ptr<TextLayer> layer;
        {
            std::lock_guard<std::mutex> lk(m);
            from = copyFrom;
            to = copyTo;
            page = copyPage;
            auto it = texts.find(page);
            if (it != texts.end()) layer = it->second;
        }
        if (!layer) layer = ExtractText(page, false);
        std::wstring s;
        if (page > from.page) s = L"\r\n";
        AppendText(s, *layer, page == from.page ? from.index : 0, page == to.page ? to.index : INT_MAX);

        std::lock_guard<std::mutex> lk(m);
        // The user may have copied something else, or opened another file, in the meantime.
        if (!copying || copyPage != page || !(copyFrom == from) || !(copyTo == to)) return;
        copyText += s;
        if (++copyPage > to.page) {
            copying = false;
            Post(WM_ENG_COPIED, 0, LPARAM(new std::wstring(std::move(copyText))));
            copyText.clear();
        }
    }

    // ---- printing ----

    // Prints from a second copy of the document: annotations are flattened into it, and the user is free
    // to open something else meanwhile.
    struct Printing {
        PrintJob job;
        std::shared_ptr<std::vector<unsigned char>> memory;
        HANDLE file = INVALID_HANDLE_VALUE;
        FPDF_FILEACCESS access{};
        FPDF_DOCUMENT doc = nullptr;
        std::vector<int> sides;  // which group of pages goes on each side; -1: blank
        size_t next = 0;

        ~Printing() {
            if (doc) FPDF_CloseDocument(doc);
            if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
            if (job.dc) DeleteDC(job.dc);
        }
    };
    std::unique_ptr<Printing> print;

    void StartPrint() {
        print = std::make_unique<Printing>();
        std::string pw;
        {
            std::lock_guard<std::mutex> lk(m);
            print->job = std::move(*newPrint);
            newPrint.reset();
            printing = true;
            pw = openedPassword;
        }
        const char* pass = pw.empty() ? nullptr : pw.c_str();
        if (memory) {
            print->memory = memory;
            print->doc = FPDF_LoadMemDocument64(memory->data(), memory->size(), pass);
        } else if (doc && DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), &print->file, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            print->access = access;
            print->access.m_Param = print->file;
            print->doc = FPDF_LoadCustomDocument(&print->access, pass);
        }
        if (!print->doc) { EndPrint(PRINT_FAILED); return; }

        PrintJob& j = print->job;
        int n = int((j.pages.size() + j.perSheet - 1) / j.perSheet);
        DEVMODEW* dm = j.Mode();
        bool duplex = (dm->dmFields & DM_DUPLEX) && dm->dmDuplex > DMDUP_SIMPLEX;
        if (j.collate || duplex) {
            for (int c = 0; c < j.copies; c++) {
                if (c && duplex && n % 2) print->sides.push_back(-1);  // start each copy on a new sheet
                for (int i = 0; i < n; i++) print->sides.push_back(i);
            }
        } else {
            for (int i = 0; i < n; i++) print->sides.insert(print->sides.end(), j.copies, i);
        }
        PostPrint(PRINT_PROGRESS);
    }

    void PostPrint(PrintState s) { Post(WM_ENG_PRINT, s, LPARAM(print->next) << 32 | LPARAM(print->sides.size())); }

    void EndPrint(PrintState s) {
        if (s == PRINT_DONE) {
            if (EndDoc(print->job.dc) <= 0) s = PRINT_FAILED;
        } else {
            AbortDoc(print->job.dc);
        }
        PostPrint(s);
        print.reset();
        std::lock_guard<std::mutex> lk(m);
        printing = false;
    }

    // Prints one side per call, so the window stays usable.
    void DoPrint() {
        if (printCancel) { EndPrint(PRINT_CANCELLED); return; }
        if (print->next == print->sides.size()) { EndPrint(PRINT_DONE); return; }
        PrintJob& j = print->job;
        HDC dc = j.dc;
        int group = print->sides[print->next];
        bool ok;
        if (group < 0) {
            ok = StartPage(dc) > 0 && EndPage(dc) > 0;
        } else {
            size_t first = size_t(group) * j.perSheet, last = (std::min)(j.pages.size(), first + j.perSheet);
            auto sizeOf = [&](int page) {
                FS_SIZEF s{};
                if (!FPDF_GetPageSizeByIndexF(print->doc, page, &s) || !(s.width > 0) || !(s.height > 0)) s = {612, 792};
                return PageSize{s.width, s.height};
            };
            // All measures in points, except where a name says px.
            auto area = [&](int px, int dpi) { return GetDeviceCaps(dc, px) * 72.0 / GetDeviceCaps(dc, dpi); };
            DEVMODEW* dm = j.Mode();
            bool now = (dm->dmFields & DM_ORIENTATION) && dm->dmOrientation == DMORIENT_LANDSCAPE;
            SheetPlan plan = PlanSheet(j.perSheet, j.orientation, sizeOf(j.pages[first]), now, area(HORZRES, LOGPIXELSX), area(VERTRES, LOGPIXELSY));
            if (plan.landscape != now) {
                dm->dmFields |= DM_ORIENTATION;
                dm->dmOrientation = plan.landscape ? DMORIENT_LANDSCAPE : DMORIENT_PORTRAIT;
                ResetDCW(dc, dm);
            }
            double w = area(HORZRES, LOGPIXELSX), h = area(VERTRES, LOGPIXELSY);
            double kx = GetDeviceCaps(dc, LOGPIXELSX) / 72.0, ky = GetDeviceCaps(dc, LOGPIXELSY) / 72.0;
            double gap = j.perSheet > 1 ? 9 : 0;
            double cw = (w - gap * (plan.cols - 1)) / plan.cols, ch = (h - gap * (plan.rows - 1)) / plan.rows;

            ok = StartPage(dc) > 0;
            for (size_t i = first; ok && i < last; i++) {
                PageSize s = sizeOf(j.pages[i]);
                int col = int(i - first) % plan.cols, row = int(i - first) / plan.cols;
                double scale = (std::min)(cw / s.w, ch / s.h);
                double x = col * (cw + gap) + (cw - s.w * scale) / 2, y = row * (ch + gap) + (ch - s.h * scale) / 2;
                if (j.actualSize && (scale > 1 || j.perSheet == 1)) {
                    scale = 1;
                    x = col * (cw + gap) + (cw - s.w) / 2;
                    y = row * (ch + gap) + (ch - s.h) / 2;
                    if (j.perSheet == 1) {  // centered on the paper itself, not on its printable part
                        x = (GetDeviceCaps(dc, PHYSICALWIDTH) / kx - s.w) / 2 - GetDeviceCaps(dc, PHYSICALOFFSETX) / kx;
                        y = (GetDeviceCaps(dc, PHYSICALHEIGHT) / ky - s.h) / 2 - GetDeviceCaps(dc, PHYSICALOFFSETY) / ky;
                    }
                }
                PrintPage(dc, j.pages[i], int(std::lround(x * kx)), int(std::lround(y * ky)), int(std::lround(s.w * scale * kx)),
                          int(std::lround(s.h * scale * ky)), j.gray);
            }
            ok = ok && EndPage(dc) > 0;
        }
        if (!ok) {
            EndPrint(GetLastError() == ERROR_PRINT_CANCELLED ? PRINT_CANCELLED : PRINT_FAILED);
            return;
        }
        print->next++;
        PostPrint(PRINT_PROGRESS);
    }

    void PrintPage(HDC dc, int index, int x, int y, int w, int h, bool gray) {
        FPDF_PAGE page = FPDF_LoadPage(print->doc, index);
        // Printing ignores form fields and notes unless they are made part of the page.
        if (page && FPDFPage_GetAnnotCount(page) > 0 && FPDFPage_Flatten(page, FLAT_PRINT) == FLATTEN_SUCCESS) {
            FPDF_ClosePage(page);
            page = FPDF_LoadPage(print->doc, index);
        }
        if (!page) return;
        int saved = SaveDC(dc);
        FPDF_RenderPage(dc, page, x, y, w, h, 0, FPDF_PRINTING | (gray ? FPDF_GRAYSCALE : 0));
        RestoreDC(dc, saved);
        FPDF_ClosePage(page);
    }

    // Renders here, recognizes on a thread of its own: recognition can take a second.
    void DoOcr() {
        OcrTask task;
        unsigned id, batch;
        bool known = false, hasText = false;
        {
            std::lock_guard<std::mutex> lk(m);
            if (openPending || ocrQueue.empty()) return;
            task = ocrQueue.front();
            ocrQueue.erase(ocrQueue.begin());
            id = docId;
            batch = ocrBatch;
            auto it = texts.find(task.page);
            if (it != texts.end()) { known = true; hasText = it->second->HasText(); }
        }
        if (task.all) {
            if (!known) hasText = ExtractText(task.page, false)->HasText();
            if (hasText) { CountOcr(batch); return; }
        }
        FPDF_PAGE p = Page(task.page);
        if (!p) {
            if (task.all) CountOcr(batch);
            else Post(WM_ENG_OCR, task.page, OCR_FAILED);
            return;
        }
        double pw = FPDF_GetPageWidthF(p), ph = FPDF_GetPageHeightF(p);
        if (task.rotation & 1) std::swap(pw, ph);
        double scale = (std::min)({300 / 72.0, OcrMaxDimension() / (std::max)(pw, ph), std::sqrt(40e6 / (pw * ph))});
        int w = (std::max)(1, int(pw * scale)), h = (std::max)(1, int(ph * scale));
        auto pixels = std::make_shared<std::vector<unsigned char>>(size_t(w) * h * 4);
        FPDF_BITMAP fb = FPDFBitmap_CreateEx(w, h, FPDFBitmap_BGRx, pixels->data(), w * 4);
        FPDFBitmap_FillRect(fb, 0, 0, w, h, 0xFFFFFFFF);
        FPDF_RenderPageBitmap(fb, p, 0, 0, w, h, task.rotation, FPDF_ANNOT);
        if (form) FPDF_FFLDraw(form, fb, p, 0, 0, w, h, task.rotation, FPDF_ANNOT);
        FPDFBitmap_Destroy(fb);
        {
            std::lock_guard<std::mutex> lk(m);
            ocrRunning++;
        }

        std::thread([=] {
            auto layer = std::make_shared<TextLayer>();
            layer->ocr = true;
            OcrResult r = RecognizeText(pixels->data(), w, h, task.language, *layer);
            for (auto& g : layer->glyphs)
                g = Rotated({g.ch, float(g.l / scale), float(g.t / scale), float(g.r / scale), float(g.b / scale)}, 4 - task.rotation, float(pw), float(ph));
            {
                std::lock_guard<std::mutex> lk(m);
                ocrRunning--;
                if (docId == id) {
                    if (r == OCR_OK) {
                        texts[task.page] = layer;
                        folded.erase(task.page);
                    }
                    if (!task.all) Post(WM_ENG_OCR, task.page, r);
                }
            }
            if (task.all) CountOcr(batch);
            cv.notify_one();
        }).detach();
    }

    void CountOcr(unsigned batch) {
        std::lock_guard<std::mutex> lk(m);
        if (batch != ocrBatch || !ocrTotal) return;
        int done = ++ocrDone, total = ocrTotal;
        if (done == total) ocrTotal = 0;
        Post(WM_ENG_OCRALL, done, total);
    }
};

void Engine::Start(HWND notify) {
    d = new Impl;  // lives until the process ends
    d->hwnd = notify;
    std::thread([this] { d->Run(); }).detach();
}

void Engine::Open(std::wstring path, std::string password) {
    {
        std::lock_guard<std::mutex> lk(d->m);
        d->path = std::move(path);
        d->password = std::move(password);
        d->openPending = true;
        d->docId++;
        d->wants.clear();
        d->textWants.clear();
        d->bitmaps.clear();
        d->texts.clear();
        d->ocrQueue.clear();
        d->ocrTotal = 0;
        d->ocrBatch++;
        d->links.clear();
        d->outline.clear();
        d->outlineWanted = false;
        d->gotoTarget.reset();
        d->copying = false;
        d->query.clear();
        d->folded.clear();
        d->ResetSearch();
        d->epoch++;
    }
    d->cv.notify_one();
}

void Engine::SetWants(std::vector<Want> render, std::vector<int> text, int currentPage) {
    {
        std::lock_guard<std::mutex> lk(d->m);
        d->wants = std::move(render);
        d->textWants = std::move(text);
        d->current = currentPage;
        d->epoch++;
    }
    d->cv.notify_one();
}

void Engine::Copy(TextPos from, TextPos to) {
    {
        std::lock_guard<std::mutex> lk(d->m);
        d->copyFrom = from;
        d->copyTo = to;
        d->copyPage = from.page;
        d->copyText.clear();
        d->copying = true;
    }
    d->cv.notify_one();
}

void Engine::Ocr(int page, std::wstring language, int rotation) {
    {
        std::lock_guard<std::mutex> lk(d->m);
        d->ocrQueue.insert(d->ocrQueue.begin(), {page, std::move(language), rotation, false});
    }
    d->cv.notify_one();
}

void Engine::OcrAll(std::wstring language, int rotation) {
    {
        std::lock_guard<std::mutex> lk(d->m);
        d->ocrBatch++;
        d->ocrDone = 0;
        d->ocrTotal = int(d->sizes.size());
        for (int i = 0; i < d->ocrTotal; i++) d->ocrQueue.push_back({i, language, rotation, true});
    }
    d->cv.notify_one();
}

void Engine::CancelOcr() {
    std::lock_guard<std::mutex> lk(d->m);
    d->ocrBatch++;
    d->ocrTotal = 0;
    d->ocrQueue.clear();
}

std::shared_ptr<std::vector<Link>> Engine::Links(int page) {
    std::lock_guard<std::mutex> lk(d->m);
    auto it = d->links.find(page);
    return it == d->links.end() ? nullptr : it->second;
}

void Engine::LoadOutline() {
    {
        std::lock_guard<std::mutex> lk(d->m);
        d->outlineWanted = true;
    }
    d->cv.notify_one();
}

std::vector<OutlineItem> Engine::Outline() {
    std::lock_guard<std::mutex> lk(d->m);
    return d->outline;
}

void Engine::GoTo(Target target) {
    {
        std::lock_guard<std::mutex> lk(d->m);
        d->gotoTarget = std::make_unique<Target>(target);
    }
    d->cv.notify_one();
}

std::vector<PageSize> Engine::Sizes() {
    std::lock_guard<std::mutex> lk(d->m);
    return d->sizes;
}

std::shared_ptr<PageBitmap> Engine::Bitmap(int page, bool detail) {
    std::lock_guard<std::mutex> lk(d->m);
    auto it = d->bitmaps.find({page, detail});
    return it == d->bitmaps.end() || !it->second->hbm ? nullptr : it->second;
}

std::shared_ptr<TextLayer> Engine::Text(int page) {
    std::lock_guard<std::mutex> lk(d->m);
    auto it = d->texts.find(page);
    return it == d->texts.end() ? nullptr : it->second;
}

void Engine::Search(std::wstring text, int startPage) {
    {
        std::lock_guard<std::mutex> lk(d->m);
        bool blank = std::all_of(text.begin(), text.end(), [](wchar_t c) { return IsBlank(c); });
        d->query = blank ? std::wstring() : std::move(text);
        d->searchStart = startPage;
        d->ResetSearch();
    }
    d->cv.notify_one();
}

SearchStatus Engine::Status() {
    std::lock_guard<std::mutex> lk(d->m);
    d->foundPosted = false;
    return {d->matchCount, !d->Searching()};
}

// Pages are searched in a circle from searchStart, so "next" and "previous" are decided in that order:
// then everything between two known matches is certain to have been searched.
FindResult Engine::Find(TextPos from, bool forward, bool inclusive, Match& out) {
    std::lock_guard<std::mutex> lk(d->m);
    int n = int(d->sizes.size());
    auto rank = [&](const TextPos& p) { return TextPos{(p.page - d->searchStart + n) % n, p.index}; };
    const Match *best = nullptr, *wrapped = nullptr;
    auto before = [&](const Match& a, const Match& b) { return rank({a.page, a.from}) < rank({b.page, b.from}); };
    for (auto& page : d->matches)
        for (auto& k : page.second) {
            TextPos p = rank({k.page, k.from}), f = rank(from);
            bool ahead = forward ? f < p : p < f;
            if (inclusive && p == f) ahead = true;
            if (ahead && (!best || (forward ? before(k, *best) : before(*best, k)))) best = &k;
            if (!wrapped || (forward ? before(k, *wrapped) : before(*wrapped, k))) wrapped = &k;
        }
    if (!best && d->Searching()) return FIND_WAIT;
    if (!best) best = wrapped;
    if (!best) return FIND_NONE;
    out = *best;
    return FIND_OK;
}

std::vector<Match> Engine::Matches(int page) {
    std::lock_guard<std::mutex> lk(d->m);
    auto it = d->matches.find(page);
    return it == d->matches.end() ? std::vector<Match>() : it->second;
}

int Engine::Ordinal(const Match& match) {
    std::lock_guard<std::mutex> lk(d->m);
    int n = 0;
    for (auto& page : d->matches) {
        if (page.first > match.page) break;
        if (page.first < match.page) n += int(page.second.size());
        else for (auto& k : page.second) n += k.from <= match.from;
    }
    return n;
}

void Engine::Print(PrintJob job) {
    {
        std::lock_guard<std::mutex> lk(d->m);
        d->newPrint = std::make_unique<PrintJob>(std::move(job));
        d->printCancel = false;
    }
    d->cv.notify_one();
}

void Engine::CancelPrint() { d->printCancel = true; }
