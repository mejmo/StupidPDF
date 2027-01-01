#include "protocol.h"
#include <algorithm>
#include <cmath>
#include "links.h"

static float Sane(float v, float low, float high, float otherwise) {
    return std::isfinite(v) ? (std::max)(low, (std::min)(v, high)) : otherwise;
}

static Glyph ReadBox(Reader& in) {
    Glyph g{};
    DWORD ch = in.Get<DWORD>();
    g.ch = ch <= 0x10FFFF ? char32_t(ch) : U'\xFFFD';
    bool good = true;
    for (float* f : {&g.l, &g.t, &g.r, &g.b}) {
        *f = in.Get<float>();
        good &= std::isfinite(*f);
        *f = Sane(*f, -1e6f, 1e6f, 0);
    }
    return good ? g : Glyph{g.ch, 0, 0, 0, 0};
}

static Target ReadTarget(Reader& in, int pages) {
    Target t;
    t.page = in.Get<int>();
    t.hasPos = in.Get<int>() != 0;
    t.x = Sane(in.Get<float>(), -1e7f, 1e7f, 0);
    t.y = Sane(in.Get<float>(), -1e7f, 1e7f, 0);
    return t.page >= 0 && t.page < pages ? t : Target{};
}

bool ReadSizes(Reader& in, size_t max, std::vector<PageSize>& out) {
    size_t n = in.Get<DWORD>();
    if (!in.ok || n > max || n > in.Left() / sizeof(PageSize)) return false;
    out.clear();
    out.reserve(n);
    for (size_t i = 0; i < n; i++) {
        float w = in.Get<float>(), h = in.Get<float>();
        out.push_back({Sane(w, 1, 200000, 612), Sane(h, 1, 200000, 792)});
    }
    return in.ok;
}

bool ReadText(Reader& in, TextLayer& out) {
    size_t n = in.Get<DWORD>();
    if (!in.ok || n > kMaxGlyphs || n > in.Left() / 20) return false;
    out.glyphs.clear();
    out.glyphs.reserve(n);
    for (size_t i = 0; i < n; i++) out.glyphs.push_back(ReadBox(in));
    return in.ok;
}

bool ReadLinks(Reader& in, int pages, std::vector<Link>& out) {
    size_t n = in.Get<DWORD>(), text = 0;
    if (!in.ok || n > kMaxLinks) return false;
    out.clear();
    for (size_t i = 0; i < n && in.ok; i++) {
        Link k;
        k.box = ReadBox(in);
        k.to = ReadTarget(in, pages);
        k.url = in.Text(kMaxUrl);
        text += k.url.size();
        if (text > kMaxLinkText) return false;
        if (k.to.page >= 0 || !k.url.empty()) out.push_back(std::move(k));
    }
    return in.ok;
}

bool ReadOutline(Reader& in, int pages, std::vector<OutlineItem>& out) {
    size_t n = in.Get<DWORD>();
    if (!in.ok || n > kMaxOutlineItems) return false;
    out.clear();
    int last = -1;
    for (size_t i = 0; i < n && in.ok; i++) {
        OutlineItem o;
        // An entry is at most one level below the one before it: the window builds its tree relying on that.
        o.level = last = (std::max)(0, (std::min)({in.Get<int>(), last + 1, kMaxOutlineLevel}));
        o.to = ReadTarget(in, pages);
        o.title = in.Text(kMaxTitle);
        o.url = in.Text(kMaxUrl);
        out.push_back(std::move(o));
    }
    return in.ok;
}
