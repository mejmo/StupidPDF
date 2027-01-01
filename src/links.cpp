#include "links.h"
#include <windows.h>
#include <cstring>
#include <cwchar>

static bool IsAlnum(wchar_t c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool IsHex(wchar_t c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static bool StartsWith(const std::wstring& s, const wchar_t* prefix) { return !_wcsnicmp(s.c_str(), prefix, wcslen(prefix)); }

// Percent-encodes everything that is not plainly part of an address. That covers quotes, which would end the
// argument of the program that opens the link, and invisible or direction-changing characters.
static std::wstring Encode(const std::wstring& s) {
    std::string utf8(s.size() * 3, '\0');
    utf8.resize(s.empty() ? 0 : WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), utf8.data(), int(utf8.size()), nullptr, nullptr));
    std::wstring out;
    for (size_t i = 0; i < utf8.size(); i++) {
        unsigned char c = utf8[i];
        bool keep = IsAlnum(c) || (c && strchr("-._~:/?#[]@!$&'()*+,;=", c)) ||
                    (c == '%' && i + 2 < utf8.size() && IsHex((unsigned char)utf8[i + 1]) && IsHex((unsigned char)utf8[i + 2]));
        if (keep) {
            out += wchar_t(c);
        } else {
            out += L'%';
            out += L"0123456789ABCDEF"[c >> 4];
            out += L"0123456789ABCDEF"[c & 15];
        }
    }
    return out;
}

// "domain" or "domain:port"; empty if it is anything else. A name before the domain, as in
// https://bank.com@evil.com, only ever misleads, so that is refused too.
static std::wstring CleanHost(std::wstring host) {
    std::wstring port;
    bool v6 = !host.empty() && host[0] == '[';
    size_t colon = host.rfind(':');
    if (colon != std::wstring::npos && (!v6 || (colon && host[colon - 1] == ']'))) {
        port = host.substr(colon);
        host.resize(colon);
        if (port.size() > 6) return {};
        for (size_t i = 1; i < port.size(); i++)
            if (port[i] < '0' || port[i] > '9') return {};
    }
    if (v6) {
        if (host.size() < 4 || host.size() > 47 || host.back() != ']') return {};
        for (size_t i = 1; i + 1 < host.size(); i++)
            if (!IsHex(host[i]) && host[i] != ':' && host[i] != '.') return {};
        return host + port;
    }
    bool ascii = true;
    for (wchar_t c : host) ascii &= c < 128;
    if (!ascii) {  // the xn-- form, so that lookalike letters can't pass for a known domain
        wchar_t buf[256];
        int n = host.size() > 253 ? 0 : IdnToAscii(0, host.data(), int(host.size()), buf, 255);
        host.assign(buf, n > 0 ? n : 0);
    }
    if (host.empty() || host.size() > 253) return {};
    for (wchar_t c : host)
        if (!IsAlnum(c) && c != '-' && c != '.' && c != '_') return {};
    return host + port;
}

// Where the part ends that has to stay visible: the domain, or the recipients of a mail.
static size_t DomainEnd(const std::wstring& url) {
    size_t end = StartsWith(url, L"mailto:") ? url.find('?') : url.find_first_of(L"/?#", url.find(L"://") + 3);
    return end == std::wstring::npos ? url.size() : end;
}

// Keeps only the fields of a mail that are harmless to fill in. Mail programs know others, which may add recipients
// unseen or attach files. A name in any other spelling is not one of these either. Expects an encoded address.
static std::wstring CleanMail(const std::wstring& mail) {
    size_t at = mail.find(L'?');
    std::wstring out = mail.substr(0, at);
    wchar_t before = L'?';
    while (at != std::wstring::npos) {
        size_t end = mail.find(L'&', at + 1);
        std::wstring field = mail.substr(at + 1, end == std::wstring::npos ? end : end - at - 1);
        at = end;
        bool body = StartsWith(field, L"body="), line = StartsWith(field, L"subject=") || StartsWith(field, L"cc=");
        for (size_t i = 0; line && i + 2 < field.size(); i++)  // a line break would start another field of the mail
            if (field[i] == '%' && field[i + 1] == '0' && wcschr(L"AaDd", field[i + 2])) line = false;
        if (!body && !line) continue;
        out += before + field;
        before = L'&';
    }
    return out;
}

std::wstring CleanUrl(const std::wstring& raw) {
    size_t from = 0, to = raw.size();
    while (from < to && raw[from] <= 32) from++;
    while (to > from && raw[to - 1] <= 32) to--;
    if (to - from > kMaxUrl) return {};
    std::wstring url = raw.substr(from, to - from), out;
    if (StartsWith(url, L"mailto:")) {
        out = L"mailto:" + CleanMail(Encode(url.substr(7)));
        if (DomainEnd(out) > 7 + 254) return {};
    } else if (StartsWith(url, L"http://") || StartsWith(url, L"https://")) {
        size_t start = url.find(L"://") + 3, end = DomainEnd(url);
        std::wstring host = CleanHost(url.substr(start, end - start));
        if (host.empty()) return {};
        out = (start == 8 ? L"https://" : L"http://") + host + Encode(url.substr(end));
    }
    return out.size() > kMaxUrl ? std::wstring() : out;
}

std::wstring ShortUrl(const std::wstring& url, size_t max) {
    size_t keep = DomainEnd(url);
    if (keep < max) keep = max;
    return url.size() <= keep ? url : url.substr(0, keep) + L"\x2026";
}

std::wstring LinkHint(const std::wstring& url) {
    std::wstring clean = CleanUrl(url);
    return clean.empty() ? L"This link is not opened: " + Encode(url.substr(0, 200)).substr(0, 80) : clean;
}
