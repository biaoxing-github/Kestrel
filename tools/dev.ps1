<#
.SYNOPSIS
  进入 MSVC 开发环境并构建 Kestrel（CMake / Ninja / cl 默认不在 PATH 上）。

.EXAMPLE
  pwsh tools/dev.ps1                  # 构建 win-dev（RelWithDebInfo）
  pwsh tools/dev.ps1 -SelfTest        # 构建后运行 --self-test，退出码 = 失败项数
  pwsh tools/dev.ps1 -Run             # 构建后启动编辑器
  pwsh tools/dev.ps1 -Preset win-release -Deploy   # 发布构建并部署Qt/VC依赖到 dist/app/
#>
param(
    [ValidateSet('win-dev', 'win-release')] [string]$Preset = 'win-dev',
    [switch]$Run,
    [switch]$SelfTest,
    [switch]$Deploy,
    [string]$TestWorkspace = (Split-Path $PSScriptRoot -Parent)
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent

if (-not $env:KESTREL_QT_DIR) { throw '请将 KESTREL_QT_DIR 设为 Qt 6.8.3 的 msvc2022_64 目录' }
if (-not (Test-Path "$env:KESTREL_QT_DIR\bin\Qt6Core.dll")) { throw "找不到 Qt：$env:KESTREL_QT_DIR（可设置环境变量 KESTREL_QT_DIR）" }

if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { throw '找不到带 MSVC x64 工具的 Visual Studio / Build Tools' }
    $env:PATH = "$(Split-Path $vswhere);$env:PATH"   # VsDevCmd 内部还会调用 vswhere
    Import-Module "$vs\Common7\Tools\Microsoft.VisualStudio.DevShell.dll"
    Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=amd64 -host_arch=amd64 -no_logo' | Out-Null
}

Push-Location $root
try {
    # CMake 的 MSVC 前缀探测与 Ninja 必须使用同一代码页，否则构建成功也可能漏掉头文件依赖。
    Add-Type @'
using System.Runtime.InteropServices;
namespace Kestrel.Build {
    public static class ConsoleCodePage {
        [DllImport("kernel32.dll")] public static extern uint GetConsoleCP();
        [DllImport("kernel32.dll")] public static extern uint GetConsoleOutputCP();
        [DllImport("kernel32.dll")] public static extern uint GetOEMCP();
    }
}
'@
    $inputCodePage = [int][Kestrel.Build.ConsoleCodePage]::GetConsoleCP()
    $outputCodePage = [int][Kestrel.Build.ConsoleCodePage]::GetConsoleOutputCP()
    $oemCodePage = [int][Kestrel.Build.ConsoleCodePage]::GetOEMCP()
    try {
        # .NET 同时更新控制台代码页和 PowerShell 管道解码；无控制台时不设置代码页。
        if ($inputCodePage -and $inputCodePage -ne $oemCodePage) {
            [Console]::InputEncoding = [Text.Encoding]::GetEncoding($oemCodePage)
        }
        if ($outputCodePage -and $outputCodePage -ne $oemCodePage) {
            [Console]::OutputEncoding = [Text.Encoding]::GetEncoding($oemCodePage)
        }
        cmake --preset $Preset
        if ($LASTEXITCODE) { throw 'CMake 配置失败' }
        cmake --build --preset $Preset
        if ($LASTEXITCODE) { throw '构建失败' }
    }
    finally {
        # 输入和输出的原值可能不同，分别恢复；运行、部署及自检沿用调用者环境。
        if ($inputCodePage -and $inputCodePage -ne $oemCodePage) {
            [Console]::InputEncoding = [Text.Encoding]::GetEncoding($inputCodePage)
        }
        if ($outputCodePage -and $outputCodePage -ne $oemCodePage) {
            [Console]::OutputEncoding = [Text.Encoding]::GetEncoding($outputCodePage)
        }
    }

    $exe = Join-Path $root "build\$Preset\kestrel.exe"
    $env:PATH = "$env:KESTREL_QT_DIR\bin;$env:PATH"

    if ($Deploy) {
        & "$PSScriptRoot\deploy.ps1" -Executable $exe -QtDir $env:KESTREL_QT_DIR
    }
    if ($SelfTest) {
        $workspace = (Resolve-Path -LiteralPath $TestWorkspace).ProviderPath
        $testOutput = Join-Path $workspace '.codex'
        New-Item -ItemType Directory -Path $testOutput -Force | Out-Null
        # 使用正常命名空间参数，不转发给用户正在运行的默认实例。
        $instance = 'selftest-' + [Guid]::NewGuid().ToString('N')
        # 让自检以普通应用进程环境启动；CMake 自检必须从空 INCLUDE 重新捕获 VsDevCmd 环境。
        $p = Start-Process $exe -ArgumentList @('--instance-name', $instance, '--self-test') `
            -WorkingDirectory $workspace -Environment @{ INCLUDE = '' } -PassThru -Wait
        $runLogs = @(Get-ChildItem "$env:LOCALAPPDATA\Kestrel\logs" -Directory |
            Where-Object { $_.Name.EndsWith("-$($p.Id)") })
        if ($runLogs.Count -ne 1) { throw "未找到本次自检日志（PID $($p.Id)）" }
        $archive = Join-Path $root ".codex/gates/$Preset-$($p.Id)"
        New-Item $archive -ItemType Directory -Force | Out-Null
        Copy-Item "$($runLogs[0].FullName)\*.log" $archive
        if (Test-Path "$testOutput\lsp-selftest.log") {
            Copy-Item "$testOutput\lsp-selftest.log" "$archive\lsp-selftest.log"
        }
        Get-Content "$($runLogs[0].FullName)\app.log" -Encoding utf8
        Write-Host "本次自检日志（仅本机）：$archive"
        Write-Host "self-test 退出码：$($p.ExitCode)"
        exit $p.ExitCode
    }
    if ($Run) { Start-Process $exe }
}
finally {
    Pop-Location
}
