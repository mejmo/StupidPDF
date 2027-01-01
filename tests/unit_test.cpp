// Tests of code that handles untrusted data and needs neither a window nor PDFium. Opens nothing.
#include <windows.h>
#include <shellapi.h>
#include <cstdio>
#include <string>
#include "../src/links.h"

static int failed;
static void Check(bool ok, const char* what, const std::wstring& got = {}) {
    if (ok) return;
    failed++;
    printf("FAIL %s  got: ", what);
    for (wchar_t c : got) printf(c >= 32 && c < 127 ? "%c" : "\\u%04X", c);
    printf("\n");
}
#define IS(in, want) Check(CleanUrl(in) == want, #in, CleanUrl(in))

static void Links() {
    // Ordinary addresses stay as they are.
    for (const wchar_t* s : {L"https://example.com", L"http://example.com:8080/a/b.html?x=1&y=[2]#top", L"https://example.com/a%20b",
                             L"mailto:a@b.sk?subject=Hi%20there&cc=c@d.sk", L"http://127.0.0.1:8123/clicked", L"http://[::1]:80/", L"https://example.com/it's_(x)"})
        Check(CleanUrl(s) == s, "unchanged", CleanUrl(s));
    IS(L"  HTTPS://Example.com/\r\n", L"https://Example.com/");
    IS(L"https://example.com/100%", L"https://example.com/100%25");
    IS(L"https://example.com/\x017E", L"https://example.com/%C5%BE");
    IS(L"https://b\x00FC" L"cher.de/", L"https://xn--bcher-kva.de/");

    // Adding parameters to the program that opens the link.
    IS(L"mailto:a@b.sk\" /parameter \"x", L"mailto:a@b.sk%22%20/parameter%20%22x");
    IS(L"https://example.com/\" --flag \"", L"https://example.com/%22%20--flag%20%22");
    IS(L"https://example.com/a\\b<c>\t\x01", L"https://example.com/a%5Cb%3Cc%3E");
    for (const wchar_t* s : {L"mailto:a@b.sk\" /parameter \"x", L"https://example.com/\\\" a \\\\\" b",
                             L"https://example.com/a b\tc\nd\x00A0\x3000" L"e", L"http://example.com?\" x"}) {
        int n = 0;
        std::wstring line = L"\"C:\\x\\app.exe\" \"" + CleanUrl(s) + L"\"";
        LPWSTR* v = CommandLineToArgvW(line.c_str(), &n);
        Check(!CleanUrl(s).empty() && n == 2 && v[1] == CleanUrl(s), "stays one argument", line);
        LocalFree(v);
    }

    // Every character there is, in the path, the domain, a mail and the scheme: only harmless ASCII may come out.
    for (unsigned c = 1; c < 0x10000; c++)
        for (const wchar_t* before : {L"https://example.com/", L"https://exam", L"mailto:a", L"http"})
            for (wchar_t o : CleanUrl(before + std::wstring(1, wchar_t(c)) + L"ple.com/x"))
                if (o <= 32 || o >= 127 || wcschr(L"\"\\<>^`{|}", o)) Check(false, "only plain ASCII", {wchar_t(c), o});
    IS(L"https://example.com/\x200E\x202Egpj.exe\x2069", L"https://example.com/%E2%80%8E%E2%80%AEgpj.exe%E2%81%A9");

    // Other schemes, and addresses whose domain is not what it seems.
    std::wstring a254(254, L'a');
    for (const std::wstring& s : std::initializer_list<std::wstring>{
             L"", L"file:///C:/x", L"javascript:alert(1)", L"made-up-scheme:x", L"\\\\server\\share", L"C:\\x.exe", L"https:example.com", L"https://",
             L"https:///example.com", L"https://bank.com@evil.com/", L"https://evil.com\\@bank.com/", L"https://evil.com\\.bank.com", L"https://a b.com/",
             L"https://a\"b.com/", L"https://example.com:80x/", L"https://ex%61mple.com/", L"https://[::1/", L"https://[x]/", L"https://a\x202E.com/",
             L"\x200Bhttps://a.com", L"https://" + a254 + L"/", L"https://example.com/" + std::wstring(kMaxUrl, L'a'),
             L"https://example.com/" + std::wstring(kMaxUrl / 2, L' ') + L"a", L"mailto:" + a254 + L"@b.sk"})
        Check(CleanUrl(s).empty(), "refused", CleanUrl(s));

    // What is shown is what would be opened, and always with the whole domain.
    for (const wchar_t* s : {L"https://example.com/\x202Ex", L"mailto:a@b.sk\" /p", L"https://example.com"})
        Check(LinkHint(s) == CleanUrl(s), "hint is the address", LinkHint(s));
    std::wstring blocked = LinkHint(L"file:///C:/\x202E\n");
    Check(blocked == L"This link is not opened: file:///C:/%E2%80%AE%0A", "blocked hint", blocked);
    std::wstring deep = L"https://bank.com." + std::wstring(200, L'a') + L".evil.com";
    Check(ShortUrl(deep + L"/path", 50) == deep + L"\x2026", "domain is never cut", ShortUrl(deep + L"/path", 50));
    Check(ShortUrl(L"https://a.com/12345", 15) == L"https://a.com/1\x2026", "long path is cut", ShortUrl(L"https://a.com/12345", 15));
    Check(ShortUrl(L"https://a.com/12345", 100) == L"https://a.com/12345", "short one is not");
}

int main() {
    Links();
    if (failed) printf("%d failed\n", failed);
    else printf("ok   unit tests\n");
    return failed != 0;
}
