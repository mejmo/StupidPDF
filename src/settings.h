// What is remembered between runs, in HKCU\Software\StupidPDF.
#pragma once
#include <string>
#include <vector>

extern const wchar_t kRegKey[];

// A recently opened file and how it was being read.
struct Recent {
    std::wstring path;
    int page = 0;
    double x = 0, y = 0;  // the point of the page at the top center of the window
    double zoom = 1;
    int fit = 0;
    int rotation = 0;
    bool outline = false;
};

std::vector<Recent> LoadRecents();  // newest first
void SaveRecent(const Recent& r);   // moves it to the front
void RemoveRecent(const std::wstring& path);
void ClearRecents();

int GetSetting(const wchar_t* name, int fallback);
void SetSetting(const wchar_t* name, int value);
