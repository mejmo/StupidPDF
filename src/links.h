// Addresses found in PDFs. They are written by whoever made the file, so nothing in them is trusted.
#pragma once
#include <string>

constexpr size_t kMaxUrl = 8192;  // characters; longer addresses are not opened

// The address in the only form that may be handed to Windows, and that is shown to the user: plain ASCII
// without quotes, spaces or backslashes. Empty if it must not be opened.
std::wstring CleanUrl(const std::wstring& url);

// Shortens a cleaned address to about max characters, but never hides any part of its domain.
std::wstring ShortUrl(const std::wstring& url, size_t max);

// What to show while the mouse is over a link: the cleaned address, or that it is not opened.
std::wstring LinkHint(const std::wstring& url);
