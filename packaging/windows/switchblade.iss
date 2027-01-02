; Per-user Windows x64 installer for Switchblade (Windows 11; Windows 10 21H2 / build 19044+ best-effort).
;
; Installs into %LOCALAPPDATA%\Programs\Switchblade (writable without elevation
; so the in-app updater can replace switchblade.exe in place):
;
;   {app}\switchblade.exe         GUI-subsystem application
;   {app}\switchblade.com         Console-subsystem CLI shim (must sit beside .exe)
;   {app}\icons\*.png             Bundled icons for App Icon Studio and the tray
;   {app}\vcruntime140.dll        App-local MSVC runtime (when staged in SourceDir)
;   {app}\LICENSE                 Switchblade MIT license
;   {app}\LICENSE.bwasm           Vendored WebAssembly runtime MIT license
;   {app}\uninstall\unins000.exe  Uninstaller (signed via SignedUninstaller)
;
; User data in %LOCALAPPDATA%\Switchblade and %APPDATA%\Switchblade is kept on
; uninstall.
;
; Compile with scripts/build-windows-installer.ps1, which passes:
;   /DAppVersion=<version> /DVersionInfoVersion=<X.Y.Z.0>
;   /DSourceDir=<staged dir> /DOutputDir=<dir>
;   [/DSignedEngineDir=<dir of the signed uninst-*.e32>]

#ifndef AppVersion
  #error Pass /DAppVersion=<version>
#endif
#ifndef SourceDir
  #error Pass /DSourceDir=<path to staged Windows build directory>
#endif
#ifndef OutputDir
  #define OutputDir "."
#endif
#ifndef VersionInfoVersion
  #define DashPos Pos("-", AppVersion)
  #if DashPos > 0
    #define VersionInfoVersion Copy(AppVersion, 1, DashPos - 1) + ".0"
  #else
    #define VersionInfoVersion AppVersion + ".0"
  #endif
#endif

[Setup]
; Keep this AppId forever: it uniquely identifies Switchblade in Apps & Features
; and allows in-place upgrades and reinstalls.
AppId={{ED225D52-2EE4-4894-BD77-660D50F641D0}
AppName=Switchblade
AppVersion={#AppVersion}
AppVerName=Switchblade {#AppVersion}
AppPublisher=Anomaly Innovations, Inc.
AppPublisherURL=https://anoma.ly/switchblade/
AppSupportURL=https://github.com/anomalyco/switchblade/issues
AppUpdatesURL=https://anoma.ly/switchblade/
VersionInfoVersion={#VersionInfoVersion}
VersionInfoProductVersion={#VersionInfoVersion}
VersionInfoTextVersion={#AppVersion}
VersionInfoProductTextVersion={#AppVersion}
VersionInfoCompany=Anomaly Innovations, Inc.
VersionInfoDescription=Switchblade Setup
VersionInfoProductName=Switchblade
PrivilegesRequired=lowest
DefaultDirName={localappdata}\Programs\Switchblade
DisableProgramGroupPage=yes
DisableWelcomePage=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; Windows 10 21H2 (build 19044, including IoT Enterprise LTSC 2021) is the
; best-effort floor; CI runs on Windows Server 2025 / Windows 11 only.
MinVersion=10.0.19044
SetupIconFile=switchblade.ico
UninstallDisplayName=Switchblade
UninstallDisplayIcon={app}\switchblade.exe
UninstallFilesDir={app}\uninstall
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern
OutputDir={#OutputDir}
OutputBaseFilename=Switchblade-{#AppVersion}-windows-x64-setup
CloseApplications=yes
CloseApplicationsFilter=*.exe,*.com
RestartApplications=no
; Adding or removing {app} on PATH reaches new terminals without signing out.
ChangesEnvironment=yes
; Setup runs from a copy of its engine that it extracts to %TEMP%, and the
; uninstaller it writes is another copy of it. Windows 11 Smart App Control
; (VerifiedAndReputableDesktop) blocks an unsigned copy ("Unable to execute
; file in the temporary directory", error 4551), so the engine must be signed.
; scripts/build-windows-installer.ps1 compiles once with -ExtractSignedEngine
; to emit the unsigned uninst-*.e32 ISCC asks to have signed, and again with
; -SignedEngineDir pointing at the signed file. Without the define (unsigned
; builds) the compile is a single unsigned pass.
#ifdef SignedEngineDir
SignedUninstaller=yes
SignedUninstallerDir="{#SignedEngineDir}"
#endif

[Tasks]
Name: "addtopath"; Description: "Add Switchblade to your user PATH (for switchblade ctl and switchblade mcp)"
; Offered only on fresh installs so upgrades preserve the user's current in-app startup choice.
Name: "autostart"; Description: "Start Switchblade when you sign in to Windows"; Check: ShouldOfferAutostart

[Files]
Source: "{#SourceDir}\switchblade.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\switchblade.com"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}\icons\*.png"; DestDir: "{app}\icons"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#SourceDir}\vcruntime140.dll"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#SourceDir}\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\libs\bwasm\LICENSE"; DestDir: "{app}"; DestName: "LICENSE.bwasm"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\Switchblade"; Filename: "{app}\switchblade.exe"; WorkingDir: "{app}"; AppUserModelID: "Anomaly.Switchblade"; Comment: "Switchblade"

[Registry]
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "Switchblade"; ValueData: """{app}\switchblade.exe"" --background"; Flags: uninsdeletevalue; Tasks: autostart; Check: ShouldOfferAutostart
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "Switchblade"; ValueData: """{app}\switchblade.exe"" --background"; Flags: uninsdeletevalue; Check: ShouldKeepAutostart
; Also clear startup entries created or toggled in-app or via Task Manager on uninstall.
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: none; ValueName: "Switchblade"; Flags: dontcreatekey uninsdeletevalue
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run"; ValueType: none; ValueName: "Switchblade"; Flags: dontcreatekey uninsdeletevalue
; Register the per-user switchblade:// deep-link URL protocol (removed on uninstall).
Root: HKCU; Subkey: "Software\Classes\switchblade"; ValueType: string; ValueName: ""; ValueData: "URL:Switchblade Protocol"; Flags: uninsdeletekey
Root: HKCU; Subkey: "Software\Classes\switchblade"; ValueType: string; ValueName: "URL Protocol"; ValueData: ""
Root: HKCU; Subkey: "Software\Classes\switchblade\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: "{app}\switchblade.exe,0"
Root: HKCU; Subkey: "Software\Classes\switchblade\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\switchblade.exe"" ""%1"""

[Run]
Filename: "{app}\switchblade.exe"; Description: "Launch Switchblade"; Flags: nowait postinstall skipifsilent

[UninstallDelete]
Type: files; Name: "{app}\switchblade.exe.old"
Type: files; Name: "{app}\switchblade.exe.new"
Type: files; Name: "{app}\switchblade.com.old"
Type: files; Name: "{app}\switchblade.com.new"
Type: files; Name: "{app}\.switchblade-update-*.exe"

[Code]
var
  WasInstalled: Boolean;
  HadAutostart: Boolean;

{ Snapshot install and Run-key state before Setup writes the uninstall key or
  reuses prior task selections, so upgrades never re-enable startup after the
  user turned it off in-app. }
function InitializeSetup(): Boolean;
begin
  WasInstalled := RegKeyExists(
    HKCU, 'Software\Microsoft\Windows\CurrentVersion\Uninstall\{ED225D52-2EE4-4894-BD77-660D50F641D0}_is1');
  HadAutostart := RegValueExists(
    HKCU, 'Software\Microsoft\Windows\CurrentVersion\Run', 'Switchblade');
  Result := True;
end;

function ShouldOfferAutostart(): Boolean;
begin
  Result := not WasInstalled;
end;

function ShouldKeepAutostart(): Boolean;
begin
  Result := WasInstalled and HadAutostart;
end;

{ Stops only switchblade processes launched from this install directory so
  unrelated dev builds or isolated installs are never disturbed. }
procedure StopInstalledSwitchblade();
var
  ResultCode: Integer;
  AppPrefix: String;
begin
  AppPrefix := AddBackslash(ExpandConstant('{app}'));
  StringChangeEx(AppPrefix, '''', '''''', True);
  Exec(ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe'),
    '-NoProfile -NonInteractive -WindowStyle Hidden -Command "Get-Process switchblade -ErrorAction SilentlyContinue | ' +
    'Where-Object { $_.Path -and $_.Path.StartsWith(''' + AppPrefix + ''', [StringComparison]::OrdinalIgnoreCase) } | ' +
    'Stop-Process -Force -ErrorAction SilentlyContinue; Start-Sleep -Milliseconds 300"',
    '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  StopInstalledSwitchblade();
  Result := '';
end;

{ Compare PATH entries case-insensitively, ignoring a trailing backslash. }
function NormalPath(Path: String): String;
begin
  Result := ';' + AnsiLowercase(Path) + ';';
  StringChangeEx(Result, '\;', ';', True);
end;

function PathHas(Path, Folder: String): Boolean;
begin
  Result := Pos(';' + AnsiLowercase(RemoveBackslashUnlessRoot(Folder)) + ';', NormalPath(Path)) > 0;
end;

// Adds {app} (where switchblade.com sits beside switchblade.exe) to the user's
// PATH while preserving REG_EXPAND_SZ and unexpanded %VAR% entries.
procedure AddAppToPath();
var
  Path, AppDir: String;
begin
  AppDir := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
  if RegValueExists(HKCU, 'Environment', 'Path') then
  begin
    if not RegQueryStringValue(HKCU, 'Environment', 'Path', Path) then
      exit;
  end
  else
    Path := '';
  if PathHas(Path, AppDir) then
    exit;
  if (Path <> '') and (Copy(Path, Length(Path), 1) <> ';') then
    Path := Path + ';';
  RegWriteExpandStringValue(HKCU, 'Environment', 'Path', Path + AppDir);
end;

procedure RemoveAppFromPath();
var
  Path, AppDir, Entry, Kept: String;
  At: Integer;
begin
  AppDir := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
  if not RegQueryStringValue(HKCU, 'Environment', 'Path', Path) then
    exit;
  if not PathHas(Path, AppDir) then
    exit;
  { Rebuild without the entry so remaining entries keep their original case. }
  Path := Path + ';';
  Kept := '';
  while Path <> '' do
  begin
    At := Pos(';', Path);
    Entry := Copy(Path, 1, At - 1);
    Delete(Path, 1, At);
    if (Entry <> '') and not PathHas(Entry, AppDir) then
    begin
      if Kept <> '' then
        Kept := Kept + ';';
      Kept := Kept + Entry;
    end;
  end;
  RegWriteExpandStringValue(HKCU, 'Environment', 'Path', Kept);
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if (CurStep = ssPostInstall) and WizardIsTaskSelected('addtopath') then
    AddAppToPath();
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then
  begin
    StopInstalledSwitchblade();
    RemoveAppFromPath();
  end;
end;
