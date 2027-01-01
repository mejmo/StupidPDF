# Development

## Build

Run `build.ps1`. It needs the Visual Studio 2022 C++ tools, CMake and Inno Setup 6, and creates the installer in `dist\`.

`StupidPDF.exe --bench out.txt file.pdf` appends the milliseconds from process start to the first fully drawn page, then
quits, and `tests/compare.py` does that alternately for two builds, to see what a change costs.

`build/unittest/Release/unit_test.exe` checks the code that handles untrusted data. `python tests/fuzz.py fuzz.exe` opens
thousands of damaged files with the real engine (build it with `-DASAN=ON` and `--target fuzz`). `python tests/feature_test.py`
drives the app through its features. `python tests/print_test.py` prints through the real dialog to "Microsoft Print to PDF" and checks the results
(needs `pip install pymupdf pillow`; CI uses the exact packages in `tests/requirements.txt`).

## Release

Set the new version in `installer.iss`, `src/resource.h` and `src/app.rc`, then push a tag with the same number, such as `v1.2.0`. GitHub
Actions builds, tests and signs it, tries the installer, and attaches it to the Release. Tests use packages made by others, so
they run apart from the job that signs, which takes the program straight from the build.

**Signing** uses Azure Artifact Signing, with the account shared with sf-querynator. It needs the repository secrets
`AZURE_TENANT_ID`, `AZURE_CLIENT_ID`, `AZURE_CLIENT_SECRET` and the variables `AZURE_SIGNING_ENDPOINT`,
`AZURE_SIGNING_ACCOUNT`, `AZURE_SIGNING_PROFILE`, in the repository or in its environment `release`. Only tags and manual runs
are signed, and they fail without these: nothing is released unsigned. Everything in the installer that runs is signed: the program,
`pdfium.dll` (after comparing it with `third_party/pdfium/pdfium.dll.sha256`) and the uninstaller. For that one Inno Setup runs
twice, see `build.ps1`.

## How it works

- `src/main.cpp`: window, layout, selection, panels. Plain Win32. At startup the first page comes before
  everything else: even the toolbar stays empty until the page is on screen.
- `src/toolbar.cpp`: the toolbar. It is part of the window's frame, so the layout of the document doesn't know about it.
- `src/settings.cpp`, `src/theme.cpp`: what is remembered between runs (in `HKCU\Software\StupidPDF`), and dark mode.
- `src/engine.cpp`: one worker thread that asks the sandbox for what is visible first, and doesn't trust the answers.
- `src/sandbox.cpp`, `src/protocol.cpp`: starts this program a second time in an AppContainer and talks to it through shared
  memory. Replies are copied, then checked.
- `src/pdf.cpp`: everything that uses PDFium. Runs in the sandbox only.
- `src/update.cpp`: asks GitHub for the latest version, a few seconds after the first page is shown.
- `src/links.cpp`: cleans addresses found in PDFs before they are shown or opened.
- `src/print.cpp`: Windows' Print dialog extended with layout options; sheets are laid out here, so they
  work with any printer.
- `src/ocr.cpp`: text recognition built into Windows, offline.
- `third_party/pdfium`: [PDFium](https://github.com/bblanchon/pdfium-binaries) chromium/8244, without
  JavaScript. PDFs are untrusted input, so a weekly workflow opens an issue when there is a newer release, and
  `update-pdfium.ps1` replaces this folder after checking the package's SHA-256 and signature. It writes down the SHA-256 of the
  DLL, which CI compares before building and before signing.

## Security

A PDF can come from anyone, so nothing that reads its contents runs with your rights. PDFium works in a process of its own
that Windows keeps away from your files, the registry, the network, the clipboard, the screen and other programs, including
the same process of another window. It gets the one
file to read, may use 2 GB of memory, and is ended when a page takes longer than 30 seconds. If it crashes, the window stays
and says so. If Windows can't set it up, nothing is opened. Text recognition has a similar process, which can also read
settings in the registry, as Windows' OCR doesn't work without that.

How that is done, in `src/sandbox.cpp`:

- An AppContainer without capabilities, in a job that allows no other processes.
- All of them are the same container to Windows, so each process and its threads are open to the user only, not to the container.
- It runs on a desktop that is never shown. Windows lets every container use the user's desktop, so the process also goes
  without the group that opens it. Only its first thread has that while Windows starts the program, and gives it up
  before anything else happens.
- Windows gives a container a folder and a registry key of its own, which would outlive the process. Both are made read-only.

`unit_test.exe` tries all of this from inside.

What remains: a bug in the Windows kernel could still be a way out, as PDFium doesn't load without access to its graphics part.

Pages are printed as pictures of up to 600 dpi, as page descriptions from the sandbox would have to be trusted. Text can't be
selected in a PDF that was made by printing; it couldn't before either, when letters were sent as outlines.

Links open only if they are web or mail addresses, in the exact form shown while the mouse is over them. Entries of the table of
contents that open one are marked. Of a mail, only the recipients, `subject`, `body` and `cc` are kept, so it can't attach files.

The only connection the program makes by itself is the check for a new version: one HTTPS request to github.com without cookies. Only
a version number is read from the answer, and the button opens a fixed address. Updates are never downloaded or run.

To report a problem privately, see [SECURITY.md](SECURITY.md).

## Website

`docs/index.html` is published by GitHub Pages from `main`. It is one file without any build step.
