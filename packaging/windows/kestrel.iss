; Kestrel按用户安装；运行数据和安装文件分开，卸载只处理本产品拥有的对象。
#if Ver != EncodeVer(Int(InnoMajor), Int(InnoMinor), Int(InnoPatch))
  #error 编译器版本必须与toolchain.json一致
#endif
#ifndef AppVersion
  #error AppVersion 必须由 tools/package.ps1 传入
#endif
#ifndef PayloadDir
  #error PayloadDir 必须指向本轮部署目录
#endif
#ifdef RustPayload
  #define AppIcon "kestrel.ico"
#else
  #define AppIcon "kestrel.exe"
#endif
#define Extensions ".txt .md .markdown .log .json .jsonc .toml .yaml .yml .xml .ini .cfg .conf .go .py .rs .java .c .h .cc .cpp .cxx .hpp .hxx .cmake .gradle .kts .js .ts .jsx .tsx .html .css .sql .sh .ps1 .bat .cmd"

[Setup]
AppId={{787CF2B0-6199-4DE6-AC90-43392790CD90}
AppName=Kestrel
AppVersion={#AppVersion}
AppPublisher=Kestrel
DefaultDirName={localappdata}\Programs\Kestrel
DisableDirPage=no
UsePreviousAppDir=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64os
ArchitecturesInstallIn64BitMode=x64os
MinVersion=10.0.22000
UninstallDisplayIcon={app}\{#AppIcon}
SetupIconFile=kestrel.ico
OutputBaseFilename=Kestrel-{#AppVersion}-windows-x64-setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
ChangesAssociations=yes
CloseApplications=no
RestartApplications=no
SetupMutex=Kestrel.PerUser.Setup
UninstallLogging=yes

[Languages]
Name: "chinesesimplified"; MessagesFile: "languages\ChineseSimplified.isl"

[Tasks]
Name: "fileassoc"; Description: "将 Kestrel 添加到文本和代码文件的打开方式"
Name: "filecontext"; Description: "添加文件右键菜单：用 Kestrel 打开"
Name: "foldercontext"; Description: "添加文件夹及背景右键菜单：用 Kestrel 打开"
Name: "desktopicon"; Description: "创建桌面快捷方式"

[Files]
Source: "{#PayloadDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{userprograms}\Kestrel"; Filename: "{app}\kestrel.exe"; IconFilename: "{app}\{#AppIcon}"; WorkingDir: "{%USERPROFILE}"
Name: "{userdesktop}\Kestrel"; Filename: "{app}\kestrel.exe"; IconFilename: "{app}\{#AppIcon}"; WorkingDir: "{%USERPROFILE}"; Tasks: desktopicon

[InstallDelete]
Type: files; Name: "{userdesktop}\Kestrel.lnk"; Tasks: not desktopicon

[Registry]
; 重装时取消某项也撤掉该产品原有登记，不改变扩展名的默认应用。
Root: HKCU; Subkey: "Software\Classes\Kestrel.Text"; Flags: deletekey; Tasks: not fileassoc
Root: HKCU; Subkey: "Software\Classes\Applications\kestrel.exe"; Flags: deletekey; Tasks: not fileassoc
Root: HKCU; Subkey: "Software\Classes\*\shell\Kestrel.Open"; Flags: deletekey; Tasks: not filecontext
Root: HKCU; Subkey: "Software\Classes\Directory\shell\Kestrel.Open"; Flags: deletekey; Tasks: not foldercontext
Root: HKCU; Subkey: "Software\Classes\Directory\Background\shell\Kestrel.Open"; Flags: deletekey; Tasks: not foldercontext
Root: HKCU; Subkey: "Software\Classes\Kestrel.Text"; ValueType: string; ValueData: "Kestrel 文本文档"; Flags: uninsdeletekey; Tasks: fileassoc
Root: HKCU; Subkey: "Software\Classes\Kestrel.Text\DefaultIcon"; ValueType: string; ValueData: """{app}\{#AppIcon}"",0"; Tasks: fileassoc
Root: HKCU; Subkey: "Software\Classes\Kestrel.Text\shell\open"; ValueType: string; ValueName: "MultiSelectModel"; ValueData: "Single"; Tasks: fileassoc
Root: HKCU; Subkey: "Software\Classes\Kestrel.Text\shell\open\command"; ValueType: string; ValueData: """{app}\kestrel.exe"" ""%1"""; Tasks: fileassoc
Root: HKCU; Subkey: "Software\Classes\Applications\kestrel.exe"; Flags: uninsdeletekey; Tasks: fileassoc
Root: HKCU; Subkey: "Software\Classes\Applications\kestrel.exe\shell\open"; ValueType: string; ValueName: "MultiSelectModel"; ValueData: "Single"; Tasks: fileassoc
Root: HKCU; Subkey: "Software\Classes\Applications\kestrel.exe\shell\open\command"; ValueType: string; ValueData: """{app}\kestrel.exe"" ""%1"""; Tasks: fileassoc
; 一份扩展清单生成打开方式候选，卸载仅删除本产品的值，父键只在空时清理。
#sub ExtensionEntry
Root: HKCU; Subkey: "Software\Classes\{#Extension}\OpenWithProgids"; ValueName: "Kestrel.Text"; Flags: deletevalue; Tasks: not fileassoc
Root: HKCU; Subkey: "Software\Classes\{#Extension}\OpenWithProgids"; ValueType: string; ValueName: "Kestrel.Text"; ValueData: ""; Flags: uninsdeletevalue uninsdeletekeyifempty; Tasks: fileassoc
Root: HKCU; Subkey: "Software\Classes\{#Extension}"; Flags: uninsdeletekeyifempty; Tasks: fileassoc
Root: HKCU; Subkey: "Software\Classes\Applications\kestrel.exe\SupportedTypes"; ValueType: string; ValueName: "{#Extension}"; ValueData: ""; Tasks: fileassoc
#endsub
#define RemainingExtensions ""
#define Extension ""
#for {RemainingExtensions = Extensions + " "; Len(RemainingExtensions) > 0; RemainingExtensions = Copy(RemainingExtensions, Pos(" ", RemainingExtensions) + 1)} Extension = Copy(RemainingExtensions, 1, Pos(" ", RemainingExtensions) - 1), ExtensionEntry
Root: HKCU; Subkey: "Software\Classes\*\shell\Kestrel.Open"; ValueType: string; ValueData: "用 Kestrel 打开"; Flags: uninsdeletekey; Tasks: filecontext
Root: HKCU; Subkey: "Software\Classes\*\shell\Kestrel.Open"; ValueType: string; ValueName: "Icon"; ValueData: "{app}\{#AppIcon}"; Tasks: filecontext
Root: HKCU; Subkey: "Software\Classes\*\shell\Kestrel.Open"; ValueType: string; ValueName: "MultiSelectModel"; ValueData: "Single"; Tasks: filecontext
Root: HKCU; Subkey: "Software\Classes\*\shell\Kestrel.Open\command"; ValueType: string; ValueData: """{app}\kestrel.exe"" ""%1"""; Tasks: filecontext
Root: HKCU; Subkey: "Software\Classes\Directory\shell\Kestrel.Open"; ValueType: string; ValueData: "用 Kestrel 打开"; Flags: uninsdeletekey; Tasks: foldercontext
Root: HKCU; Subkey: "Software\Classes\Directory\shell\Kestrel.Open"; ValueType: string; ValueName: "Icon"; ValueData: "{app}\{#AppIcon}"; Tasks: foldercontext
Root: HKCU; Subkey: "Software\Classes\Directory\shell\Kestrel.Open\command"; ValueType: string; ValueData: """{app}\kestrel.exe"" ""%1"""; Tasks: foldercontext
Root: HKCU; Subkey: "Software\Classes\Directory\Background\shell\Kestrel.Open"; ValueType: string; ValueData: "用 Kestrel 打开"; Flags: uninsdeletekey; Tasks: foldercontext
Root: HKCU; Subkey: "Software\Classes\Directory\Background\shell\Kestrel.Open"; ValueType: string; ValueName: "Icon"; ValueData: "{app}\{#AppIcon}"; Tasks: foldercontext
Root: HKCU; Subkey: "Software\Classes\Directory\Background\shell\Kestrel.Open\command"; ValueType: string; ValueData: """{app}\kestrel.exe"" ""%V"""; Tasks: foldercontext

[Code]
const
  ErrorMoreData = 234;
  FileAttributeDirectory = $10;
  FileAttributeReparsePoint = $400;

var
  RemoveServers: Boolean;
  ServerLocks: array of THandle;

function RmStartSession(var Session: LongWord; Flags: LongWord; Key: String): LongWord;
  external 'RmStartSession@rstrtmgr.dll stdcall';
function RmRegisterResources(Session: LongWord; Count: LongWord; var FilePointer: LongInt;
  AppCount: LongWord; Apps: LongInt; ServiceCount: LongWord; Services: LongInt): LongWord;
  external 'RmRegisterResources@rstrtmgr.dll stdcall';
function RmGetList(Session: LongWord; var Needed, Count: LongWord; ProcessInfo: LongInt; var RebootReasons: LongWord): LongWord;
  external 'RmGetList@rstrtmgr.dll stdcall';
function RmEndSession(Session: LongWord): LongWord;
  external 'RmEndSession@rstrtmgr.dll stdcall';
function OpenLock(Name: String; Access, Share: LongWord; Security: LongInt;
  Creation, Flags: LongWord; Template: THandle): THandle;
  external 'CreateFileW@kernel32.dll stdcall';
function CloseLock(Handle: THandle): Boolean;
  external 'CloseHandle@kernel32.dll stdcall';

procedure ReleaseServerLocks;
var I: Integer;
begin
  for I := 0 to GetArrayLength(ServerLocks) - 1 do CloseLock(ServerLocks[I]);
  SetArrayLength(ServerLocks, 0);
end;

function HoldServerLocks: String;
var Find: TFindRec; Handle: THandle; Path: String; Index: Integer;
begin
  Result := '';
  Path := ExpandConstant('{localappdata}\Kestrel\servers\');
  if FindFirst(Path + '.install-*.lock', Find) then begin
    try
      repeat
        Handle := OpenLock(Path + Find.Name, $C0000000, 0, 0, 3, $80, 0);
        if Handle = THandle(-1) then begin
          Result := '语言服务安装仍在进行或锁文件不可访问：' + Path + Find.Name + #13#10 +
            '请关闭其他 Kestrel 实例后再卸载。';
          Exit;
        end;
        Index := GetArrayLength(ServerLocks);
        SetArrayLength(ServerLocks, Index + 1);
        ServerLocks[Index] := Handle;
      until not FindNext(Find);
    finally
      FindClose(Find);
    end;
  end;
end;

procedure RegisterFiles(Session: LongWord; const Directory: String);
var Find: TFindRec; Path, Extension: String; Address: LongInt; Code: LongWord;
begin
  if not DirExists(Directory) then Exit;
  if FindFirst(AddBackslash(Directory) + '*', Find) then begin
    try
      repeat
        if (Find.Name <> '.') and (Find.Name <> '..') then begin
          Path := AddBackslash(Directory) + Find.Name;
          if (Find.Attributes and FileAttributeReparsePoint) <> 0 then
            RaiseException('目录中包含链接，请先移走后再操作：' + Path);
          if (Find.Attributes and FileAttributeDirectory) <> 0 then RegisterFiles(Session, Path)
          else begin
            Extension := Lowercase(ExtractFileExt(Path));
            if ((Extension = '.exe') or (Extension = '.dll')) and
              (CompareText(Path, ExpandConstant('{uninstallexe}')) <> 0) then begin
              Address := CastStringToInteger(Path);
              Code := RmRegisterResources(Session, 1, Address, 0, 0, 0, 0);
              if Code <> 0 then RaiseException(Format('检查占用失败：%s，Win32 %d', [Path, Code]));
            end;
          end;
        end;
      until not FindNext(Find);
    finally
      FindClose(Find);
    end;
  end;
end;

function OccupiedFiles(IncludeServers: Boolean): String;
var Session, Code, Needed, Count, Reasons: LongWord; Key: String;
begin
  Result := '';
  Key := StringOfChar(#0, 33);
  Code := RmStartSession(Session, 0, Key);
  if Code <> 0 then begin Result := Format('无法检查程序占用，Win32 %d', [Code]); Exit; end;
  try
    RegisterFiles(Session, ExpandConstant('{app}'));
    if IncludeServers then RegisterFiles(Session, ExpandConstant('{localappdata}\Kestrel\servers'));
    Needed := 0; Count := 0; Reasons := 0;
    Code := RmGetList(Session, Needed, Count, 0, Reasons);
    if (Code = ErrorMoreData) or (Needed > 0) then
      Result := 'Kestrel 或语言服务仍在使用待修改的文件。请保存文档并正常退出所有相关实例后重试。'
    else if Code <> 0 then Result := Format('检查程序占用失败，Win32 %d', [Code]);
  except
    Result := GetExceptionMessage;
  end;
  RmEndSession(Session);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := OccupiedFiles(False);
end;

function ConfirmUninstallOptions: Boolean;
var Form: TSetupForm; Text, ServerPath: TNewStaticText; Check: TNewCheckBox; ContinueButton, CancelButton: TNewButton;
begin
  Result := True;
  RemoveServers := False;
  if UninstallSilent then Exit;
  Form := CreateCustomForm(490, 220, False, False);
  try
    Form.Caption := '卸载 Kestrel';
    Text := TNewStaticText.Create(Form); Text.Parent := Form;
    Text.SetBounds(ScaleX(16), ScaleY(16), ScaleX(458), ScaleY(80));
    Text.AutoSize := False; Text.WordWrap := True;
    Text.Caption := '将删除程序、快捷方式及 Kestrel 注册的打开方式。' + #13#10 +
      '设置、会话、未保存备份、日志和用户项目都会保留。' + #13#10 +
      ExpandConstant('{localappdata}\Kestrel Rust') + #13#10 +
      ExpandConstant('{localappdata}\Kestrel') + #13#10 + ExpandConstant('{userappdata}\Kestrel');
    Check := TNewCheckBox.Create(Form); Check.Parent := Form;
    Check.SetBounds(ScaleX(16), ScaleY(103), ScaleX(458), ScaleY(24));
    Check.Caption := '同时删除 Kestrel 下载的语言服务（下次使用需重新下载）';
    ServerPath := TNewStaticText.Create(Form); ServerPath.Parent := Form;
    ServerPath.SetBounds(ScaleX(36), ScaleY(130), ScaleX(438), ScaleY(36));
    ServerPath.AutoSize := False; ServerPath.WordWrap := True;
    ServerPath.Caption := ExpandConstant('{localappdata}\Kestrel\servers');
    Check.Checked := False;
    ContinueButton := TNewButton.Create(Form); ContinueButton.Parent := Form;
    ContinueButton.SetBounds(ScaleX(285), ScaleY(175), ScaleX(90), ScaleY(28));
    ContinueButton.Caption := '继续卸载'; ContinueButton.ModalResult := mrOk;
    CancelButton := TNewButton.Create(Form); CancelButton.Parent := Form;
    CancelButton.SetBounds(ScaleX(385), ScaleY(175), ScaleX(90), ScaleY(28));
    CancelButton.Caption := '取消'; CancelButton.ModalResult := mrCancel; CancelButton.Cancel := True;
    Form.ActiveControl := CancelButton;
    Result := Form.ShowModal = mrOk;
    RemoveServers := Result and Check.Checked;
  finally
    Form.Free;
  end;
end;

function InitializeUninstall: Boolean;
var Error: String;
begin
  Result := ConfirmUninstallOptions;
  if not Result then Exit;
  if RemoveServers then Error := HoldServerLocks else Error := '';
  if Error = '' then Error := OccupiedFiles(RemoveServers);
  Result := Error = '';
  if not Result then begin
    ReleaseServerLocks;
    Log(Error);
    if not UninstallSilent then MsgBox(Error, mbError, MB_OK);
  end;
end;

procedure CurUninstallStepChanged(Step: TUninstallStep);
var Directory, Message: String; Find: TFindRec;
begin
  if (Step = usUninstall) and RemoveServers then begin
    Directory := ExpandConstant('{localappdata}\Kestrel\servers');
    { 删除服务内容期间保留已有安装锁，最后才释放并清理锁文件及根目录。 }
    if FindFirst(AddBackslash(Directory) + '*', Find) then begin
      try
        repeat
          if (Find.Name <> '.') and (Find.Name <> '..') and
            not ((Pos('.install-', Find.Name) = 1) and (ExtractFileExt(Find.Name) = '.lock')) then begin
            if not DelTree(AddBackslash(Directory) + Find.Name,
              (Find.Attributes and FileAttributeDirectory) <> 0, True, True) then
              RaiseException('语言服务未能全部清理：' + AddBackslash(Directory) + Find.Name);
          end;
        until not FindNext(Find);
      finally
        FindClose(Find);
      end;
    end;
    ReleaseServerLocks;
    { 释放后只删锁文件，再移除空目录；若新任务创建了内容，不递归删除它。 }
    if DirExists(Directory) and
      (not DelTree(AddBackslash(Directory) + '.install-*.lock', False, True, False) or
       not RemoveDir(Directory)) then
      RaiseException('语言服务未能全部清理：' + Directory);
  end;
  if Step = usPostUninstall then begin
    Message := '用户数据保留在：' + #13#10 + ExpandConstant('{localappdata}\Kestrel Rust') + #13#10 +
      ExpandConstant('{localappdata}\Kestrel') + #13#10 +
      ExpandConstant('{userappdata}\Kestrel');
    if DirExists(ExpandConstant('{app}')) then
      Message := Message + #13#10 + '安装目录中仍有文件（卸载器结束后再核对）：' + ExpandConstant('{app}');
    Log(Message);
    if not UninstallSilent then MsgBox(Message, mbInformation, MB_OK);
  end;
end;

procedure DeinitializeUninstall;
begin
  ReleaseServerLocks;
end;
