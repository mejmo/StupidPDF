#include "engine.h"
#include <algorithm>
#include <cmath>
#include <set>
#include <thread>
#include "print.h"
#include "sandbox.h"

static const size_t kBitmapBudget = 256u << 20;
static const size_t kMaxTextLayers = 64;
static const int kMaxOcrThreads = 3;  // for whole documents; leaves room for everything else
static const double kProgressMs = 150;  // how often a slow page is shown while it is drawn
static const size_t kMaxKept = size_t(128) << 20;  // characters of page texts kept for searching, and copied at once
static const int kMaxMatches = 1000000;
// How long the sandbox may take before it is ended: for what the user is waiting for, for a page that is only
// prepared, for a strip of a printed page, and for something that is no longer wanted.
static const double kPatienceMs = 30000, kPrefetchMs = 5000, kPrintMs = 60000, kUnwantedMs = 2000;
static const int kPrintDpi = 600;
static const int kStripPixels = 16 << 20;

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
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);  // the UI changed its mind while the sandbox is busy
    std::mutex m;
    std::condition_variable cv;
    std::atomic<unsigned> epoch{0};  // bumped whenever the UI changes its mind

    // --- shared, guarded by m ---
    bool openPending = false;
    std::wstring path;
    std::string password;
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
    size_t foldedSize = 0;  // characters in them
    DWORD lastError = 0;
    std::atomic<bool> foundPosted{false};
    std::unique_ptr<PrintJob> newPrint;
    bool printing = false;
    std::atomic<bool> printCancel{false};
    std::set<int> bad, slow;  // pages that the sandbox couldn't handle in time; slow: only not prepared in advance
    std::vector<std::shared_ptr<Sandbox>> idleOcr;

    // --- worker thread only ---
    Sandbox pdf{Sandbox::Pdf};
    bool open = false;  // the sandbox has a document
    std::wstring openPath;
    std::string openPassword;
    int sizesKnown = 0;
    int busyPage = -1;  // the one being worked on, to know which one to blame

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
        if (!open) { t.kind = PRINT; return printing; }
        if (gotoTarget) { t.kind = GOTO; return true; }
        for (auto& w : wants)
            if (!w.prefetch && !bad.count(w.page) && !Satisfied(w)) { t.kind = RENDER; t.want = w; return true; }
        for (int p : textWants)
            if (!texts.count(p) || !links.count(p)) { t.kind = TEXT; t.page = p; return true; }
        if (printing) { t.kind = PRINT; return true; }
        if (outlineWanted) { t.kind = OUTLINE; return true; }
        if (!ocrQueue.empty() && !ocrQueue.front().all) { t.kind = OCR; return true; }
        if (Searching()) { t.kind = SEARCH; return true; }
        if (copying) { t.kind = COPY; return true; }
        for (auto& w : wants)
            if (w.prefetch && !bad.count(w.page) && !slow.count(w.page) && !Satisfied(w)) { t.kind = RENDER; t.want = w; return true; }
        if (sizesKnown < int(sizes.size())) { t.kind = SIZES; return true; }
        if (!ocrQueue.empty() && ocrRunning < kMaxOcrThreads) { t.kind = OCR; return true; }
        return false;
    }

    void Run() {
        try {
            pdf.Start();  // while the window is being made
        } catch (const Lost&) {  // will be tried again, and reported, when a file is opened
        }
        for (;;) {
            Task t{};
            {
                std::unique_lock<std::mutex> lk(m);
                cv.wait(lk, [&] { return Pick(t); });
            }
            busyPage = -1;
            try {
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
            } catch (const Lost& lost) {
                Recover(t, lost);
            }
        }
    }

    // ---- the sandbox ----

    // Sends a request and waits for the reply. Ends the sandbox and throws Lost if that takes more than limit
    // milliseconds, or soon after the request is no longer wanted. look is called at least every step milliseconds.
    std::vector<unsigned char> Ask(Op op, const Writer& w, double limit = kPatienceMs, const std::function<bool()>& unwanted = {},
                                   double step = 10000, const std::function<void(double)>& look = {}) {
        double since = -1;
        return pdf.Call(op, w, [&](double t) -> double {
            if (since < 0 && unwanted && unwanted()) {
                since = t;
                pdf.Cancel();
            }
            double left = (since < 0 ? limit : (std::min)(limit, since + kUnwantedMs)) - t;
            if (left < 0) return -1;
            if (look && since < 0) look(t);
            return (std::min)(left, step);
        }, wake);
    }

    std::function<bool()> Replaced() {
        return [this] {
            std::lock_guard<std::mutex> lk(m);
            return openPending;
        };
    }

    // A reply that no honest sandbox sends. Whatever is in there now is not to be used any longer.
    [[noreturn]] void Distrust() {
        pdf.Kill();
        throw Lost{Lost::CRASHED, ERROR_INVALID_DATA};
    }

    static OpenResult Reason(const Lost& l) {
        return l.why == Lost::NOSANDBOX ? OPEN_NOSANDBOX : l.why == Lost::NOENGINE ? OPEN_NOENGINE : l.why == Lost::SLOW ? OPEN_SLOW : OPEN_CRASHED;
    }

    void Fail(const Lost& l) {
        open = false;
        std::lock_guard<std::mutex> lk(m);
        if (openPending) return;
        lastError = l.code;
        sizes.clear();
        sizesKnown = 0;
        wants.clear();
        textWants.clear();
        bitmaps.clear();
        texts.clear();
        links.clear();
        gotoTarget.reset();
        outlineWanted = copying = false;
        query.clear();
        ResetSearch();
        ocrQueue.clear();
        ocrBatch++;
        ocrTotal = 0;
        Post(WM_ENG_OPENED, Reason(l));
    }

    // The sandbox is gone. After a crash the document is closed, as it may have been an attack. If a page just took
    // too long, the rest of the document stays usable in a new sandbox.
    void Recover(const Task& t, const Lost& lost) {
        if (print) EndPrint(PRINT_FAILED);
        bool replaced;
        Need need = t.kind == RENDER ? StillWanted(t.want) : NEEDED_NOW;
        {
            std::lock_guard<std::mutex> lk(m);
            replaced = openPending;
        }
        if (replaced) { open = false; return; }
        if (t.kind == OPEN || lost.why != Lost::SLOW) { Fail(lost); return; }
        if (!open) return;
        try {
            size_t n;
            {
                std::lock_guard<std::mutex> lk(m);
                n = sizes.size();
            }
            std::vector<PageSize> first;
            int count = 0;
            if (Load(openPath, openPassword, count, first) != OPEN_OK || size_t(count) != n) throw Lost{Lost::CRASHED};
        } catch (const Lost& again) {
            Fail(again);
            return;
        }
        bool tell = false;
        {
            std::lock_guard<std::mutex> lk(m);
            if (t.kind == OUTLINE) outlineWanted = false;
            if (t.kind == SIZES) sizesKnown = int(sizes.size());
            if (busyPage >= 0 && need != NOT_NEEDED) {
                if (need == NEEDED_LATER || (t.kind == RENDER && t.want.prefetch)) slow.insert(busyPage);
                else tell = bad.insert(busyPage).second;
            }
        }
        if (tell) Post(WM_ENG_BADPAGE, busyPage);
    }

    // ---- document ----

    OpenResult Load(const std::wstring& p, const std::string& pw, int& count, std::vector<PageSize>& first) {
        HANDLE file = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) return OPEN_NOTFOUND;
        Writer w;
        try {
            w.Put(pdf.Give(file, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE));
        } catch (...) {
            CloseHandle(file);
            throw;
        }
        CloseHandle(file);
        std::wstring bytes;
        for (unsigned char c : pw) bytes += wchar_t(c);
        w.Text(bytes);
        auto reply = Ask(Op::Open, w, kPatienceMs, Replaced());
        Reader in(reply);
        int r = in.Get<int>();
        count = in.Get<int>();
        if (!in.ok || r < OPEN_OK || r > OPEN_BAD) Distrust();
        if (r != OPEN_OK) return OpenResult(r);
        if (count < 1 || count > kMaxPages || !ReadSizes(in, count, first) || first.empty()) Distrust();
        return OPEN_OK;
    }

    void DoOpen() {
        std::wstring p;
        std::string pw;
        {
            std::lock_guard<std::mutex> lk(m);
            p = path;
            pw = password;
            openPending = false;
            bad.clear();
            slow.clear();
        }
        open = false;
        int count = 0;
        std::vector<PageSize> first;
        OpenResult r = Load(p, pw, count, first);
        {
            std::lock_guard<std::mutex> lk(m);
            sizes.clear();
            sizesKnown = 0;
            if (r == OPEN_OK) {
                // Assume all pages look like the first; DoSizes corrects that, so long documents open at once.
                sizes.assign(count, first[0]);
                std::copy(first.begin(), first.end(), sizes.begin());
                sizesKnown = int(first.size());
                open = true;
                openPath = p;
                openPassword = pw;
            }
        }
        Post(WM_ENG_OPENED, r);
    }

    std::vector<PageSize> AskSizes(Op op, int first, int count, double ms, const std::function<bool()>& unwanted = {}) {
        Writer w;
        w.Put(first);
        w.Put(count);
        w.Put(ms);
        auto reply = Ask(op, w, kPatienceMs, unwanted);
        Reader in(reply);
        std::vector<PageSize> found;
        if (!ReadSizes(in, count, found) || found.empty()) Distrust();
        return found;
    }

    void DoSizes(double budgetMs) {
        unsigned e = epoch;
        int n;
        {
            std::lock_guard<std::mutex> lk(m);
            n = int(sizes.size());
        }
        auto found = AskSizes(Op::Sizes, sizesKnown, n - sizesKnown, budgetMs, [&] { return epoch != e; });
        bool changed = false;
        std::lock_guard<std::mutex> lk(m);
        for (auto& s : found) {
            PageSize& old = sizes[sizesKnown++];
            if (old.w != s.w || old.h != s.h) { old = s; changed = true; }
        }
        if (changed) Post(WM_ENG_SIZES);
    }

    // ---- rendering ----

    enum Need { NOT_NEEDED, NEEDED_LATER, NEEDED_NOW };  // later: to be ready in advance
    Need StillWanted(const Want& t) {
        std::lock_guard<std::mutex> lk(m);
        if (openPending) return NOT_NEEDED;
        for (auto& w : wants)
            if (w.page == t.page && w.detail == t.detail && w.w == t.w && w.h == t.h && w.rotation == t.rotation &&
                w.dark == t.dark && Covers(t.area, w.need)) return w.prefetch ? NEEDED_LATER : NEEDED_NOW;
        return NOT_NEEDED;
    }

    // A bitmap in memory that can be shared with the sandbox. Null if there isn't enough.
    static std::shared_ptr<PageBitmap> NewBitmap(const Want& t, HANDLE& section) {
        auto bmp = std::make_shared<PageBitmap>();
        bmp->w = t.w;
        bmp->h = t.h;
        bmp->area = t.area;
        bmp->rotation = t.rotation;
        bmp->dark = t.dark;
        int w = t.area.right - t.area.left, h = t.area.bottom - t.area.top;
        ULONGLONG bytes = ULONGLONG(w) * h * 4;
        section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, DWORD(bytes >> 32), DWORD(bytes), nullptr);
        if (!section) return bmp;
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
        bmp->hbm = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bmp->bits, section, 0);
        if (!bmp->hbm) {
            CloseHandle(section);
            section = nullptr;
        }
        return bmp;
    }

    // Has the sandbox draw on a bitmap. False if it was told to stop.
    bool Draw(Op op, const Want& t, bool special, HANDLE section, double limit, const std::function<bool()>& unwanted,
              double step = 10000, const std::function<void(double)>& look = {}) {
        Writer w;
        w.Put(pdf.Give(section, SECTION_MAP_WRITE | SECTION_MAP_READ));
        for (int v : {t.page, t.w, t.h}) w.Put(v);
        w.Put(t.area);
        w.Put(t.rotation);
        w.Put(int(special));
        auto reply = Ask(op, w, limit, unwanted, step, look);
        return Reader(reply).Get<int>() != 0;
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

    void DoRender(const Want& t) {
        busyPage = t.page;
        HANDLE section;
        auto bmp = NewBitmap(t, section);
        if (section) {
            bool done;
            auto drop = [&] {
                std::lock_guard<std::mutex> lk(m);
                auto it = bitmaps.find({t.page, t.detail});
                if (it != bitmaps.end() && it->second == bmp) bitmaps.erase(it);
            };
            try {
                double shown = 0, start = NowMs();
                // After scrolling on, the page may still be wanted in advance, but must not keep the visible one waiting for long.
                auto unwanted = [&] {
                    Need need = StillWanted(t);
                    return need == NOT_NEEDED || (need == NEEDED_LATER && NowMs() - start > kPrefetchMs);
                };
                done = Draw(Op::Render, t, t.dark, section, t.prefetch ? kPrefetchMs : kPatienceMs, unwanted, kProgressMs, [&](double ms) {
                    if (ms - shown < kProgressMs) return;
                    shown = ms;
                    ShowPartial(t, bmp);
                });
            } catch (...) {
                CloseHandle(section);
                drop();
                throw;
            }
            CloseHandle(section);
            if (!done) {
                drop();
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

    // keep: leave the page open for rendering. Passes over the whole document don't.
    std::shared_ptr<TextLayer> ExtractText(int i, bool keep) {
        auto layer = std::make_shared<TextLayer>();
        busyPage = i;
        {
            std::lock_guard<std::mutex> lk(m);
            if (bad.count(i)) return layer;
        }
        Writer w;
        w.Put(i);
        w.Put(int(keep));
        auto reply = Ask(Op::Text, w, kPatienceMs, Replaced());
        Reader in(reply);
        if (!ReadText(in, *layer)) Distrust();
        return layer;
    }

    // ---- links and contents ----

    std::shared_ptr<std::vector<Link>> AskLinks(int i) {
        auto out = std::make_shared<std::vector<Link>>();
        int n;
        busyPage = i;
        {
            std::lock_guard<std::mutex> lk(m);
            if (bad.count(i)) return out;
            n = int(sizes.size());
        }
        Writer w;
        w.Put(i);
        auto reply = Ask(Op::Links, w, kPatienceMs, Replaced());
        Reader in(reply);
        if (!ReadLinks(in, n, *out)) Distrust();
        return out;
    }

    void DoOutline() {
        std::vector<OutlineItem> items;
        int n;
        {
            std::lock_guard<std::mutex> lk(m);
            n = int(sizes.size());
        }
        auto reply = Ask(Op::Outline, {}, kPatienceMs, Replaced());
        Reader in(reply);
        if (!ReadOutline(in, n, items)) Distrust();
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
        PageSize size;
        bool known;
        {
            std::lock_guard<std::mutex> lk(m);
            t = *gotoTarget;
            gotoTarget.reset();
            if (t.page < 0 || t.page >= int(sizes.size())) return;
            size = sizes[t.page];
            known = t.hasPos && !bad.count(t.page);
        }
        int x = 0, y = 0;
        if (known) {
            busyPage = t.page;
            Writer w;
            w.Put(t.page);
            w.Put(t.x);
            w.Put(t.y);
            auto reply = Ask(Op::Place, w, kPatienceMs, Replaced());
            Reader in(reply);
            float l = in.Get<float>(), top = in.Get<float>();
            if (std::isfinite(l)) x = int((std::max)(0.f, (std::min)(l, size.w)));
            if (std::isfinite(top)) y = int((std::max)(0.f, (std::min)(top, size.h)));
        }
        Post(WM_ENG_GOTO, t.page, LPARAM(x) << 32 | LPARAM(y));
    }

    void DoText(int page) {
        auto layer = ExtractText(page, true);
        auto found = AskLinks(page);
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
            if (!folded.count(page) && foldedSize + text->size() <= kMaxKept) {
                folded[page] = text;
                foldedSize += text->size();
            }
            matchCount += int(found.size());
            bool news = !found.empty();
            if (news) matches[page] = std::move(found);
            searched = matchCount < kMaxMatches ? searched + 1 : int(sizes.size());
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
        if (++copyPage > to.page || copyText.size() > kMaxKept) {
            copying = false;
            Post(WM_ENG_COPIED, 0, LPARAM(new std::wstring(std::move(copyText))));
            copyText.clear();
        }
    }

    // ---- printing ----

    // The sandbox keeps a second copy of the document for this, so the user is free to open something else meanwhile.
    struct Printing {
        PrintJob job;
        std::vector<int> sides;  // which group of pages goes on each side; -1: blank
        size_t next = 0;
        ~Printing() { if (job.dc) DeleteDC(job.dc); }
    };
    std::unique_ptr<Printing> print;

    void StartPrint() {
        print = std::make_unique<Printing>();
        {
            std::lock_guard<std::mutex> lk(m);
            print->job = std::move(*newPrint);
            newPrint.reset();
            printing = true;
        }
        auto reply = open ? Ask(Op::PrintOpen, {}) : std::vector<unsigned char>();
        if (!Reader(reply).Get<int>()) { EndPrint(PRINT_FAILED); return; }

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
        {
            std::lock_guard<std::mutex> lk(m);
            printing = false;
        }
        if (pdf.Running()) Ask(Op::PrintClose, {});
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
            auto sizeOf = [&](int page) { return AskSizes(Op::PrintSizes, page, 1, 0)[0]; };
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
            for (size_t i = first; ok && i < last && !printCancel; i++) {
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
                ok = PrintPage(dc, j.pages[i], int(std::lround(x * kx)), int(std::lround(y * ky)), int(std::lround(s.w * scale * kx)),
                               int(std::lround(s.h * scale * ky)), j.gray);
            }
            ok = ok && EndPage(dc) > 0;
        }
        if (printCancel) { EndPrint(PRINT_CANCELLED); return; }
        if (!ok) {
            EndPrint(GetLastError() == ERROR_PRINT_CANCELLED ? PRINT_CANCELLED : PRINT_FAILED);
            return;
        }
        print->next++;
        PostPrint(PRINT_PROGRESS);
    }

    // Sends the page to the printer as strips of pixels: x, y, w, h are where it goes, in the printer's own pixels.
    bool PrintPage(HDC dc, int index, int x, int y, int w, int h, bool gray) {
        if (w < 1 || h < 1) return true;
        // What lies outside the printable part is left out.
        RECT paper{0, 0, GetDeviceCaps(dc, HORZRES), GetDeviceCaps(dc, VERTRES)}, all{x, y, x + w, y + h}, seen;
        if (!IntersectRect(&seen, &all, &paper)) return true;
        double kx = (std::min)(1.0, double(kPrintDpi) / GetDeviceCaps(dc, LOGPIXELSX)), ky = (std::min)(1.0, double(kPrintDpi) / GetDeviceCaps(dc, LOGPIXELSY));
        Want t{index};
        t.w = (std::max)(1, int(std::lround(w * kx)));
        t.h = (std::max)(1, int(std::lround(h * ky)));
        // From a pixel of the drawing to one of the printer. The edges of neighboring strips land on the same one.
        auto toX = [&](int v) { return x + int(std::llround(double(v) * w / t.w)); };
        auto toY = [&](int v) { return y + int(std::llround(double(v) * h / t.h)); };
        int left = int((seen.left - x) * kx), right = (std::min)(t.w, int(std::ceil((seen.right - x) * kx)) + 1);
        int top = int((seen.top - y) * ky), bottom = (std::min)(t.h, int(std::ceil((seen.bottom - y) * ky)) + 1);
        int width = right - left, strip = (std::max)(1, kStripPixels / width);
        SetStretchBltMode(dc, COLORONCOLOR);
        for (int from = top; from < bottom && !printCancel; from += strip) {
            t.area = {left, from, right, (std::min)(bottom, from + strip)};
            int rows = t.area.bottom - t.area.top;
            HANDLE section;
            auto bmp = NewBitmap(t, section);
            if (!section) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return false; }
            try {
                Draw(Op::PrintRender, t, gray, section, kPrintMs, [&] { return printCancel.load(); });
            } catch (...) {
                CloseHandle(section);
                throw;
            }
            CloseHandle(section);
            if (printCancel) break;
            // Nothing is sent for the empty top and bottom of a strip.
            auto* px = static_cast<const DWORD*>(bmp->bits);
            auto blank = [&](int row) {
                const DWORD* p = px + size_t(row) * width;
                return std::all_of(p, p + width, [](DWORD c) { return (c & 0xFFFFFF) == 0xFFFFFF; });
            };
            int a = 0, b = rows;
            while (a < b && blank(a)) a++;
            while (b > a && blank(b - 1)) b--;
            if (a == b) continue;
            BITMAPINFO bi{};
            bi.bmiHeader = {sizeof(BITMAPINFOHEADER), width, -(b - a), 1, 32, BI_RGB};
            int y0 = toY(from + a), y1 = toY(from + b), x0 = toX(left), x1 = toX(right);
            if (StretchDIBits(dc, x0, y0, x1 - x0, y1 - y0, 0, 0, width, b - a, px + size_t(a) * width, &bi, DIB_RGB_COLORS, SRCCOPY) <= 0) return false;
        }
        return true;
    }

    // Recognition can take a second, so it gets a thread, and a sandbox of its own: it deals with a picture from the
    // PDF, and needs more of Windows than PDFium may have.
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
        auto finish = [=](OcrResult r) {
            if (task.all) CountOcr(batch);
            else Post(WM_ENG_OCR, task.page, r);
        };
        busyPage = task.page;
        Want t{task.page};
        HANDLE section = nullptr;
        std::shared_ptr<PageBitmap> bmp;
        double pw, ph, scale;
        try {
            if (task.all) {
                if (!known) hasText = ExtractText(task.page, false)->HasText();
                if (hasText) { CountOcr(batch); return; }
            }
            {
                std::lock_guard<std::mutex> lk(m);
                hasText = bad.count(task.page) != 0;
            }
            if (hasText) { finish(OCR_FAILED); return; }
            PageSize size = AskSizes(Op::Sizes, task.page, 1, 0)[0];
            pw = size.w;
            ph = size.h;
            if (task.rotation & 1) std::swap(pw, ph);
            scale = (std::min)({300 / 72.0, OcrMaxDimension() / (std::max)(pw, ph), std::sqrt(40e6 / (pw * ph))});
            t.w = (std::max)(1, int(pw * scale));
            t.h = (std::max)(1, int(ph * scale));
            t.area = {0, 0, t.w, t.h};
            t.rotation = task.rotation;
            bmp = NewBitmap(t, section);
            if (!section) { finish(OCR_FAILED); return; }
            Draw(Op::Render, t, false, section, kPatienceMs, Replaced());
        } catch (const Lost&) {
            if (section) CloseHandle(section);
            finish(OCR_FAILED);
            throw;
        }
        std::shared_ptr<Sandbox> box;
        {
            std::lock_guard<std::mutex> lk(m);
            ocrRunning++;
            if (!idleOcr.empty()) {
                box = idleOcr.back();
                idleOcr.pop_back();
            }
        }
        if (!box) box = std::make_shared<Sandbox>(Sandbox::Ocr);

        std::thread([=] {
            auto layer = std::make_shared<TextLayer>();
            OcrResult r = OCR_FAILED;
            try {
                Writer w;
                w.Put(box->Give(section, SECTION_MAP_READ));
                w.Put(t.w);
                w.Put(t.h);
                w.Text(task.language);
                auto reply = box->Call(Op::Ocr, w, [](double ms) { return kPrintMs - ms; });
                Reader in(reply);
                int got = in.Get<int>();
                if (in.ok && got >= OCR_OK && got <= OCR_FAILED && ReadText(in, *layer)) r = OcrResult(got);
                else box->Kill();
            } catch (const Lost&) {
            }
            CloseHandle(section);
            layer->ocr = true;
            for (auto& g : layer->glyphs)
                g = Rotated({g.ch, float(g.l / scale), float(g.t / scale), float(g.r / scale), float(g.b / scale)}, 4 - task.rotation, float(pw), float(ph));
            {
                std::lock_guard<std::mutex> lk(m);
                ocrRunning--;
                idleOcr.push_back(box);
                if (docId == id) {
                    if (r == OCR_OK) {
                        texts[task.page] = layer;
                        auto f = folded.find(task.page);
                        if (f != folded.end()) {
                            foldedSize -= f->second->size();
                            folded.erase(f);
                        }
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

void Engine::Prepare() {
    d = new Impl;  // lives until the process ends
    std::thread([this] { d->Run(); }).detach();
}

void Engine::Start(HWND notify) {
    if (!d) Prepare();
    d->hwnd = notify;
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
        d->foldedSize = 0;
        d->ResetSearch();
        d->epoch++;
    }
    SetEvent(d->wake);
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
    SetEvent(d->wake);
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

void Engine::CancelPrint() {
    d->printCancel = true;
    SetEvent(d->wake);
}

DWORD Engine::LastError() {
    std::lock_guard<std::mutex> lk(d->m);
    return d->lastError;
}
