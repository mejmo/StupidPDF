#include "update.h"
#include <winhttp.h>
#include <thread>

#define REPOSITORY L"/mejmo/StupidPDF"
const wchar_t kReleasePage[] = L"https://github.com" REPOSITORY L"/releases/latest";
static const wchar_t kRelease[] = L"https://github.com" REPOSITORY L"/releases/tag/v";

int ParseVersion(const std::wstring& s) {
    int parts[3] = {}, n = 0, digits = 0;
    for (wchar_t c : s) {
        if (c == L'.') {
            if (!digits || ++n > 2) return 0;
            digits = 0;
        } else {
            if (c < L'0' || c > L'9' || ++digits > 3) return 0;
            parts[n] = parts[n] * 10 + (c - L'0');
        }
    }
    return n == 2 && digits ? parts[0] * 1000000 + parts[1] * 1000 + parts[2] : 0;
}

std::wstring VersionName(int v) {
    return std::to_wstring(v / 1000000) + L"." + std::to_wstring(v / 1000 % 1000) + L"." + std::to_wstring(v % 1000);
}

int ParseRelease(const std::wstring& url) {
    const size_t n = _countof(kRelease) - 1;
    return url.compare(0, n, kRelease) ? 0 : ParseVersion(url.substr(n));
}

// GitHub answers with a redirect to the newest release. Its address is all that is looked at.
static int Latest() {
    int version = 0;
    HINTERNET session = WinHttpOpen(L"StupidPDF", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
    if (!session) return 0;
    WinHttpSetTimeouts(session, 10000, 10000, 10000, 10000);
    HINTERNET server = WinHttpConnect(session, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET request = server ? WinHttpOpenRequest(server, L"HEAD", REPOSITORY L"/releases/latest", nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE) : nullptr;
    if (request) {
        DWORD off = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
        wchar_t url[300] = L"";
        DWORD size = sizeof url - sizeof(wchar_t);
        if (WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off) &&
            WinHttpSendRequest(request, nullptr, 0, nullptr, 0, 0, 0) && WinHttpReceiveResponse(request, nullptr) &&
            WinHttpQueryHeaders(request, WINHTTP_QUERY_LOCATION, nullptr, url, &size, nullptr))
            version = ParseRelease(url);
        WinHttpCloseHandle(request);
    }
    if (server) WinHttpCloseHandle(server);
    WinHttpCloseHandle(session);
    return version;
}

void AskForUpdate(HWND window, UINT msg, LPARAM lParam) {
    std::thread([=] { PostMessageW(window, msg, WPARAM(Latest()), lParam); }).detach();
}
