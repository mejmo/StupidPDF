#include "settings.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cwchar>

const wchar_t kRegKey[] = L"Software\\StupidPDF";
static const size_t kMaxRecents = 30;

// One line of a multi-string per file: page|x|y|zoom|fit|rotation|outline|path
std::vector<Recent> LoadRecents() {
    std::vector<Recent> out;
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kRegKey, L"Recent", RRF_RT_REG_MULTI_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS) return out;
    std::vector<wchar_t> buf(size / sizeof(wchar_t) + 2);
    if (RegGetValueW(HKEY_CURRENT_USER, kRegKey, L"Recent", RRF_RT_REG_MULTI_SZ, nullptr, buf.data(), &size) != ERROR_SUCCESS) return out;
    for (const wchar_t* p = buf.data(); *p; p += wcslen(p) + 1) {
        Recent r;
        int outline = 0, used = 0;
        if (swscanf_s(p, L"%d|%lf|%lf|%lf|%d|%d|%d|%n", &r.page, &r.x, &r.y, &r.zoom, &r.fit, &r.rotation, &outline, &used) != 7 || !used) continue;
        if (!std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.zoom) || r.page < 0) continue;
        r.fit = (std::max)(0, (std::min)(r.fit, 3));
        r.rotation &= 3;
        r.outline = outline != 0;
        r.path = p + used;
        if (!r.path.empty()) out.push_back(r);
    }
    return out;
}

static void Save(const std::vector<Recent>& list) {
    std::wstring all;
    for (size_t i = 0; i < list.size() && i < kMaxRecents; i++) {
        const Recent& r = list[i];
        wchar_t s[200];
        swprintf_s(s, L"%d|%.1f|%.1f|%.4f|%d|%d|%d|", r.page, r.x, r.y, r.zoom, r.fit, r.rotation, int(r.outline));
        all += s + r.path;
        all += L'\0';
    }
    all += L'\0';
    RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, L"Recent", REG_MULTI_SZ, all.data(), DWORD(all.size() * sizeof(wchar_t)));
}

static std::vector<Recent> Without(const std::wstring& path) {
    auto list = LoadRecents();  // read again each time, as other windows change it too
    list.erase(std::remove_if(list.begin(), list.end(), [&](const Recent& r) { return !_wcsicmp(r.path.c_str(), path.c_str()); }), list.end());
    return list;
}

void SaveRecent(const Recent& r) {
    auto list = Without(r.path);
    list.insert(list.begin(), r);
    Save(list);
}

void RemoveRecent(const std::wstring& path) { Save(Without(path)); }

void ClearRecents() { RegDeleteKeyValueW(HKEY_CURRENT_USER, kRegKey, L"Recent"); }

int GetSetting(const wchar_t* name, int fallback) {
    DWORD v = 0, size = sizeof v;
    return RegGetValueW(HKEY_CURRENT_USER, kRegKey, name, RRF_RT_REG_DWORD, nullptr, &v, &size) == ERROR_SUCCESS ? int(v) : fallback;
}

void SetSetting(const wchar_t* name, int value) {
    DWORD v = value;
    RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, name, REG_DWORD, &v, sizeof v);
}
