; Hancho installer (Inno Setup 6)
;
; Prerequisites:
;   1. Build the Release binaries and assemble the payload into
;      dist\Hancho-v<version>-win64\ :
;        Hancho.exe, HanchoCore.exe, HanchoChat.exe, HanchoTerm.exe, WinConsoleServer.exe, hancho-cli.exe, wct.exe, conpty.dll, OpenConsole.exe,
;        LICENSE, README.md, README-ja.md, doc\* (topic documents and doc\images)
;      tools\ (the ww task-card runner template) and skills\* (agent skills such as
;      skills\hancho) are taken from the repository directly. tools\freehand (the
;      FreeHand supervisor fork) is optional and only copied when its task is checked;
;      when uv.exe is on PATH, Setup also registers it as an editable uv tool.
;   2. Run installer\build_installer.cmd (it reads the version from CMakeLists.txt),
;      or compile with:  ISCC.exe /DMyAppVersion=<version> installer\Hancho.iss
;
; The install is per-user ({localappdata}\Programs) so the dashboard can write
; logs/state/task queues next to the executable without administrator rights.

#define MyAppName "Hancho"
; The version is the single source in CMakeLists.txt, passed as /DMyAppVersion=x.y.z.
#ifndef MyAppVersion
  #error MyAppVersion is not defined. Run installer\build_installer.cmd or pass /DMyAppVersion=x.y.z to ISCC.
#endif
#define MyAppPublisher "gadget114514"
#define MyAppURL "https://github.com/gadget114514/Hancho"
#define MyAppExeName "Hancho.exe"
#define PayloadDir "..\dist\Hancho-v" + MyAppVersion + "-win64"

[Setup]
AppId={{4ec6fed2-804c-4d7c-ad67-1cd12be5ed22}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}
AppUpdatesURL={#MyAppURL}
AppCopyright=Copyright (c) 2026 gadget114514, 2nek
VersionInfoVersion={#MyAppVersion}.0
VersionInfoCompany={#MyAppPublisher}
VersionInfoDescription=Hancho Setup
VersionInfoProductName={#MyAppName}
VersionInfoProductVersion={#MyAppVersion}
DefaultDirName={localappdata}\Programs\{#MyAppName}
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
LicenseFile={#PayloadDir}\LICENSE
OutputDir=..\dist
OutputBaseFilename=Hancho-v{#MyAppVersion}-win64-setup
SetupIconFile=..\images\hanchoappico-setup-512x512.ico
UninstallDisplayIcon={app}\{#MyAppExeName}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
CloseApplications=yes
RestartApplications=no
ChangesEnvironment=yes
SetupLogging=yes
AppMutex=Hancho_GUI_Mutex_v1

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"
Name: "japanese"; MessagesFile: "compiler:Languages\Japanese.isl"

[Messages]
FinishedLabel=Setup has finished installing [name] on your computer. Ask your agent, find hancho and read its help to start.
FinishedLabelNoIcons=Setup has finished installing [name] on your computer. Ask your agent, find hancho and read its help to start.

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked
Name: "addtopath"; Description: "Add hancho-cli.exe, wct.exe, and WinConsoleServer.exe to the user PATH (recommended for CLI / LLM agents)"; GroupDescription: "Integration:"; Flags: checkedonce
Name: "autostartgui"; Description: "Start the Hancho dashboard at sign-in (tray)"; GroupDescription: "Integration:"; Flags: unchecked
Name: "freehand"; Description: "Install FreeHand supervisor (tools\freehand; registers the editable freehand command if uv is on PATH)"; GroupDescription: "Optional tools:"

[Files]
Source: "{#PayloadDir}\Hancho.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\HanchoCore.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\HanchoChat.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\HanchoTerm.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\WinConsoleServer.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\hancho-cli.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\wct.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\conpty.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\OpenConsole.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\README.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDir}\README-ja.md"; DestDir: "{app}"; Flags: ignoreversion
; doc\: the topic documents the READMEs link to (doc/obsoleted/start.md, doc/obsoleted/cli.md, ...) and doc\images
Source: "{#PayloadDir}\doc\*"; DestDir: "{app}\doc"; Flags: ignoreversion recursesubdirs createallsubdirs
; skills\: agent skills (skills\hancho\SKILL.md); the README explains how to link them into opencode / Claude Code
Source: "..\skills\*"; DestDir: "{app}\skills"; Flags: ignoreversion recursesubdirs createallsubdirs
; tools\ww: optional task-card runner template (copied into projects by an LLM agent; see tools\ww\README-ww.md)
; tools\freehand is handled by its own entry below ("freehand" task).
Source: "..\tools\*"; Excludes: "\freehand"; DestDir: "{app}\tools"; Flags: ignoreversion recursesubdirs createallsubdirs
; tools\freehand: FreeHand supervisor fork, only when the "freehand" task is checked.
; Skip local development artifacts (.venv, caches, build output) even if they exist in the working tree.
Source: "..\tools\freehand\*"; Excludes: "\tests,.venv,.pytest_cache,.ruff_cache,__pycache__,*.egg-info,build,dist"; Tasks: freehand; DestDir: "{app}\tools\freehand"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; WorkingDir: "{app}"
Name: "{group}\{#MyAppName} Terminal"; Filename: "{app}\HanchoTerm.exe"; WorkingDir: "{app}"
Name: "{group}\WinConsoleServer"; Filename: "{app}\WinConsoleServer.exe"; WorkingDir: "{app}"
Name: "{group}\README (English)"; Filename: "{app}\README.md"
Name: "{group}\README (日本語)"; Filename: "{app}\README-ja.md"
Name: "{group}\{cm:UninstallProgram,{#MyAppName}}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; WorkingDir: "{app}"; Tasks: desktopicon

[Registry]
Root: HKCU; Subkey: "Environment"; ValueType: expandsz; ValueName: "Path"; ValueData: "{olddata};{app}"; Tasks: addtopath; Check: NeedsAddPath('{app}'); Flags: preservestringtype
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "Hancho"; ValueData: """{app}\{#MyAppExeName}"" gui"; Tasks: autostartgui; Flags: uninsdeletevalue

[InstallDelete]
; Role copy of Hancho.exe (created at launch). Remove stale one so the next launch recreates it from the new Hancho.exe.
Type: files; Name: "{app}\HanchoDashboard.exe"
; Older installers copied the FreeHand fork's development files; remove them so an upgrade matches [Files].
; Only these paths are touched, so a failed install never deletes the rest of tools\freehand.
Type: filesandordirs; Name: "{app}\tools\freehand\tests"; Tasks: freehand
Type: filesandordirs; Name: "{app}\tools\freehand\.venv"; Tasks: freehand
Type: filesandordirs; Name: "{app}\tools\freehand\.pytest_cache"; Tasks: freehand
Type: filesandordirs; Name: "{app}\tools\freehand\.ruff_cache"; Tasks: freehand
Type: filesandordirs; Name: "{app}\tools\freehand\build"; Tasks: freehand
Type: filesandordirs; Name: "{app}\tools\freehand\dist"; Tasks: freehand
Type: filesandordirs; Name: "{app}\tools\freehand\src\freehand_ai.egg-info"; Tasks: freehand
; Remove the whole folder when the FreeHand task is cleared.
Type: filesandordirs; Name: "{app}\tools\freehand"; Tasks: not freehand

[UninstallDelete]
Type: filesandordirs; Name: "{app}\logs"
Type: files; Name: "{app}\HanchoCore.exe"
Type: files; Name: "{app}\HanchoDashboard.exe"
Type: files; Name: "{app}\HanchoChat.exe"

[Code]
function FindWinGetUv: string;
var
  FindRec: TFindRec;
  Dir, Candidate: string;
begin
  Result := '';
  Dir := ExpandConstant('{localappdata}\Microsoft\WinGet\Packages\');
  if not FindFirst(Dir + 'astral-sh.uv_*', FindRec) then
    Exit;
  try
    repeat
      if (FindRec.Attributes and $10) <> 0 then
      begin
        Candidate := Dir + FindRec.Name + '\uv.exe';
        if FileExists(Candidate) then
        begin
          Result := Candidate;
          Break;
        end;
      end;
    until not FindNext(FindRec);
  finally
    FindClose(FindRec);
  end;
end;

function FindUv: string;
var
  Found, Real, LinksDir: string;
begin
  Found := FileSearch('uv.exe', GetEnv('PATH'));
  Result := Found;
  LinksDir := ExpandConstant('{localappdata}\Microsoft\WinGet\Links\');
  // WinGet installs uv as a symlink under Links\. Setup enables RedirectionGuard, which blocks
  // executing that symlink (error 448) in Setup and its child processes, so prefer the real
  // uv.exe in the WinGet package directory.
  if (Found = '') or (Pos(Lowercase(LinksDir), Lowercase(Found)) = 1) then
  begin
    Real := FindWinGetUv;
    if Real <> '' then
      Result := Real;
  end;
end;

// Register {app}\tools\freehand as an editable uv tool when uv.exe is on PATH, so the `freehand` command
// runs from the installed copy. Without uv the source stays installed for a later `uv run` / `uv tool install`.
procedure InstallFreehandTool;
var
  UvPath: string;
  ResultCode: Integer;
begin
  UvPath := FindUv;
  if UvPath = '' then
  begin
    Log('uv.exe was not found on PATH; skipped the editable freehand tool install.');
    Exit;
  end;

  if Exec(UvPath, 'tool install --force --editable "' +
    ExpandConstant('{app}\tools\freehand') + '"', ExpandConstant('{app}'), SW_HIDE,
    ewWaitUntilTerminated, ResultCode) then
  begin
    if ResultCode <> 0 then
      Log(Format('uv tool install failed with exit code %d.', [ResultCode]))
    else
      Log('Installed freehand as an editable uv tool.');
  end
  else
    Log('Could not start uv.exe (' + UvPath + '): ' + SysErrorMessage(DLLGetLastError));
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if (CurStep = ssPostInstall) and IsTaskSelected('freehand') then
    InstallFreehandTool;
end;

function NeedsAddPath(Param: string): Boolean;
var
  OrigPath: string;
begin
  if not RegQueryStringValue(HKCU, 'Environment', 'Path', OrigPath) then
  begin
    Result := True;
    Exit;
  end;
  Result := Pos(';' + Uppercase(Param) + ';', ';' + Uppercase(OrigPath) + ';') = 0;
end;

procedure RemoveFromUserPath(Path: string);
var
  OrigPath: string;
  P: Integer;
begin
  if not RegQueryStringValue(HKCU, 'Environment', 'Path', OrigPath) then Exit;
  P := Pos(';' + Uppercase(Path) + ';', ';' + Uppercase(OrigPath) + ';');
  if P = 0 then Exit;
  Delete(OrigPath, P, Length(Path) + 1);
  RegWriteExpandStringValue(HKCU, 'Environment', 'Path', OrigPath);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usPostUninstall then
    RemoveFromUserPath(ExpandConstant('{app}'));
end;
