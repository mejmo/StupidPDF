// PDF engine: PDFium runs in a sandbox (see sandbox.h), and one worker thread talks to it, so the UI never blocks.
// The UI says what it wants to see (SetWants); the worker renders it, most urgent first,
// and abandons a render as soon as it is no longer wanted.
#pragma once
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Notifications posted to the UI window. They carry no data unless noted; read it from Engine.
enum {
    WM_ENG_OPENED = WM_APP + 1,  // wParam: OpenResult
    WM_ENG_SIZES,                // page sizes were corrected
    WM_ENG_RENDERED,             // a bitmap is ready
    WM_ENG_TEXT,                 // wParam: page whose text is ready
    WM_ENG_COPIED,               // lParam: std::wstring* owned by the receiver
    WM_ENG_FOUND,                // search results changed
    WM_ENG_PRINT,                // wParam: PrintState, lParam: sides done << 32 | sides in total
    WM_ENG_OCR,                  // wParam: page, lParam: OcrResult
    WM_ENG_OCRALL,               // wParam: pages done, lParam: pages in total
    WM_ENG_GOTO,                 // wParam: page, lParam: x << 32 | y, in points from its top-left
    WM_ENG_OUTLINE,              // the table of contents is ready
    WM_ENG_BADPAGE,              // wParam: page that is left out, as it takes forever
};
enum OpenResult { OPEN_OK, OPEN_PASSWORD, OPEN_NOTFOUND, OPEN_BAD, OPEN_NOENGINE,
                  OPEN_NOSANDBOX, OPEN_SLOW, OPEN_CRASHED };  // the last one can also come later, while reading
enum OcrResult { OCR_OK, OCR_NOTHING, OCR_NOLANGUAGE, OCR_FAILED };

enum PrintState { PRINT_PROGRESS, PRINT_DONE, PRINT_CANCELLED, PRINT_FAILED };

constexpr int kDarkPaper = 24;  // gray level of white paper in dark mode

struct PageSize { float w, h; };  // points, as displayed (rotation applied)

// Position in points from the top-left of the displayed page. An empty box means a
// character with no visible shape, such as a line break.
struct Glyph {
    char32_t ch;
    float l, t, r, b;
    bool HasBox() const { return r > l && b > t; }
};
// Turns a box clockwise by r quarter turns, together with the w x h page it is on.
inline Glyph Rotated(const Glyph& g, int r, float w, float h) {
    switch (r & 3) {
        case 1: return {g.ch, h - g.b, g.l, h - g.t, g.r};
        case 2: return {g.ch, w - g.r, h - g.b, w - g.l, h - g.t};
        case 3: return {g.ch, g.t, w - g.r, g.b, w - g.l};
    }
    return g;
}

struct TextLayer {
    std::vector<Glyph> glyphs;
    bool ocr = false;
    bool HasText() const {
        for (auto& g : glyphs) if (g.HasBox() && g.ch > 32) return true;
        return false;
    }
};

// A place in the document as the PDF states it: page coordinates, y upwards.
struct Target {
    int page = -1;
    bool hasPos = false;
    float x = 0, y = 0;
};
struct Link {
    Glyph box{};
    Target to;         // if page >= 0
    std::wstring url;  // otherwise
};
struct OutlineItem {
    std::wstring title, url;
    int level;
    Target to;
};

// Pixels of `area` of a page that is w x h pixels in full.
struct PageBitmap {
    HBITMAP hbm = nullptr;
    void* bits = nullptr;
    int w = 0, h = 0;
    RECT area{};
    int rotation = 0;
    bool dark = false;
    std::atomic<bool> partial{false};  // still being drawn; shown anyway when a page is slow
    size_t Bytes() const { return size_t(area.right - area.left) * (area.bottom - area.top) * 4; }
    ~PageBitmap() { if (hbm) DeleteObject(hbm); }
};

struct Want {
    int page;
    bool detail;    // a sharp part of a page too large to keep in memory whole
    bool prefetch;  // not visible yet
    int w, h;       // full page size in pixels
    RECT area;      // part to render
    RECT need;      // part that must be covered for an existing bitmap to do
    int rotation;   // clockwise quarter turns; w and h are those of the turned page
    bool dark;
};

struct TextPos {
    int page = 0, index = 0;
    bool operator<(const TextPos& o) const { return page != o.page ? page < o.page : index < o.index; }
    bool operator==(const TextPos& o) const { return page == o.page && index == o.index; }
};

struct Match {
    int page = 0, from = 0, to = 0;  // glyphs [from, to)
    Glyph box{};                     // around its first line
};
enum FindResult { FIND_OK, FIND_NONE, FIND_WAIT };  // WAIT: pages in that direction are still being searched
struct SearchStatus { int total = 0; bool done = true; };

void AppendText(std::wstring& out, const TextLayer& layer, int from, int to);

struct PrintJob;  // print.h

class Engine {
public:
    void Prepare();  // optional: starts the sandbox, to save time before there is a window
    void Start(HWND notify);
    void Open(std::wstring path, std::string password);
    void SetWants(std::vector<Want> render, std::vector<int> text, int currentPage);
    void Copy(TextPos from, TextPos to);
    // rotation: how the page is being viewed, as sideways text can't be recognized.
    void Ocr(int page, std::wstring language, int rotation);
    void OcrAll(std::wstring language, int rotation);  // pages without text
    void CancelOcr();

    std::shared_ptr<std::vector<Link>> Links(int page);  // available together with the text
    void LoadOutline();
    std::vector<OutlineItem> Outline();
    void GoTo(Target target);  // works out where it is and posts WM_ENG_GOTO

    // Finds all matches, page by page from startPage on. Ignores case, accents and line breaks.
    void Search(std::wstring text, int startPage);  // empty text ends the search
    SearchStatus Status();
    FindResult Find(TextPos from, bool forward, bool inclusive, Match& out);
    std::vector<Match> Matches(int page);
    int Ordinal(const Match& match);  // 1-based, in document order

    void Print(PrintJob job);  // one at a time; carries on even if another file is opened
    void CancelPrint();

    std::vector<PageSize> Sizes();
    DWORD LastError();  // Windows' reason for OPEN_NOSANDBOX and OPEN_CRASHED
    std::shared_ptr<PageBitmap> Bitmap(int page, bool detail);
    std::shared_ptr<TextLayer> Text(int page);

private:
    struct Impl;
    Impl* d = nullptr;
};

// ocr.cpp
struct OcrLanguage { std::wstring tag, name; };
std::vector<OcrLanguage> OcrLanguages();  // installed ones, Windows' own preference first; UI thread only
int OcrMaxDimension();
// The one below runs in a sandbox.
// Recognizes a top-down BGRA image; boxes are returned in image pixels.
OcrResult RecognizeText(const void* bgra, int w, int h, const std::wstring& language, TextLayer& out);
