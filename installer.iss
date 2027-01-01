; Built by build.ps1. Installs for the current user, so no administrator rights are needed.
#define App "StupidPDF"
#define Version "1.4.0"

[Setup]
AppId={{7C0B5E52-5B0C-4D0B-9B52-0E6C6B1F7A31}
AppName={#App}
AppVersion={#Version}
VersionInfoVersion={#Version}
DefaultDirName={autopf}\{#App}
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
DisableProgramGroupPage=yes
DisableDirPage=yes
WizardStyle=modern
SetupIconFile=src\app.ico
UninstallDisplayIcon={app}\{#App}.exe
OutputDir=dist
OutputBaseFilename={#App}-Setup-{#Version}
Compression=lzma2/max
SolidCompression=yes
ChangesAssociations=yes
#ifdef SignedUninstaller
SignedUninstaller=yes
SignedUninstallerDir=build\uninstaller
#endif

[Tasks]
Name: desktopicon; Description: "Create a desktop shortcut"; Flags: unchecked

[Files]
Source: "build\Release\StupidPDF.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "build\Release\pdfium.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "LICENSE"; DestDir: "{app}\licenses"; DestName: "StupidPDF.txt"; Flags: ignoreversion
Source: "NOTICE"; DestDir: "{app}\licenses"; DestName: "NOTICE.txt"; Flags: ignoreversion
Source: "third_party\pdfium\LICENSE"; DestDir: "{app}\licenses"; DestName: "pdfium-binaries.txt"; Flags: ignoreversion
Source: "third_party\pdfium\licenses\*"; DestDir: "{app}\licenses"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\{#App}"; Filename: "{app}\{#App}.exe"
Name: "{autodesktop}\{#App}"; Filename: "{app}\{#App}.exe"; Tasks: desktopicon

[Registry]
; Offers the app under "Open with" and in Settings > Default apps. Windows lets only the user pick the default.
Root: HKA; Subkey: "Software\Classes\StupidPDF.Document"; ValueType: string; ValueData: "PDF document"; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\StupidPDF.Document\DefaultIcon"; ValueType: string; ValueData: "{app}\{#App}.exe,0"
Root: HKA; Subkey: "Software\Classes\StupidPDF.Document\shell\open\command"; ValueType: string; ValueData: """{app}\{#App}.exe"" ""%1"""
Root: HKA; Subkey: "Software\Classes\.pdf\OpenWithProgids"; ValueType: string; ValueName: "StupidPDF.Document"; ValueData: ""; Flags: uninsdeletevalue
Root: HKA; Subkey: "Software\StupidPDF"; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\StupidPDF\Capabilities"; ValueType: string; ValueName: "ApplicationName"; ValueData: "{#App}"
Root: HKA; Subkey: "Software\StupidPDF\Capabilities"; ValueType: string; ValueName: "ApplicationDescription"; ValueData: "Fast PDF viewer"
Root: HKA; Subkey: "Software\StupidPDF\Capabilities\FileAssociations"; ValueType: string; ValueName: ".pdf"; ValueData: "StupidPDF.Document"
Root: HKA; Subkey: "Software\RegisteredApplications"; ValueType: string; ValueName: "{#App}"; ValueData: "Software\StupidPDF\Capabilities"; Flags: uninsdeletevalue

[UninstallRun]
Filename: "{app}\{#App}.exe"; Parameters: "--uninstall"; RunOnceId: "Sandbox"

[Run]
Filename: "ms-settings:defaultapps?registeredAppUser={#App}"; Description: "Make StupidPDF the default PDF app (opens Windows Settings)"; Flags: postinstall shellexec nowait skipifsilent
Filename: "{app}\{#App}.exe"; Description: "Start StupidPDF"; Flags: postinstall nowait skipifsilent unchecked
