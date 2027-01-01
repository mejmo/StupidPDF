// PDF engine: all PDFium work happens on one worker thread, so the UI never blocks.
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
};
enum OpenResult { OPEN_OK, OPEN_PASSWORD, OPEN_NOTFOUND, OPEN_BAD, OPEN_NOENGINE };
enum OcrResult { OCR_OK, OCR_NOTHING, OCR_NOLANGUAGE, OCR_FAILED };

enum PrintState { PRINT_PROGRESS, PRINT_DONE, PRINT_CANCELLED, PRINT_FAILED };

struct PageSize { float w, h; };  // points, as displayed (rotation applied)

// Position in points from the top-left of the displayed page. An empty box means a
// character with no visible shape, such as a line break.
struct Glyph {
    char32_t ch;
    float l, t, r, b;
    bool HasBox() const { return r > l && b > t; }
};
struct TextLayer {
    std::vector<Glyph> glyphs;
    bool ocr = false;
    bool HasText() const {
        for (auto& g : glyphs) if (g.HasBox() && g.ch > 32) return true;
        return false;
    }
};

// Pixels of `area` of a page that is w x h pixels in full.
struct PageBitmap {
    HBITMAP hbm = nullptr;
    void* bits = nullptr;
    int w = 0, h = 0;
    RECT area{};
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
    void Start(HWND notify);
    void Open(std::wstring path, std::string password);
    void SetWants(std::vector<Want> render, std::vector<int> text, int currentPage);
    void Copy(TextPos from, TextPos to);
    void Ocr(int page, std::wstring language);

    // Finds all matches, page by page from startPage on. Ignores case, accents and line breaks.
    void Search(std::wstring text, int startPage);  // empty text ends the search
    SearchStatus Status();
    FindResult Find(TextPos from, bool forward, bool inclusive, Match& out);
    std::vector<Match> Matches(int page);
    int Ordinal(const Match& match);  // 1-based, in document order

    void Print(PrintJob job);  // one at a time; carries on even if another file is opened
    void CancelPrint();

    std::vector<PageSize> Sizes();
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
// Recognizes a top-down BGRA image; boxes are returned in image pixels.
OcrResult RecognizeText(const void* bgra, int w, int h, const std::wstring& language, TextLayer& out);
