; Prism Multi-Threaded Inno Setup 6.3+ Installer Script
; Per-user zero-UAC install with silent auto-update support.

#ifndef AppVersion
  #define AppVersion "1.1.1"
#endif
#ifndef AppFullVersion
  #define AppFullVersion "0.1.0.83384"
#endif
#ifndef SourceDir
  #define SourceDir "..\..\..\..\build-vc180-64\newview"
#endif
#ifndef OutputDirPath
  #define OutputDirPath "..\..\..\..\release-dist"
#endif

#define AppName "Prism"
#define AppExeName "firestorm-bin.exe"
#define AppPublisher "Prism"
#define AppURL "https://github.com/bella-by-design/Prism"

[Setup]
AppId={{8E4C7A1F-6B2D-4C9A-9F3E-1A2B3C4D5E6F}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher={#AppPublisher}
AppPublisherURL={#AppURL}
AppSupportURL={#AppURL}/issues
AppUpdatesURL={#AppURL}/releases
VersionInfoVersion={#AppVersion}.0
DefaultDirName={localappdata}\Programs\{#AppName}
DefaultGroupName={#AppName}
DisableDirPage=no
DisableProgramGroupPage=no
AllowNoIcons=yes
LicenseFile=..\..\VivoxAUP.txt
SetupIconFile=install_icon.ico
UninstallDisplayIcon={app}\{#AppExeName}
OutputDir={#OutputDirPath}
OutputBaseFilename=Prism-{#AppVersion}-x64-Setup
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=lowest
Compression=lzma2/fast
CompressionThreads=auto
SolidCompression=yes
WizardStyle=modern dark
WizardImageFile=prism_wizard_sidebar.png
WizardSmallImageFile=prism_wizard_small.png
WizardImageStretch=yes
CloseApplications=force
RestartApplications=yes
UninstallDisplayName={#AppName} {#AppVersion}

[Languages]
Name: "en"; MessagesFile: "compiler:Default.isl"
Name: "de"; MessagesFile: "compiler:Languages\German.isl"
Name: "es"; MessagesFile: "compiler:Languages\Spanish.isl"
Name: "fr"; MessagesFile: "compiler:Languages\French.isl"
Name: "it"; MessagesFile: "compiler:Languages\Italian.isl"
Name: "ja"; MessagesFile: "compiler:Languages\Japanese.isl"
Name: "pl"; MessagesFile: "compiler:Languages\Polish.isl"
Name: "pt"; MessagesFile: "compiler:Languages\BrazilianPortuguese.isl"
Name: "ru"; MessagesFile: "compiler:Languages\Russian.isl"

[Tasks]
Name: "startmenu"; Description: "Create a &Start Menu shortcut"; GroupDescription: "Additional shortcuts:"
Name: "desktopicon"; Description: "Create a &Desktop shortcut"; GroupDescription: "Additional shortcuts:"
Name: "protocolhandlers"; Description: "Register secondlife:// and x-grid-info:// URL handlers"; GroupDescription: "System integration:"

[Files]
Source: "{#SourceDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs; Excludes: "CMakeFiles\*,*.obj,*.pdb,*.nsi,*.lib,*.exp,*.ilk,*.log,*.tlog,*.idb,*.recipe,*Setup*.exe,PrismBootstrapper.exe,Prism.exe,firestorm-bin.prev*.exe,FirestormBella.exe,FirestormPrism.exe,*.old,*.bat,*.h,*.cpp,*.c,*.rc,*.res,cmake_*,CMakeLists.txt,CTestTestfile.cmake,Makefile,*.cmake,*.vcxproj*,*.filters,*.rule"

[Icons]
Name: "{group}\{#AppName}"; Filename: "{app}\{#AppExeName}"; Parameters: "{code:GetLaunchParams}"; WorkingDir: "{app}"; IconFilename: "{app}\{#AppExeName}"; Tasks: startmenu
Name: "{group}\Uninstall {#AppName}"; Filename: "{uninstallexe}"; Tasks: startmenu
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExeName}"; Parameters: "{code:GetLaunchParams}"; WorkingDir: "{app}"; IconFilename: "{app}\{#AppExeName}"; Tasks: desktopicon

[Registry]
; Per-user secondlife:// protocol handler
Root: HKCU; Subkey: "Software\Classes\secondlife"; ValueType: string; ValueName: ""; ValueData: "URL:Second Life"; Flags: uninsdeletekey; Tasks: protocolhandlers
Root: HKCU; Subkey: "Software\Classes\secondlife"; ValueType: string; ValueName: "URL Protocol"; ValueData: ""; Tasks: protocolhandlers
Root: HKCU; Subkey: "Software\Classes\secondlife\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: """{app}\{#AppExeName}"",0"; Tasks: protocolhandlers
Root: HKCU; Subkey: "Software\Classes\secondlife\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\{#AppExeName}"" -url ""%1"""; Tasks: protocolhandlers

; Per-user x-grid-info:// protocol handler
Root: HKCU; Subkey: "Software\Classes\x-grid-info"; ValueType: string; ValueName: ""; ValueData: "URL:Second Life Grid Info"; Flags: uninsdeletekey; Tasks: protocolhandlers
Root: HKCU; Subkey: "Software\Classes\x-grid-info"; ValueType: string; ValueName: "URL Protocol"; ValueData: ""; Tasks: protocolhandlers
Root: HKCU; Subkey: "Software\Classes\x-grid-info\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: """{app}\{#AppExeName}"",0"; Tasks: protocolhandlers
Root: HKCU; Subkey: "Software\Classes\x-grid-info\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\{#AppExeName}"" -url ""%1"""; Tasks: protocolhandlers

[Run]
Filename: "{app}\{#AppExeName}"; Parameters: "{code:GetLaunchParams}"; Description: "Launch {#AppName}"; Flags: nowait postinstall skipifsilent

[Code]
const
  PF_AVX2_INSTRUCTIONS_AVAILABLE = 40;

function IsProcessorFeaturePresent(ProcessorFeature: DWORD): BOOL;
  external 'IsProcessorFeaturePresent@kernel32.dll stdcall';

function InitializeSetup(): Boolean;
begin
  Result := True;
  if not WizardSilent() then
  begin
    if not IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE) then
    begin
      if MsgBox('This build of Prism requires a CPU with AVX2 support. Your processor does not report AVX2 support and the viewer may not run. Continue anyway?', mbConfirmation, MB_YESNO) = IDNO then
      begin
        Result := False;
      end;
    end;
  end;
end;

function GetLaunchParams(Param: String): String;
var
  Lang: String;
begin
  Lang := ActiveLanguage();
  if Lang <> 'en' then
    Result := '--set InstallLanguage ' + Lang
  else
    Result := '';
end;
