# StupidPDF

A fast PDF viewer for Windows 10/11 (x64). It shows and prints PDFs, finds and copies text. That's all.

| Keys | |
|---|---|
| Ctrl+O, or drop a file | Open |
| Wheel, arrows, PgUp/PgDn, Space, Home/End | Move around |
| Left / Right | Previous / next page |
| Ctrl+G | Go to page |
| Ctrl+wheel, Ctrl+plus/minus | Zoom |
| Ctrl+0 / Ctrl+1 / Ctrl+2 | 100% / fit width / fit page |
| Middle-button drag | Pan |
| Drag, double-click, Shift+click, Ctrl+A | Select text |
| Ctrl+C | Copy |
| Ctrl+F, then Enter / Shift+Enter or F3 / Shift+F3 | Find text, next / previous (ignores case, accents and line breaks) |
| Ctrl+R | Recognize text on a scanned page (right-click to choose the language) |
| Ctrl+P | Print: page ranges, several pages per sheet, orientation, grayscale, paper size |
| F5 | Reload the file |
| F11, Esc | Full screen |
| Ctrl+W | Close |

## Build

Run `build.ps1`. It needs the Visual Studio 2022 C++ tools, CMake and Inno Setup 6, and creates the
installer in `dist\`.

`StupidPDF.exe --bench out.txt file.pdf` appends the milliseconds from process start to the first
fully drawn page, then quits.

## How it works

- `src/main.cpp`: window, layout, selection. Plain Win32.
- `src/engine.cpp`: one worker thread that owns PDFium, rendering what is visible first.
- `src/print.cpp`: Windows' Print dialog extended with layout options; sheets are laid out here, so they
  work with any printer.
- `src/ocr.cpp`: text recognition built into Windows, offline.
- `third_party/pdfium`: [PDFium](https://github.com/bblanchon/pdfium-binaries) chromium/8244, without
  JavaScript. PDFs are untrusted input, so replace this folder with a newer release now and then.
