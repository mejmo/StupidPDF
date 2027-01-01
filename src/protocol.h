// What the window's process and its sandboxes say to each other. Requests are trusted; replies are not, as whoever
// takes over PDFium through a damaged PDF also writes the replies. So everything here is checked while it is read.
#pragma once
#include <windows.h>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>
#include "engine.h"

enum class Op : DWORD { Hello, Open, Sizes, Render, Text, Links, Outline, Place, PrintOpen, PrintSizes, PrintRender, PrintClose, Ocr };

// Shared memory: this, followed by the request or the reply.
struct Channel {
    volatile LONG cancel;  // set by the window's process: give up the current request
    volatile DWORD op, size;
    DWORD unused[13];
};
constexpr size_t kChannelSize = 32 << 20, kMaxMessage = kChannelSize - sizeof(Channel);

constexpr int kMaxPages = 0xFFFFF;
constexpr size_t kMaxGlyphs = 500000;            // on a page
constexpr size_t kMaxLinks = 5000;               // on a page
constexpr size_t kMaxLinkText = 1u << 20;        // characters in all addresses of a page
constexpr size_t kMaxOutlineItems = 20000;
constexpr size_t kMaxOutlineText = 4u << 20;     // characters in all titles and addresses, as they are in the file
constexpr size_t kMaxTitle = 500;                // characters kept of each
constexpr int kMaxOutlineLevel = 31;

class Writer {
public:
    std::vector<unsigned char> data;
    template <class T> void Put(const T& v) {
        static_assert(std::is_trivially_copyable_v<T> && !std::is_same_v<T, bool>);
        auto* p = reinterpret_cast<const unsigned char*>(&v);
        data.insert(data.end(), p, p + sizeof v);
    }
    void Put(bool) = delete;
    void Text(const std::wstring& s) {
        Put(DWORD(s.size()));
        auto* p = reinterpret_cast<const unsigned char*>(s.data());
        data.insert(data.end(), p, p + s.size() * sizeof(wchar_t));
    }
    void Box(const Glyph& g) {
        Put(DWORD(g.ch));
        for (float f : {g.l, g.t, g.r, g.b}) Put(f);
    }
};

// Never reads past the end: from there on everything is zero and ok is false.
class Reader {
public:
    Reader(const void* p, size_t n) : at(static_cast<const unsigned char*>(p)), left(n) {}
    explicit Reader(const std::vector<unsigned char>& v) : Reader(v.data(), v.size()) {}
    bool ok = true;
    size_t Left() const { return left; }
    template <class T> T Get() {
        static_assert(std::is_trivially_copyable_v<T> && !std::is_same_v<T, bool>);
        T v{};
        if (!ok || left < sizeof v) { ok = false; return v; }
        memcpy(&v, at, sizeof v);
        Skip(sizeof v);
        return v;
    }
    std::wstring Text(size_t max) {
        size_t n = Get<DWORD>();
        if (!ok || n > max || n > left / sizeof(wchar_t)) { ok = false; return {}; }
        std::wstring s(n, L'\0');
        memcpy(s.data(), at, n * sizeof(wchar_t));
        Skip(n * sizeof(wchar_t));
        return s;
    }

private:
    void Skip(size_t n) { at += n; left -= n; }
    const unsigned char* at;
    size_t left;
};

// These return false if the reply can't come from an honest sandbox. Odd numbers that a damaged PDF can cause are
// put right instead.
bool ReadSizes(Reader& in, size_t max, std::vector<PageSize>& out);
bool ReadText(Reader& in, TextLayer& out);
bool ReadLinks(Reader& in, int pages, std::vector<Link>& out);
bool ReadOutline(Reader& in, int pages, std::vector<OutlineItem>& out);
