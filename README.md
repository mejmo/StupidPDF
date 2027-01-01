<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/logo-dark.png">
    <img src="docs/logo-light.png" alt="StupidPDF" width="420">
  </picture>
</p>

<h2 align="center">⚡ Opens a PDF in about 60 milliseconds</h2>

<p align="center">
  A PDF viewer for Windows in pure C++, built with security in mind. No accounts, no editing, no nonsense.<br>
  <a href="https://github.com/mejmo/StupidPDF/releases/latest"><b>Download</b></a> ·
  <a href="https://mejmo.github.io/StupidPDF/">Website</a>
</p>

<p align="center">
  <a href="https://github.com/mejmo/StupidPDF/actions/workflows/build.yml"><img src="https://github.com/mejmo/StupidPDF/actions/workflows/build.yml/badge.svg?branch=main" alt="Build"></a>
  <a href="https://github.com/mejmo/StupidPDF/releases/latest"><img src="https://img.shields.io/github/v/release/mejmo/StupidPDF" alt="Latest release"></a>
  <img src="https://img.shields.io/badge/Windows-10%20%7C%2011-0078d4" alt="Windows 10 and 11">
  <img src="https://img.shields.io/badge/pure-C%2B%2B20-00599c" alt="Pure C++20">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache%202.0-blue" alt="Apache 2.0 license"></a>
</p>

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/screenshot-dark.png">
    <img src="docs/screenshot-light.png" alt="StupidPDF showing a document with its table of contents" width="860">
  </picture>
</p>

- **Fast**: a 1,000-page book opens as quickly as a letter
- **Finds and copies text**, ignoring case and accents
- **Reads scans**: OCR for a page or the whole document, offline. The button turns red when a page needs it
- **Gets around**: table of contents, links, Back, recent files, and every file opens where you left it
- **Prints** page ranges, several pages per sheet, in color or grayscale, on any paper
- **Dark mode** that leaves photos alone
- **Pure C++**: plain Win32, no Electron, no .NET, no runtime to install
- **Safe**: PDFs are read in a [sandbox](DEVELOPMENT.md#security) without access to your files, your screen or the network

## Performance

From starting the program until the first page is fully drawn, and the memory it then uses:

| PDF | File size | First page drawn | Memory |
|---|--:|--:|--:|
| Text, 20 pages | 225 KB | **61 ms** | 7 MB |
| Book, 1,000 pages | 11.2 MB | **62 ms** | 26 MB |
| Encrypted (AES-256), 20 pages | 250 KB | **59 ms** | 7 MB |
| Form with 60 filled-in fields | 34 KB | **56 ms** | 7 MB |
| Color scan, 300 dpi, 10 pages | 20.1 MB | **159 ms** | 106 MB |
| Photos, 24 megapixels, 2 per page | 66.8 MB | **562 ms** | 65 MB |
| A1 drawing, 20,000 lines | 377 KB | **176 ms** | 7 MB |
| Extreme: 30,000 page-wide curves | 1.1 MB | **762 ms** | 10 MB |

<sub>Median of 10 starts (3 for the last row). Core i9-13900K, Windows 11, files already in the disk cache. The first start after a
reboot is slower. [How it is measured](tests/bench.py)</sub>

## Install

Get the installer from [Releases](https://github.com/mejmo/StupidPDF/releases/latest). It is 5 MB and needs no administrator rights.

Once a day at most, StupidPDF asks GitHub for the number of the latest version, and puts a dot on the menu if there is a newer one.
Nothing about you or your files is sent, and nothing is downloaded by itself. Turn it off in Menu > Help.

<details>
<summary><b>Keyboard shortcuts</b> (F1 in the program)</summary>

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
| Ctrl+Shift+R | Recognize text in the whole document |
| F9 | Table of contents |
| Alt+Left | Back to before following a link |
| Ctrl+Left / Ctrl+Right | Rotate |
| Ctrl+D | Dark mode |
| F5 | Reload the file |
| F11, Esc | Full screen |
| Alt or F10 | Menu |
| Ctrl+W | Close |

</details>

## Security

A PDF can come from anyone, so StupidPDF trusts none:

- Everything that reads a PDF runs in a locked-up process of its own. If that can't be set up, nothing is opened
- JavaScript in PDFs never runs, and links show their real address before you click
- Every change is tested with thousands of damaged files, and with attempts to get out of the sandbox
- Releases are signed, and never published unsigned

[What the sandbox protects, and what it doesn't](DEVELOPMENT.md#security) · [Report a vulnerability](SECURITY.md)

## Development

Pure C++20 on plain Win32, and [PDFium](https://pdfium.googlesource.com/pdfium/), the engine in Chrome. [DEVELOPMENT.md](DEVELOPMENT.md) explains how to build it, how
it works and what the sandbox protects.

## License

[Apache License 2.0](LICENSE) © DevelMagic s.r.o. PDFium and its libraries have [their own licenses](third_party/pdfium/licenses).
