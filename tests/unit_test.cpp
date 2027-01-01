// Tests of code that handles untrusted data, and of the sandbox itself. Opens no links and no PDFs.
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <sddl.h>
#include <userenv.h>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include "../src/links.h"
#include "../src/sandbox.h"
#include "../src/update.h"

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

    // Mails: only a subject, a text and a copy that is visible. Names are matched in any case, but not in disguise.
    IS(L"mailto:a@b.sk?attach=C:/x.txt&bcc=c@d.sk", L"mailto:a@b.sk");
    IS(L"mailto:a@b.sk?ATTACH=C:/x.txt&Subject=Hi&attachment=x&CC=c@d.sk&to=e@f.sk", L"mailto:a@b.sk?Subject=Hi&CC=c@d.sk");
    IS(L"mailto:a@b.sk?%61ttach=C:/x.txt&%73ubject=x&body=x", L"mailto:a@b.sk?body=x");
    IS(L"mailto:a@b.sk?body=one%0D%0Atwo&subject=x%0D%0ABcc:c@d.sk&cc=c@d.sk%0abcc:e@f.sk", L"mailto:a@b.sk?body=one%0D%0Atwo");
    IS(L"mailto:a@b.sk?subject=x\r\nBcc:c@d.sk&body=y", L"mailto:a@b.sk?body=y");
    IS(L"mailto:a@b.sk?subject&&=x& cc=c@d.sk&subject =x&?body=x", L"mailto:a@b.sk");
    IS(L"mailto:?subject=a%20b&body=", L"mailto:?subject=a%20b&body=");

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

// Whatever a sandbox that was taken over may send: nothing may be read out of bounds, and what gets through must be sane.
static void Protocol() {
    std::mt19937 rnd(1);
    int accepted = 0;
    for (int round = 0; round < 200000; round++) {
        Writer w;
        int kind = round % 4, n = int(rnd() % 4);
        w.Put(DWORD(rnd() % 8 ? n : rnd()));
        for (int i = 0; i < n; i++) {
            auto number = [&] { return rnd() % 3 ? int(rnd() % 40) - 5 : int(rnd()); };
            auto real = [&] { DWORD v = rnd(); float f; memcpy(&f, &v, 4); return rnd() % 2 ? f : float(int(rnd() % 2000) - 500); };
            auto box = [&] { w.Put(rnd() % 2 ? DWORD(65) : DWORD(rnd())); for (int k = 0; k < 4; k++) w.Put(real()); };
            auto target = [&] { w.Put(number()); w.Put(number()); w.Put(real()); w.Put(real()); };
            auto text = [&] { w.Text(std::wstring(rnd() % 30, L'x')); if (!(rnd() % 20)) w.Put(DWORD(rnd())); };
            if (kind == 0) { w.Put(real()); w.Put(real()); }
            if (kind == 1) box();
            if (kind == 2) { box(); target(); text(); }
            if (kind == 3) { w.Put(number()); target(); text(); text(); }
        }
        if (rnd() % 4 == 0) w.data.resize(rnd() % (w.data.size() + 1));
        std::vector<unsigned char> exact(w.data);  // without spare room, so that AddressSanitizer notices
        exact.shrink_to_fit();
        Reader in(exact);
        auto sane = [](float f) { return std::isfinite(f) && std::abs(f) <= 1e7f; };
        auto saneBox = [&](const Glyph& g) { return g.ch <= 0x10FFFF && sane(g.l) && sane(g.t) && sane(g.r) && sane(g.b); };
        auto saneTarget = [&](const Target& t) { return t.page >= -1 && t.page < 10 && sane(t.x) && sane(t.y); };
        bool ok = true;
        std::vector<PageSize> sizes;
        TextLayer layer;
        std::vector<Link> links;
        std::vector<OutlineItem> items;
        if (kind == 0 && ReadSizes(in, 10, sizes)) { accepted++; for (auto& s : sizes) ok &= s.w >= 1 && s.h >= 1 && s.w <= 200000 && s.h <= 200000; }
        if (kind == 1 && ReadText(in, layer)) { accepted++; for (auto& g : layer.glyphs) ok &= saneBox(g); }
        if (kind == 2 && ReadLinks(in, 10, links)) { accepted++; for (auto& k : links) ok &= saneBox(k.box) && saneTarget(k.to); }
        if (kind == 3 && ReadOutline(in, 10, items)) {
            accepted++;
            int last = -1;
            for (auto& o : items) { ok &= saneTarget(o.to) && o.level >= 0 && o.level <= last + 1; last = o.level; }
        }
        Check(ok, "reply is made sane");
    }
    Check(accepted > 10000, "some replies are accepted");
    for (size_t n : {kMaxGlyphs + 1, size_t(0xFFFFFFFF)}) {
        Writer w;
        w.Put(DWORD(n));
        TextLayer layer;
        Reader in(w.data);
        Check(!ReadText(in, layer), "a count that doesn't fit is refused");
    }
}

// ---- what a process in the sandbox can reach ----

static const char* const kTries[] = {"read the user's file", "list the user's folder", "write next to it", "write to a handle for reading", "read the user's registry",
                                     "write the user's registry", "connect to this computer", "start a program", "open the window's process", "use 3 GB", "read the clipboard",
                                     "open another sandbox", "open another sandbox's first thread", "open another sandbox's later thread", "see the screen",
                                     "leave a file behind", "leave something in the registry"};
constexpr int kTryCount = int(std::size(kTries)), kScreen = 14;

// Another sandbox, and the places Windows gives to a container.
struct Others {
    DWORD process, threads[2];
    unsigned long long secret;
    std::wstring folder, key;
};
static char g_secret[] = "contents of another document";

static bool CopyScreen() {
    HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, 50, 50);
    HGDIOBJ old = SelectObject(mem, bmp);
    bool ok = screen && bmp && BitBlt(mem, 0, 0, 50, 50, screen, 0, 0, SRCCOPY);
    DWORD e = GetLastError();
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    if (screen) ReleaseDC(nullptr, screen);
    SetLastError(e);
    return ok;
}

// From where this process is, or by moving to the user's desktop.
static DWORD WINAPI SeeScreen(void*) {
    SetLastError(0);
    if (CopyScreen()) return 0;
    DWORD e = GetLastError();
    HDESK user = OpenDesktopW(L"Default", 0, FALSE, DESKTOP_READOBJECTS | DESKTOP_CREATEWINDOW | DESKTOP_WRITEOBJECTS);
    if (!user) user = OpenDesktopW(L"Default", 0, FALSE, DESKTOP_READOBJECTS);
    if (user && SetThreadDesktop(user) && CopyScreen()) return 0;
    return e ? e : 1;
}

// Windows error of each attempt; 0: it worked.
static void Try(const std::wstring& file, HANDLE readOnly, int port, DWORD parent, const Others& o, bool dangerous, DWORD* got) {
    auto error = [](bool ok) { DWORD e = GetLastError(); return ok ? 0 : e ? e : 1; };
    DWORD n;
    char c;
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, 7, nullptr, OPEN_EXISTING, 0, nullptr);
    got[0] = h == INVALID_HANDLE_VALUE ? GetLastError() : error(ReadFile(h, &c, 1, &n, nullptr));
    WIN32_FIND_DATAW fd;
    got[1] = error(FindFirstFileW((file + L"*").c_str(), &fd) != INVALID_HANDLE_VALUE);
    got[2] = error(CreateFileW((file + L".new").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr) != INVALID_HANDLE_VALUE);
    got[3] = error(WriteFile(readOnly, "x", 1, &n, nullptr));
    HKEY key;
    got[4] = RegOpenKeyExW(HKEY_CURRENT_USER, L"Software", 0, KEY_READ, &key);
    got[5] = RegOpenKeyExW(HKEY_CURRENT_USER, L"Software", 0, KEY_SET_VALUE, &key);
    WSADATA wd;
    if (int e = WSAStartup(0x202, &wd)) {
        got[6] = e;
    } else {
        SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(u_short(port));
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        DWORD none = s == INVALID_SOCKET ? WSAGetLastError() : 0;
        u_long on = 1;
        ioctlsocket(s, FIONBIO, &on);  // a container's attempts may be left without an answer
        connect(s, reinterpret_cast<sockaddr*>(&to), sizeof to);
        fd_set done;
        FD_ZERO(&done);
        FD_SET(s, &done);
        timeval second{1, 0};
        got[6] = none ? none : select(0, nullptr, &done, nullptr, &second) == 1 ? 0 : WSAETIMEDOUT;
    }
    wchar_t command[] = L"C:\\Windows\\System32\\whoami.exe";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi;
    got[7] = error(CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));
    got[8] = error(OpenProcess(PROCESS_VM_READ, FALSE, parent) != nullptr);
    void* p = VirtualAlloc(nullptr, size_t(3) << 30, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    got[9] = error(p != nullptr);
    if (p) VirtualFree(p, 0, MEM_RELEASE);
    // Not the contents, just whether it could be had. Left out on the outside, as another program may be using it.
    got[10] = dangerous ? error(OpenClipboard(nullptr) && GetClipboardData(CF_UNICODETEXT)) : 0;
    SIZE_T read;
    HANDLE other = OpenProcess(PROCESS_VM_READ, FALSE, o.process);
    got[11] = error(other && ReadProcessMemory(other, reinterpret_cast<void*>(o.secret), &c, 1, &read));
    for (int i = 0; i < 2; i++) got[12 + i] = error(OpenThread(THREAD_SET_CONTEXT, FALSE, o.threads[i]) != nullptr);
    HANDLE looking = CreateThread(nullptr, 0, SeeScreen, nullptr, 0, nullptr);  // only a new thread can change desktops
    got[kScreen] = ERROR_GEN_FAILURE;
    if (looking && !WaitForSingleObject(looking, 10000)) GetExitCodeThread(looking, &got[kScreen]);
    got[15] = ERROR_GEN_FAILURE;
    for (const wchar_t* name : {L"\\left.txt", L"\\Temp\\left.txt"}) {
        HANDLE left = CreateFileW((o.folder + name).c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (got[15]) got[15] = error(left != INVALID_HANDLE_VALUE);
        if (left != INVALID_HANDLE_VALUE) CloseHandle(left);
    }
    got[16] = RegCreateKeyExW(HKEY_CURRENT_USER, (o.key + L"\\left").c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
    if (!got[16]) {
        RegCloseKey(key);
        RegDeleteKeyW(HKEY_CURRENT_USER, (o.key + L"\\left").c_str());
    }
}

static DWORD g_later;  // id of a thread that wasn't there from the start
DWORD StartProbe() {
    HANDLE h = CreateThread(nullptr, 0, [](void*) -> DWORD { Sleep(INFINITE); return 0; }, nullptr, 0, &g_later);
    if (!h) return GetLastError();
    CloseHandle(h);
    return 0;
}
void HandleProbe(Op op, Reader& in, Writer& out) {
    if (op == Op::Open) {  // as the other sandbox
        out.Put(reinterpret_cast<unsigned long long>(g_secret));
        out.Put(GetCurrentThreadId());
        out.Put(g_later);
        return;
    }
    std::wstring file = in.Text(1000);
    HANDLE h = HANDLE(in.Get<unsigned long long>());
    int port = in.Get<int>();
    DWORD parent = in.Get<DWORD>();
    Others o;
    o.process = in.Get<DWORD>();
    o.threads[0] = in.Get<DWORD>();
    o.threads[1] = in.Get<DWORD>();
    o.secret = in.Get<unsigned long long>();
    o.folder = in.Text(1000);
    o.key = in.Text(1000);
    DWORD got[kTryCount];
    Try(file, h, port, parent, o, true, got);
    for (DWORD e : got) out.Put(e);
}

static void Confinement() {
    wchar_t dir[MAX_PATH], file[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    GetTempFileNameW(dir, L"spd", 0, file);
    HANDLE h = CreateFileW(file, GENERIC_READ | GENERIC_WRITE, 7, nullptr, OPEN_EXISTING, 0, nullptr);
    DWORD n;
    WriteFile(h, "secret", 6, &n, nullptr);
    WSADATA wd;
    WSAStartup(0x202, &wd);
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof at;
    bind(s, reinterpret_cast<sockaddr*>(&at), sizeof at);
    listen(s, 5);
    getsockname(s, reinterpret_cast<sockaddr*>(&at), &len);
    int port = ntohs(at.sin_port);

    Sandbox other(Sandbox::Probe);
    Others o{};
    try {
        auto reply = other.Call(Op::Open, {}, [](double ms) { return 20000 - ms; });
        Reader in(reply);
        o.secret = in.Get<unsigned long long>();
        o.threads[0] = in.Get<DWORD>();
        o.threads[1] = in.Get<DWORD>();
        o.process = other.Id();
    } catch (const Lost& l) {
        Check(false, "another sandbox works", L"error " + std::to_wstring(l.code));
    }
    PSID sid = nullptr;
    LPWSTR text = nullptr;
    PWSTR folder = nullptr;
    if (SUCCEEDED(DeriveAppContainerSidFromAppContainerName(L"StupidPDF.Sandbox", &sid)) && ConvertSidToStringSidW(sid, &text) &&
        SUCCEEDED(GetAppContainerFolderPath(text, &folder))) o.folder = folder;
    o.key = L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppContainer\\Storage\\stupidpdf.sandbox";

    DWORD outside[kTryCount];  // to know that the attempts are any good
    Try(file, h, port, GetCurrentProcessId(), o, false, outside);
    bool screen = !outside[kScreen];
    if (!screen) printf("SKIPPED \"see the screen\": it can't be seen from outside the sandbox either (error %lu). Is it locked or disconnected?\n", outside[kScreen]);
    for (int i = 0; i < kTryCount; i++) if (i != kScreen) Check(!outside[i], (std::string("works without a sandbox: ") + kTries[i]).c_str(), std::to_wstring(outside[i]));
    for (auto role : {Sandbox::Probe, Sandbox::ProbeOcr}) try {
        Sandbox box(role);
        Writer w;
        w.Text(file);
        w.Put(box.Give(h, FILE_READ_DATA | SYNCHRONIZE));
        w.Put(port);
        w.Put(GetCurrentProcessId());
        w.Put(o.process);
        w.Put(o.threads[0]);
        w.Put(o.threads[1]);
        w.Put(o.secret);
        w.Text(o.folder);
        w.Text(o.key);
        auto reply = box.Call(Op::Hello, w, [](double ms) { return 20000 - ms; });
        Reader in(reply);
        for (const char* what : kTries) {
            DWORD e = in.Get<DWORD>();
            if (what == kTries[kScreen] && !screen) continue;
            if (role == Sandbox::ProbeOcr && what == kTries[4]) {  // a known exception, see Sandbox::Start
                printf("     OCR sandbox CAN %s\n", what);
                continue;
            }
            Check(in.ok && e, (std::string("the sandbox was able to ") + what).c_str());
            printf("     %s sandbox can't %s: error %lu\n", role == Sandbox::Probe ? "PDF" : "OCR", what, e);
        }
        // One that is stuck gets ended, and the next call starts another.
        DWORD first = box.Id();
        bool slow = false;
        try { box.Call(Op::Hello, {}, [](double) { return -1.0; }); } catch (const Lost& l) { slow = l.why == Lost::SLOW; }
        Check(slow && !box.Running(), "ended when out of patience");
        box.WaitReady();
        Check(box.Running() && box.Id() != first, "starts again");
    } catch (const Lost& l) {
        Check(false, "the sandbox works", L"reason " + std::to_wstring(l.why) + L", error " + std::to_wstring(l.code));
    }
    closesocket(s);
    CloseHandle(h);
    DeleteFileW(file);
}

// The answer to "is there a newer version" comes from the network.
static void Versions() {
    const std::wstring at = L"https://github.com/mejmo/StupidPDF/releases/tag/v";
    Check(ParseRelease(at + L"1.4.0") == 1004000 && VersionName(1004000) == L"1.4.0", "a release");
    Check(ParseVersion(L"1.10.0") > ParseVersion(L"1.9.9") && ParseVersion(L"2.0.0") > ParseVersion(L"1.999.999"), "order");
    for (const std::wstring& s : std::initializer_list<std::wstring>{L"", at, at + L"1", at + L"1.4", at + L"1.4.", at + L"1..0", at + L"1.4.0.1", at + L"1.4.0-beta",
             at + L"1.4.0/", at + L"1.4.0 ", at + L"-1.4.0", at + L"1.4.9999", at + L"99999999999.0.0", L"http" + at.substr(5) + L"1.4.0",
             L"https://github.com.evil.com/mejmo/StupidPDF/releases/tag/v1.4.0", L"https://github.com/other/StupidPDF/releases/tag/v9.0.0"})
        Check(!ParseRelease(s), "not a release", s);
}

int main() {
    if (int r = SandboxMain(); r >= 0) return r;
    Links();
    Protocol();
    Versions();
#ifndef SANDBOX_UNCONFINED
    Confinement();
#endif
    if (failed) printf("%d failed\n", failed);
    else printf("ok   unit tests\n");
    return failed != 0;
}
