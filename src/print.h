// The Windows Print dialog, extended with page layout options, and the arithmetic of laying out sheets.
#pragma once
#include <windows.h>
#include <string>
#include <vector>
#include "engine.h"

enum PrintOrientation { ORIENT_AUTO, ORIENT_PORTRAIT, ORIENT_LANDSCAPE };

struct PrintJob {
    HDC dc = nullptr;            // StartDoc has been called; whoever prints the job ends and deletes it
    std::vector<BYTE> devmode;
    std::vector<int> pages;      // 0-based, in printing order
    int perSheet = 1;
    PrintOrientation orientation = ORIENT_AUTO;
    bool gray = false;
    bool actualSize = false;
    int copies = 1;
    bool collate = true;
    DWORD error = 0;             // Windows' reason, when the dialog returns PRINTDLG_FAILED

    DEVMODEW* Mode() { return reinterpret_cast<DEVMODEW*>(devmode.data()); }
};

enum PrintDialogResult { PRINTDLG_CANCEL, PRINTDLG_START, PRINTDLG_FAILED };
PrintDialogResult ShowPrintDialog(HWND owner, HINSTANCE inst, const std::wstring& title, int pageCount, int currentPage, PrintJob& job);

// "1-3, 5, 8-" -> 0-based pages. False if it makes no sense or a page doesn't exist.
bool ParsePages(const std::wstring& text, int pageCount, std::vector<int>& out);

struct SheetPlan { bool landscape; int cols, rows; };
// Picks the sheet orientation and grid that show the page largest. w, h: printable area as it is now.
SheetPlan PlanSheet(int perSheet, PrintOrientation orientation, PageSize page, bool landscapeNow, double w, double h);
