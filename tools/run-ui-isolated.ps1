<# 在不可见的 Windows 桌面中运行原生 UI 验证。不会切换输入桌面。 #>
param(
    [Parameter(Mandatory)][ValidateSet('rust','qt-large-file','benchmark','analysis','installed-startup','installer')][string]$Suite,
    [Parameter(Mandatory)][string]$Output,
    [string[]]$Cases,
    [ValidateRange(3,200)][int]$Runs = 12,
    [string]$Winc,
    [ValidateRange(1,10)][int]$MemoryRuns=5,
    [string[]]$MemoryCases,
    [switch]$FastTree,
    [switch]$ScreenshotsOnly,
    [string]$QtProbe,
    [string]$RustExecutable,
    [string]$InstalledExecutable,
    [string]$ExpectedVersion,
    [string]$Installer,
    [string]$InstallDir,
    [string]$InstallTasks
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$out = [IO.Directory]::CreateDirectory($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output)).FullName
$desktop = 'KestrelUiTest-' + [Guid]::NewGuid().ToString('N')
$log = Join-Path $out "$desktop.log"

Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;

public static class RunIsolatedUi {
    [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)]
    struct StartupInfo {
        public int size;
        public string reserved, desktop, title;
        public uint x, y, width, height, columns, rows, fill, flags;
        public ushort show, reservedSize;
        public IntPtr reservedData, stdin, stdout, stderr;
    }
    [StructLayout(LayoutKind.Sequential)]
    struct ProcessInfo {
        public IntPtr process, thread;
        public int pid, tid;
    }
    [DllImport("user32", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern IntPtr CreateDesktop(string name, IntPtr device, IntPtr mode, uint flags, uint access, IntPtr security);
    [DllImport("user32")] static extern bool CloseDesktop(IntPtr desktop);
    [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern bool CreateProcess(string app, StringBuilder command, IntPtr pa, IntPtr ta, bool inherit,
        uint flags, IntPtr env, string dir, ref StartupInfo startup, out ProcessInfo process);
    [DllImport("kernel32")] static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32", SetLastError=true)] static extern uint WaitForSingleObject(IntPtr handle, uint ms);
    [DllImport("kernel32", SetLastError=true)] static extern bool GetExitCodeProcess(IntPtr handle, out int exit);

    public static int Run(string name, string pwsh, string encoded, string dir, uint timeoutMs) {
        // 子进程在创建时就绑定新桌面；失败时不在默认桌面重试。
        var desktop = CreateDesktop(name, IntPtr.Zero, IntPtr.Zero, 0, 0x10000000, IntPtr.Zero);
        if (desktop == IntPtr.Zero) throw new Win32Exception();
        try {
            var startup = new StartupInfo { size = Marshal.SizeOf<StartupInfo>(), desktop = name };
            var command = new StringBuilder("\"" + pwsh + "\" -NoProfile -NonInteractive -EncodedCommand " + encoded);
            ProcessInfo owned;
            if (!CreateProcess(pwsh, command, IntPtr.Zero, IntPtr.Zero, false, 0x08000000,
                               IntPtr.Zero, dir, ref startup, out owned))
                throw new Win32Exception();
            CloseHandle(owned.thread);
            try {
                var waited = WaitForSingleObject(owned.process, timeoutMs);
                if (waited == 258) {
                    using (var child = Process.GetProcessById(owned.pid)) {
                        child.Kill(true);
                        child.WaitForExit();
                    }
                    throw new TimeoutException("隔离桌面验证超过 " + timeoutMs / 1000 + " 秒");
                }
                int exit;
                if (waited != 0 || !GetExitCodeProcess(owned.process, out exit)) throw new Win32Exception();
                return exit;
            } finally {
                CloseHandle(owned.process);
            }
        } finally {
            CloseDesktop(desktop);
        }
    }
}
'@

function Quote-Argument([string]$Value) { "'" + $Value.Replace("'", "''") + "'" }
$native = Quote-Argument (Join-Path $PSScriptRoot 'ui-comparison-native.ps1')
$argsOut = Quote-Argument $out
$action = switch ($Suite) {
    'qt-large-file' {
        $command="& ./tools/test-qt-large-file.ps1 -Output $argsOut"
        if($QtProbe){$command+=' -Executable '+(Quote-Argument (Resolve-Path -LiteralPath $QtProbe).Path)}
        $command
    }
    'rust' {
        $command = "& ./tools/test-rust-ui.ps1 -Output $argsOut"
        if ($RustExecutable) { $command += ' -Executable ' + (Quote-Argument (Resolve-Path -LiteralPath $RustExecutable).Path) }
        if ($Cases) { $command += ' -Cases @(' + (($Cases | ForEach-Object {Quote-Argument $_}) -join ',') + ')' }
        $command
    }
    'benchmark' {
        if (!$Winc) { throw '基准需要提供独立的 Winc 便携版路径' }
        $command = "& ./tools/compare-ui.ps1 -Output $argsOut -Runs $Runs -Winc $(Quote-Argument (Resolve-Path -LiteralPath $Winc).Path)"
        if ($ScreenshotsOnly) { $command += ' -ScreenshotsOnly' }
        $command
    }
    'analysis' {
        if (!$Winc) { throw '分析需要本轮 Winc 便携版路径' }
        $command="& ./tools/analyze-ui-performance.ps1 -Output $argsOut -MemoryRuns $MemoryRuns -ReadyRuns $Runs -Winc $(Quote-Argument (Resolve-Path -LiteralPath $Winc).Path)"
        if ($Cases) { $command += ' -Sections @(' + (($Cases | ForEach-Object {Quote-Argument $_}) -join ',') + ')' }
        if ($MemoryCases) { $command += ' -MemoryCases @(' + (($MemoryCases | ForEach-Object {Quote-Argument $_}) -join ',') + ')' }
        if ($FastTree) { $command += ' -FastTree' }
        $command
    }
    'installed-startup' {
        $path = Quote-Argument (Resolve-Path -LiteralPath $InstalledExecutable).ProviderPath
        $command = "& ./tools/test-installed-startup.ps1 -Executable $path -Output $argsOut -Runs $Runs"
        if ($ExpectedVersion) { $command += ' -ExpectedVersion ' + (Quote-Argument $ExpectedVersion) }
        $command
    }
    'installer' {
        $path = Quote-Argument (Resolve-Path -LiteralPath $Installer).ProviderPath
        $dir = Quote-Argument "/DIR=$InstallDir"
        $tasks = Quote-Argument "/TASKS=$InstallTasks"
        $setupLog = Quote-Argument "/LOG=$out/setup.log"
        # 直接启动并等待安装器，沿用隔离桌面而非通过 ShellExecute 分派。
        '& { $p = Start-ComparisonProcess ' + $path + ' $PWD.ProviderPath @("/VERYSILENT","/SUPPRESSMSGBOXES","/NORESTART","/NOCLOSEAPPLICATIONS",' + $dir + ',' + $tasks + ',' + $setupLog + '); $p.WaitForExit(); exit $p.ExitCode }'
    }
}
$child = @"
& {
    `$ErrorActionPreference = 'Stop'
    [Console]::OutputEncoding = [Text.UTF8Encoding]::new(`$false)
    try {
        `$env:KESTREL_TEST_DESKTOP = '$desktop'
        . $native
        Assert-ComparisonDesktop
        Write-Output "验证桌面：$desktop；输入桌面：`$([CompareWindow]::InputDesktopName())"
        $action
        exit [int]`$LASTEXITCODE
    } catch {
        Write-Output (`$_.ToString())
        Write-Output `$_.ScriptStackTrace
        exit 1
    }
} *> $(Quote-Argument $log)
"@
$encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($child))
try {
    # Rust 的多进程桌面场景独立于 Qt 的 30 秒 --self-test 预算。
    $timeoutMs = switch ($Suite) {
        # 既有场景实测约 355 秒，另留完整导航回归的时间；单项超时保持不变。
        'rust' { 420000 }
        # 每轮最多六个场景、三款程序，每个进程至少采样七秒。
        'analysis' { 240000 + 180000 * $MemoryRuns + 6000 * $Runs }
        default { [Math]::Max(240000, $Runs * 15000) }
    }
    $code = [RunIsolatedUi]::Run($desktop, (Join-Path $PSHOME 'pwsh.exe'), $encoded, $root, $timeoutMs)
} finally {
    if (Test-Path -LiteralPath $log) { Get-Content -LiteralPath $log -Encoding utf8 }
}
exit $code
