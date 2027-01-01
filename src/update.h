// Finds out whether there is a newer release on GitHub. Nothing is downloaded or installed.
#pragma once
#include <windows.h>
#include <string>

extern const wchar_t kReleasePage[];

// A version as one number that can be compared, 0 if it isn't one: "1.4.0"
int ParseVersion(const std::wstring& s);
std::wstring VersionName(int version);
// The version in the address of a release, which comes from the network. 0 unless it is exactly as expected.
int ParseRelease(const std::wstring& url);

// Asks in the background, then posts msg with the latest version in wParam (0: no answer) and lParam as given.
void AskForUpdate(HWND window, UINT msg, LPARAM lParam);
