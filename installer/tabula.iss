; Tabula installer (Inno Setup). Build with installer\build.ps1, which stages the files and passes:
;   AppVersion  e.g. 0.2
;   CertThumb   SHA-1 thumbprint of driver\out\TabletDisplaySigning.cer (removed from the trust stores on uninstall)
;
; Installs to Program Files: tabula.exe, adb (platform-tools), Tabula.apk and the virtual monitor driver.
; The driver is signed with the project's own certificate; installing makes this PC trust it.

#ifndef AppVersion
  #define AppVersion "0.0"
#endif
#ifndef CertThumb
  #error CertThumb not defined: build with installer\build.ps1
#endif

[Setup]
; Never change AppId: it's how Windows recognises updates and the uninstall entry.
AppId={{671159D5-14C0-4193-9675-49F0097BE87D}
AppName=Tabula
AppVersion={#AppVersion}
AppVerName=Tabula {#AppVersion}
AppPublisher=Tabula
AppPublisherURL=https://github.com/Grim1/Tabula
DefaultDirName={autopf}\Tabula
DefaultGroupName=Tabula
DisableProgramGroupPage=yes
OutputDir=Output
OutputBaseFilename=Tabula-Setup-{#AppVersion}
SetupIconFile=..\host\res\tabula.ico
UninstallDisplayIcon={app}\tabula.exe
UninstallDisplayName=Tabula
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; Indirect Display driver model 1.4 needs Windows 10 2004 or later.
MinVersion=10.0.19041
PrivilegesRequired=admin
CloseApplications=yes
RestartApplications=no
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
LicenseFile=..\LICENSE

[Tasks]
Name: startup; Description: "Start Tabula when I sign in"

[Files]
Source: "stage\*"; DestDir: "{app}"; Flags: recursesubdirs ignoreversion

[Icons]
Name: "{group}\Tabula"; Filename: "{app}\tabula.exe"; Comment: "Use an Android tablet as a PC screen and pen tablet"
Name: "{group}\Uninstall Tabula"; Filename: "{uninstallexe}"

[Registry]
; Same value the tray's "Start with Windows" toggles.
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "Tabula"; \
    ValueData: """{app}\tabula.exe"""; Tasks: startup

[Run]
Filename: "{app}\tabula.exe"; Description: "Start Tabula now"; Flags: postinstall nowait runasoriginaluser skipifsilent

[UninstallRun]
Filename: "{sys}\taskkill.exe"; Parameters: "/F /IM tabula.exe"; Flags: runhidden; RunOnceId: "StopTabula"
Filename: "{app}\adb.exe"; Parameters: "kill-server"; Flags: runhidden skipifdoesntexist; RunOnceId: "StopAdb"
Filename: "{app}\driver\tdsetup.exe"; Parameters: "remove"; Flags: runhidden; RunOnceId: "RemoveDriver"
Filename: "{sys}\certutil.exe"; Parameters: "-delstore Root {#CertThumb}"; Flags: runhidden; RunOnceId: "UntrustRoot"
Filename: "{sys}\certutil.exe"; Parameters: "-delstore TrustedPublisher {#CertThumb}"; Flags: runhidden; RunOnceId: "UntrustPublisher"

[Code]
function RunHidden(const File, Params: String): Integer;
var
  Code: Integer;
begin
  if not Exec(File, Params, '', SW_HIDE, ewWaitUntilTerminated, Code) then
    Code := -1;
  Result := Code;
end;

// Stop a running Tabula and its adb server before replacing the files (updates).
function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  RunHidden(ExpandConstant('{sys}\taskkill.exe'), '/F /IM tabula.exe');
  if FileExists(ExpandConstant('{app}\adb.exe')) then
    RunHidden(ExpandConstant('{app}\adb.exe'), 'kill-server');
  Result := '';
end;

// Trust the driver's certificate on this PC and install (or update) the virtual monitor driver.
procedure CurStepChanged(CurStep: TSetupStep);
var
  Cer, Code: String;
  R: Integer;
begin
  if CurStep <> ssPostInstall then
    exit;
  Cer := ExpandConstant('"{app}\driver\TabletDisplaySigning.cer"');
  RunHidden(ExpandConstant('{sys}\certutil.exe'), '-addstore -f Root ' + Cer);
  RunHidden(ExpandConstant('{sys}\certutil.exe'), '-addstore -f TrustedPublisher ' + Cer);
  WizardForm.StatusLabel.Caption := 'Installing the virtual monitor driver...';
  R := RunHidden(ExpandConstant('{app}\driver\tdsetup.exe'),
                 ExpandConstant('install "{app}\driver\TabletDisplayDriver.inf"'));
  if R <> 0 then
  begin
    Code := IntToStr(R);
    MsgBox('The virtual monitor driver could not be installed (code ' + Code + ').' + #13#10 +
           'Tabula can still mirror an existing monitor. Running the installer again may help.',
           mbError, MB_OK);
  end;
end;

// Also remove "Start with Windows" if the tray turned it on.
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usPostUninstall then
    RegDeleteValue(HKEY_CURRENT_USER, 'Software\Microsoft\Windows\CurrentVersion\Run', 'Tabula');
end;
