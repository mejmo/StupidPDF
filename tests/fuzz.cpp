// Opens damaged copies of PDFs with the real engine, sandbox included, and asks for everything the window would: pages, text, links,
// contents, search and copying. Passes if the sandbox never crashed.
// Usage: fuzz <seconds> <random seed> <folder for its files> a.pdf b.pdf ...     Build with -DASAN=ON to find more.
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <random>
#include "../src/sandbox.h"

static std::mt19937 rnd;
static size_t Below(size_t n) { return n ? rnd() % n : 0; }

static void Damage(std::string& s) {
    static const char* words[] = {"0", "-1", "65536", "2147483647", "-2147483648", "4294967296", "1e38", "0.00001", "null", "[", "]", "<<", ">>", "R", "endstream"};
    for (size_t n = 1 + Below(12); n && !s.empty(); n--) {
        size_t at = Below(s.size()), len = (std::min)(s.size() - at, 1 + Below(64));
        switch (Below(6)) {
            case 0: s[at] = char(rnd()); break;
            case 1: s[at] ^= 1 << Below(8); break;
            case 2: s.erase(at, len); break;
            case 3: s.insert(at, s.substr(Below(s.size()), len)); break;
            case 4: {  // another number or word in place of a number
                size_t d = s.find_first_of("0123456789", at);
                if (d == std::string::npos) break;
                size_t e = d;
                while (e < s.size() && isdigit((unsigned char)s[e])) e++;
                s.replace(d, e - d, words[Below(std::size(words))]);
                break;
            }
            case 5: if (!Below(20)) s.resize(at); break;
        }
    }
}

static bool Wait(HWND w, UINT what, DWORD ms, WPARAM* result = nullptr) {
    for (ULONGLONG end = GetTickCount64() + ms;;) {
        MSG m;
        while (PeekMessageW(&m, w, 0, 0, PM_REMOVE)) {
            if (m.message == WM_ENG_COPIED) delete reinterpret_cast<std::wstring*>(m.lParam);
            if (m.message == what) {
                if (result) *result = m.wParam;
                return true;
            }
        }
        ULONGLONG now = GetTickCount64();
        if (now >= end) return false;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, DWORD(end - now), QS_ALLINPUT);
    }
}

int main(int argc, char** argv) {
    if (int r = SandboxMain(); r >= 0) return r;
    if (argc < 5) return 2;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    rnd.seed(atoi(argv[2]));
    std::vector<std::string> seeds;
    for (int i = 4; i < argc; i++) {
        std::ifstream f(argv[i], std::ios::binary);
        seeds.emplace_back(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    HWND w = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    Engine eng;
    eng.Start(w);
    int files = 0, opened = 0, slow = 0, hung = 0;
    for (ULONGLONG end = GetTickCount64() + 1000ull * atoi(argv[1]); GetTickCount64() < end; files++) {
        std::string s = seeds[files % seeds.size()];
        if (files >= int(seeds.size())) Damage(s);  // the first ones as they are, to see that this works at all
        // The last two stay after a crash, to look into.
        std::string file = std::string(argv[3]) + "\\fuzz" + argv[2] + (files % 2 ? "b.pdf" : "a.pdf");
        std::ofstream(file, std::ios::binary).write(s.data(), s.size());
        eng.Open(std::wstring(file.begin(), file.end()), "");
        WPARAM r = OPEN_BAD;
        if (!Wait(w, WM_ENG_OPENED, 40000, &r)) { printf("stuck before opening %s\n", file.c_str()); fflush(stdout); TerminateProcess(GetCurrentProcess(), 3); }
        if (r == OPEN_SLOW) { hung++; continue; }
        if (r > OPEN_BAD) { printf("opening %s: result %d, error %lx\n", file.c_str(), int(r), eng.LastError()); fflush(stdout); TerminateProcess(GetCurrentProcess(), 5); }
        if (r != OPEN_OK) continue;
        opened++;
        int n = int(eng.Sizes().size()), page = int(Below(n));
        bool dark = Below(2);
        int rotation = int(Below(4));
        eng.LoadOutline();
        eng.SetWants({{page, false, false, 300, 400, {0, 0, 300, 400}, {0, 0, 300, 400}, rotation, dark}}, {page}, page);
        if (!Wait(w, WM_ENG_TEXT, 2000)) slow++;
        if (auto links = eng.Links(page))
            for (auto& k : *links)
                if (k.to.page >= 0) { eng.GoTo(k.to); break; }
        eng.Search(L"e", page);
        eng.Copy({0, 0}, {(std::min)(n, 3) - 1, 1000});
        Wait(w, WM_ENG_COPIED, 300);
        if (eng.Sizes().empty()) {  // what the window would see as a crash
            printf("crash in %s, error %lx\n", file.c_str(), eng.LastError());
            fflush(stdout);
            TerminateProcess(GetCurrentProcess(), 5);
        }
    }
    for (const char* x : {"a.pdf", "b.pdf"}) DeleteFileA((std::string(argv[3]) + "\\fuzz" + argv[2] + x).c_str());
    printf("%d files, %d of them opened, %d slow, %d too slow to open\n", files, opened, slow, hung);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), opened >= int(seeds.size()) ? 0 : 4);
}
