; EP1ReTraced's installer (Inno Setup 6). Made by tools\package.ps1 from its release folder:
;   iscc /DDist=<the folder holding EP1ReTraced\> /DAppVersion=<version> ep1retraced.iss
;
; Installs into the game's folder (found through Steam, any library, else GOG; another can be chosen):
;   ddraw.dll       the game's own ddraw.dll (dgVoodoo's, in the Steam version) kept as
;                   ddraw.dll.original, put back on uninstall. Run again after Steam's
;                   "Verify integrity of game files" (which puts the original back) to repair.
;   ep1-retraced\app    EP1ReTraced, its DLLs and shaders, replaced on each install.
;   ep1-retraced\app\data\*  the look settings: a file the user edited (changed since it was last
;                   installed) is kept, the new one put beside it as <file>.new.
; Uninstall leaves the user's files (looks, captures, logs, settings) unless asked to move them to the Recycle Bin.

#ifndef Dist
  #define Dist "..\dist"
#endif
#ifndef AppVersion
  #define AppVersion "dev"
#endif

[Setup]
AppId={{6F0B7C52-3D1E-4B8A-9E57-5B2E1A0C9D41}
AppName=EP1ReTraced
AppVersion={#AppVersion}
AppVerName=EP1ReTraced {#AppVersion}
AppPublisher=EP1ReTraced
UninstallDisplayName=EP1ReTraced (Star Wars Episode I Racer, path traced)
DefaultDirName={code:GameDir}
AppendDefaultDirName=no
DirExistsWarning=no
UsePreviousAppDir=yes
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
UninstallFilesDir={app}\ep1-retraced\uninstall
CloseApplications=no
OutputDir={#Dist}
OutputBaseFilename=EP1ReTraced-Setup-{#AppVersion}
Compression=lzma2/ultra64
SolidCompression=yes
LZMAUseSeparateProcess=yes
WizardStyle=modern

[Messages]
SelectDirDesc=Where is Star Wars Episode I Racer installed?
SelectDirLabel3=EP1ReTraced goes into the game's folder, the one with SWEP1RCR.EXE.
SelectDirBrowseLabel=This is where the game was found (Steam, else GOG). If it is elsewhere, click Browse.

[Tasks]
Name: viewer; Description: "A Start menu shortcut for the track viewer (EP1ReTraced on its own)"; Flags: unchecked

[Files]
Source: "{#Dist}\EP1ReTraced\ddraw.dll"; DestDir: "{app}"; Flags: ignoreversion; BeforeInstall: KeepOriginalDdraw
Source: "{#Dist}\EP1ReTraced\ep1-retraced\app\*"; Excludes: "\data\*"; DestDir: "{app}\ep1-retraced\app"; Flags: ignoreversion recursesubdirs
Source: "{#Dist}\EP1ReTraced\README.txt"; DestDir: "{app}\ep1-retraced"; DestName: "EP1ReTraced README.txt"; Flags: ignoreversion
Source: "{#Dist}\EP1ReTraced\LICENSE.txt"; DestDir: "{app}\ep1-retraced"; DestName: "EP1ReTraced LICENSE.txt"; Flags: ignoreversion
Source: "{#Dist}\EP1ReTraced\data\config\EP1RETRACED PAD\*"; DestDir: "{app}\data\config\EP1RETRACED PAD"; Flags: ignoreversion
; The look settings, one pair of lines per file (made by package.ps1).
#include AddBackslash(Dist) + "data_files.iss"

[Icons]
Name: "{autoprograms}\EP1ReTraced track viewer"; Filename: "{app}\ep1-retraced\app\EP1ReTraced.exe"; WorkingDir: "{app}\ep1-retraced\app"; Tasks: viewer

[Run]
Filename: "{app}\ep1-retraced\EP1ReTraced README.txt"; Description: "Show the README (keys, settings)"; Flags: postinstall shellexec skipifsilent unchecked nowait
Filename: "steam://rungameid/808910"; Description: "Start the game (Steam)"; Flags: postinstall shellexec skipifsilent unchecked nowait

[Code]
const
  GameExe = 'SWEP1RCR.EXE';
  GameSubdir = 'steamapps\common\Star Wars Episode I Racer';
  Original = 'ddraw.dll.original';

var
  DataNames, DataKept: TStringList;   { the data files seen, and each '1' kept (the new one as .new) or '0' replaced }

{ ---- Finding the game through Steam ---- }

function SteamRoot(): String;
begin
  if not RegQueryStringValue(HKCU, 'Software\Valve\Steam', 'SteamPath', Result) then
    if not RegQueryStringValue(HKLM, 'SOFTWARE\WOW6432Node\Valve\Steam', 'InstallPath', Result) then
      Result := ExpandConstant('{commonpf32}\Steam');
  StringChangeEx(Result, '/', '\', True);
end;

{ Every Steam library (libraryfolders.vdf's "path" lines), the main one first. }
function SteamLibraries(): TStringList;
var
  Lines: TArrayOfString;
  I, Q: Integer;
  S: String;
begin
  Result := TStringList.Create;
  Result.Add(SteamRoot());
  if LoadStringsFromFile(AddBackslash(SteamRoot()) + 'steamapps\libraryfolders.vdf', Lines) then
    for I := 0 to GetArrayLength(Lines) - 1 do begin
      S := Trim(Lines[I]);
      if Pos('"path"', Lowercase(S)) = 1 then begin
        S := Trim(Copy(S, 7, Length(S)));
        if (Length(S) >= 2) and (S[1] = '"') then begin
          S := Copy(S, 2, Length(S));
          Q := Pos('"', S);
          if Q > 0 then S := Copy(S, 1, Q - 1);
          StringChangeEx(S, '\\', '\', True);
          Result.Add(S);
        end;
      end;
    end;
end;

{ The GOG version: each game GOG installed has a key with its "path"; the one with the game's exe. }
function GogDir(): String;
var
  Keys: TArrayOfString;
  I: Integer;
  Path: String;
begin
  Result := '';
  if not RegGetSubkeyNames(HKLM, 'SOFTWARE\WOW6432Node\GOG.com\Games', Keys) then
    if not RegGetSubkeyNames(HKLM, 'SOFTWARE\GOG.com\Games', Keys) then Exit;
  for I := 0 to GetArrayLength(Keys) - 1 do
    if (RegQueryStringValue(HKLM, 'SOFTWARE\WOW6432Node\GOG.com\Games\' + Keys[I], 'path', Path) or
        RegQueryStringValue(HKLM, 'SOFTWARE\GOG.com\Games\' + Keys[I], 'path', Path)) and
       FileExists(AddBackslash(Path) + GameExe) then begin
      Result := RemoveBackslash(Path);
      Exit;
    end;
end;

function GameDir(Param: String): String;
var
  Libraries: TStringList;
  I: Integer;
  Gog: String;
begin
  Libraries := SteamLibraries();
  try
    Result := AddBackslash(Libraries[0]) + GameSubdir;
    for I := 0 to Libraries.Count - 1 do
      if FileExists(AddBackslash(Libraries[I]) + GameSubdir + '\' + GameExe) then begin
        Result := AddBackslash(Libraries[I]) + GameSubdir;
        Exit;
      end;
  finally
    Libraries.Free;
  end;
  { not on Steam: GOG's, if there }
  Gog := GogDir();
  if Gog <> '' then Result := Gog;
end;

{ ---- The game and EP1ReTraced must be closed ---- }

function Running(): String;
var
  Wmi, Found: Variant;
begin
  Result := '';
  try
    Wmi := CreateOleObject('WbemScripting.SWbemLocator');
    Wmi := Wmi.ConnectServer('.', 'root\CIMV2');
    Found := Wmi.ExecQuery('SELECT Name FROM Win32_Process WHERE Name = ''SWEP1RCR.EXE'' OR Name = ''EP1ReTraced.exe''');
    if Found.Count > 0 then Result := 'Star Wars Episode I Racer or EP1ReTraced is running.';
  except
    { no WMI: let Windows report a file in use instead }
  end;
end;

function WaitClosed(): Boolean;
begin
  Result := True;
  while Running() <> '' do
    if MsgBox(Running() + #13#10#13#10 + 'Close it, then click Retry.', mbError, MB_RETRYCANCEL) = IDCANCEL then begin
      Result := False;
      Exit;
    end;
end;

{ ---- ddraw.dll: ours (it exports EP1ReTracedReplay) or the game's own, kept ---- }

function IsOurs(Path: String): Boolean;
var
  Bytes: AnsiString;
begin
  Result := LoadStringFromFile(Path, Bytes) and (Pos('EP1ReTracedReplay', Bytes) > 0);
end;

procedure KeepOriginalDdraw();
var
  Dll: String;
begin
  Dll := ExpandConstant('{app}\ddraw.dll');
  if FileExists(Dll) and not IsOurs(Dll) then begin
    { the game's (again, after Steam checked the files): the newest original }
    DeleteFile(ExpandConstant('{app}\') + Original);
    if not RenameFile(Dll, ExpandConstant('{app}\') + Original) then
      RaiseException('Could not keep the game''s ddraw.dll as ' + Original + '.');
  end;
end;

{ ---- The look settings: the user's edits kept ---- }

function DataDir(): String;
begin
  Result := ExpandConstant('{app}\ep1-retraced\app\data\');
end;

function ShippedIni(): String;
begin
  Result := DataDir() + 'shipped.ini';
end;

{ Edited: there, and not what was last installed (its SHA-256 in shipped.ini). Decided once
  the copying starts (Check functions also run earlier, for the disk space, maybe before the
  folder is known; then: not edited) and kept (they run more than once). }
function DataEdited(Name: String): Boolean;
var
  Path: String;
begin
  Result := False;
  if DataKept = nil then Exit;
  if DataNames.IndexOf(Name) < 0 then begin
    Path := DataDir() + Name;
    Result := FileExists(Path) and
              (GetSHA256OfFile(Path) <> GetIniString('shipped', Name, '', ShippedIni()));
    DataNames.Add(Name);
    if Result then DataKept.Add('1') else DataKept.Add('0');
  end;
  Result := DataKept[DataNames.IndexOf(Name)] = '1';
end;

function DataReplace(Name: String): Boolean;
begin
  Result := not DataEdited(Name);
end;

{ After the copy: what was shipped recorded; a .new identical to the user's file dropped. }
procedure DataDone();
var
  I: Integer;
  Name, Path: String;
begin
  if DataKept = nil then Exit;
  for I := 0 to DataNames.Count - 1 do begin
    Name := DataNames[I];
    Path := DataDir() + Name;
    if DataKept[I] = '1' then begin
      if FileExists(Path + '.new') then begin
        SetIniString('shipped', Name, GetSHA256OfFile(Path + '.new'), ShippedIni());
        if GetSHA256OfFile(Path + '.new') = GetSHA256OfFile(Path) then DeleteFile(Path + '.new');
      end;
    end else if FileExists(Path) then
      SetIniString('shipped', Name, GetSHA256OfFile(Path), ShippedIni());
  end;
end;

{ ---- The wizard ---- }

function NextButtonClick(CurPageID: Integer): Boolean;
var
  Dev: String;
begin
  Result := True;
  if CurPageID = wpSelectDir then begin
    if not FileExists(AddBackslash(WizardDirValue()) + GameExe) then
      Result := MsgBox('There is no ' + GameExe + ' in' + #13#10 + WizardDirValue() + #13#10#13#10 +
                       'EP1ReTraced goes into the game''s folder. Install there anyway?',
                       mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES;
  end else if CurPageID = wpReady then begin
    Result := WaitClosed();
    { a development build's pointer (ep1-retraced\ep1retraced.txt) wins over the installed EP1ReTraced }
    Dev := AddBackslash(WizardDirValue()) + 'ep1-retraced\ep1retraced.txt';
    if Result and FileExists(Dev) and
       (MsgBox('ep1-retraced\ep1retraced.txt makes the game start another EP1ReTraced (a development build).' + #13#10#13#10 +
               'Use the installed one instead? (It is renamed ep1retraced.txt.off.)', mbConfirmation, MB_YESNO) = IDYES) then begin
      DeleteFile(Dev + '.off');
      RenameFile(Dev, Dev + '.off');
    end;
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssInstall then begin
    DataNames := TStringList.Create;
    DataKept := TStringList.Create;
  end;
  if CurStep = ssPostInstall then DataDone();
end;

{ ---- Uninstall ---- }

function InitializeUninstall(): Boolean;
begin
  Result := WaitClosed();
end;

{ The game's controller settings as before the mod (ddraw\src\vpad.cpp kept them beside, once): the force feedback's
  file, and the joystick's part of the control map (the keyboard's and the mouse's stay, changed since or not). }
const
  Kept = '.ep1retraced-original';
  JoystickHeading = '####### JOYSTICK MAPPINGS';

function JoystickPart(Text: String; var First, Count: Integer): Boolean;
var
  Next: Integer;
begin
  First := Pos(JoystickHeading, Text);
  Result := First > 0;
  if not Result then Exit;
  Next := Pos('#######', Copy(Text, First + 8, Length(Text)));
  if Next > 0 then Count := Next + 7 else Count := Length(Text) - First + 1;
end;

procedure RestoreControls();
var
  Dir, Before, Now: String;
  BeforeBytes, NowBytes: AnsiString;
  BeforeFirst, BeforeCount, NowFirst, NowCount: Integer;
begin
  Dir := ExpandConstant('{app}\data\config\current\');
  if FileExists(Dir + 'force.cfg' + Kept) and CopyFile(Dir + 'force.cfg' + Kept, Dir + 'force.cfg', False) then
    DeleteFile(Dir + 'force.cfg' + Kept);
  if LoadStringFromFile(Dir + 'current_control.map' + Kept, BeforeBytes) and
     LoadStringFromFile(Dir + 'current_control.map', NowBytes) then begin
    Before := String(BeforeBytes);
    Now := String(NowBytes);
    if JoystickPart(Before, BeforeFirst, BeforeCount) and JoystickPart(Now, NowFirst, NowCount) then begin
      Now := Copy(Now, 1, NowFirst - 1) + Copy(Before, BeforeFirst, BeforeCount) + Copy(Now, NowFirst + NowCount, Length(Now));
      if SaveStringToFile(Dir + 'current_control.map', AnsiString(Now), False) then DeleteFile(Dir + 'current_control.map' + Kept);
    end;
  end;
end;

{ What the user made or changed goes to the Recycle Bin, never deleted for good; Windows asks itself about what does not
  fit in it. }
type
  TFileOperation = record
    Window: HWND;
    Action: UINT;
    From, Into: String;
    Flags: Word;
    Aborted: BOOL;
    Names: HWND;
    Title: String;
  end;

function SHFileOperation(var Operation: TFileOperation): Integer;
  external 'SHFileOperationW@shell32.dll stdcall uninstallonly';

procedure Recycle(Path: String);
var
  Operation: TFileOperation;
begin
  if not FileExists(Path) and not DirExists(Path) then Exit;
  Operation.Action := 3; { FO_DELETE }
  Operation.From := Path + #0#0;
  Operation.Flags := $4050; { FOF_ALLOWUNDO, FOF_NOCONFIRMATION, FOF_WANTNUKEWARNING }
  SHFileOperation(Operation);
end;

{ What is in a folder: all but one name of it, or its files alone (Keep empty); then the folder itself, once empty. }
procedure RecycleAllBut(Dir, Keep: String);
var
  Found: TFindRec;
  Names: TStringList;
  I: Integer;
begin
  Names := TStringList.Create;
  try
    if FindFirst(Dir + '\*', Found) then
      try
        repeat
          if (Found.Name <> '.') and (Found.Name <> '..') and (CompareText(Found.Name, Keep) <> 0) and
             ((Keep <> '') or (Found.Attributes and FILE_ATTRIBUTE_DIRECTORY = 0)) then
            Names.Add(Found.Name);
        until not FindNext(Found);
      finally
        FindClose(Found);
      end;
    for I := 0 to Names.Count - 1 do Recycle(Dir + '\' + Names[I]);
  finally
    Names.Free;
  end;
  RemoveDir(Dir);
end;

{ The recordings in a folder, added to a count and a size. }
procedure CountFiles(Dir: String; var Count: Integer; var Bytes: Int64);
var
  Found: TFindRec;
  High: Int64;
begin
  if not FindFirst(Dir + '\*', Found) then Exit;
  try
    repeat
      if Found.Attributes and FILE_ATTRIBUTE_DIRECTORY = 0 then begin
        High := Found.SizeHigh;
        Count := Count + 1;
        Bytes := Bytes + High * 65536 * 65536 + Found.SizeLow;
      end;
    until not FindNext(Found);
  finally
    FindClose(Found);
  end;
end;

function SizeText(Bytes: Int64): String;
var
  Tenths: Int64;
begin
  Tenths := Bytes div 100000000;
  if Tenths >= 10 then Result := IntToStr(Tenths div 10) + '.' + IntToStr(Tenths mod 10) + ' GB'
  else if Bytes >= 1000000 then Result := IntToStr(Bytes div 1000000) + ' MB'
  else Result := 'less than 1 MB';
end;

{ The user's own files stay unless they say otherwise: their recordings asked about apart from the rest. }
procedure AskAboutFiles(Dir: String);
var
  Count: Integer;
  Bytes: Int64;
begin
  Count := 0;
  Bytes := 0;
  CountFiles(Dir + '\captures', Count, Bytes);
  CountFiles(Dir + '\app\flights', Count, Bytes);
  if (Count > 0) and
     (MsgBox('You have ' + IntToStr(Count) + ' session captures and camera flights (' + SizeText(Bytes) + ') in' + #13#10 + Dir + #13#10#13#10 +
             'Move them to the Recycle Bin? Choose No to keep them.', mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES) then begin
    Recycle(Dir + '\captures');
    Recycle(Dir + '\app\flights');
  end;
  if MsgBox('Move your EP1ReTraced settings, the looks and materials you edited, and the logs to the Recycle Bin?' + #13#10 +
            'Choose No to keep them for the next time you install it.' + #13#10#13#10 +
            'Your captures, videos and saved game are not part of this.', mbConfirmation, MB_YESNO or MB_DEFBUTTON2) <> IDYES then Exit;
  Recycle(ExpandConstant('{userappdata}\EP1ReTraced'));
  RecycleAllBut(Dir + '\app', 'flights');
  RemoveDir(Dir + '\captures'); { (when empty) }
  DelTree(Dir + '\uninstall', True, True, True); { (the uninstaller's own) }
  RecycleAllBut(Dir, '');
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  App: String;
begin
  if CurUninstallStep <> usPostUninstall then Exit;
  App := ExpandConstant('{app}\');
  RestoreControls();
  { the game's own ddraw.dll back }
  if FileExists(App + Original) then begin
    if FileExists(App + 'ddraw.dll') and IsOurs(App + 'ddraw.dll') then DeleteFile(App + 'ddraw.dll');
    if not FileExists(App + 'ddraw.dll') then RenameFile(App + Original, App + 'ddraw.dll');
  end;
  if DirExists(App + 'ep1-retraced') and not UninstallSilent() then AskAboutFiles(App + 'ep1-retraced');
end;
