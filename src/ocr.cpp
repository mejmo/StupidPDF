// Text recognition using the OCR engine built into Windows. Works offline.
#include <windows.h>
#include <unknwn.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Security.Cryptography.h>
#include <winrt/Windows.Storage.Streams.h>
#include <algorithm>
#include <cmath>
#include "sandbox.h"

using namespace winrt;
using namespace winrt::Windows::Graphics::Imaging;
using namespace winrt::Windows::Media::Ocr;
using winrt::Windows::Security::Cryptography::CryptographicBuffer;

std::vector<OcrLanguage> OcrLanguages() {
    std::vector<OcrLanguage> out;
    try {
        init_apartment(apartment_type::single_threaded);
    } catch (...) {
    }
    try {
        for (auto const& l : OcrEngine::AvailableRecognizerLanguages())
            out.push_back({std::wstring(l.LanguageTag()), std::wstring(l.DisplayName())});
        if (auto engine = OcrEngine::TryCreateFromUserProfileLanguages()) {
            std::wstring tag(engine.RecognizerLanguage().LanguageTag());
            std::stable_partition(out.begin(), out.end(), [&](const OcrLanguage& l) { return l.tag == tag; });
        }
    } catch (...) {
    }
    return out;
}

int OcrMaxDimension() {
    try {
        init_apartment();
    } catch (...) {
    }
    try {
        return int(OcrEngine::MaxImageDimension());
    } catch (...) {
        return 2600;
    }
}

::OcrResult RecognizeText(const void* bgra, int w, int h, const std::wstring& language, TextLayer& out) try {
    init_apartment();
    OcrEngine engine = OcrEngine::TryCreateFromLanguage(Windows::Globalization::Language(language));
    if (!engine) return OCR_NOLANGUAGE;
    hstring tag = engine.RecognizerLanguage().LanguageTag();
    std::wstring lang(tag.c_str(), (std::min)(size_t(tag.size()), size_t(2)));
    bool spaces = lang != L"zh" && lang != L"ja";

    auto bytes = static_cast<const uint8_t*>(bgra);
    auto buffer = CryptographicBuffer::CreateFromByteArray(array_view<const uint8_t>(bytes, bytes + size_t(w) * h * 4));
    auto image = SoftwareBitmap::CreateCopyFromBuffer(buffer, BitmapPixelFormat::Bgra8, w, h, BitmapAlphaMode::Ignore);
    auto result = engine.RecognizeAsync(image).get();

    // For a crooked scan, boxes are given as if it were straight; turn them back around the center.
    double angle = result.TextAngle() ? result.TextAngle().Value() * 3.14159265358979 / 180 : 0;
    double sn = std::sin(angle), cs = std::cos(angle);

    for (auto const& line : result.Lines()) {
        if (!out.glyphs.empty()) {
            out.glyphs.push_back({U'\r'});
            out.glyphs.push_back({U'\n'});
        }
        bool first = true;
        for (auto const& word : line.Words()) {
            if (!first && spaces) out.glyphs.push_back({U' '});
            first = false;
            auto r = word.BoundingRect();
            hstring text = word.Text();
            std::u32string chars;
            for (size_t i = 0; i < text.size(); i++) {
                char32_t c = text[uint32_t(i)];
                if (c >= 0xD800 && c < 0xDC00 && i + 1 < text.size())
                    c = 0x10000 + ((c - 0xD800) << 10) + (text[uint32_t(++i)] - 0xDC00);
                chars += c;
            }
            // Windows reports a box per word; share it evenly between the characters.
            float cw = r.Width / (chars.empty() ? 1 : chars.size());
            for (size_t i = 0; i < chars.size(); i++) {
                double x = r.X + cw * (i + 0.5) - w / 2.0, y = r.Y + r.Height / 2.0 - h / 2.0;
                float cx = float(x * cs - y * sn + w / 2.0), cy = float(x * sn + y * cs + h / 2.0);
                out.glyphs.push_back({chars[i], cx - cw / 2, cy - r.Height / 2, cx + cw / 2, cy + r.Height / 2});
            }
        }
    }
    return out.HasText() ? OCR_OK : OCR_NOTHING;
} catch (...) {
    return OCR_FAILED;
}

void HandleOcr(Op op, Reader& in, Writer& out) {
    if (op != Op::Ocr) return;
    auto handle = in.Get<unsigned long long>();
    int w = in.Get<int>(), h = in.Get<int>();
    std::wstring language = in.Text(100);
    Pixels px(handle, size_t(w) * h * 4, false);
    TextLayer layer;
    ::OcrResult r = px.bits ? RecognizeText(px.bits, w, h, language, layer) : OCR_FAILED;
    if (layer.glyphs.size() > kMaxGlyphs) layer.glyphs.resize(kMaxGlyphs);
    out.Put(int(r));
    out.Put(DWORD(layer.glyphs.size()));
    for (auto& g : layer.glyphs) out.Box(g);
}
