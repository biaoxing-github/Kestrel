<#
.SYNOPSIS
  用已安装的固定版本Inno Setup构建当前win-release安装包；不下载工具。
.EXAMPLE
  pwsh -NoProfile -File tools/package.ps1 -Iscc 'C:\tools\Inno Setup 6\ISCC.exe'
#>
param([string]$Iscc = $env:KESTREL_ISCC)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$toolchain = Get-Content -LiteralPath "$root\packaging\windows\toolchain.json" -Raw | ConvertFrom-Json
if (-not $Iscc) { $Iscc = (Get-Command ISCC.exe -ErrorAction SilentlyContinue).Source }
if (-not $Iscc -or -not (Test-Path -LiteralPath $Iscc)) {
    throw "找不到Inno Setup $($toolchain.innoSetup.version)。请用-Iscc或KESTREL_ISCC指定ISCC.exe；下载：$($toolchain.innoSetup.url)"
}
# 不使用PE中的0.0.0.0版本资源，.iss中的内置Ver在编译时核对实际编译器。
$cmake = Get-Content -LiteralPath "$root\CMakeLists.txt" -Raw
if ($cmake -notmatch 'project\(kestrel\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') { throw 'CMake项目版本未找到' }
$appVersion = $Matches[1]
$innoVersion = [version]$toolchain.innoSetup.version
if (-not $env:KESTREL_QT_DIR) { throw '请将 KESTREL_QT_DIR 设为 Qt 6.8.3 的 msvc2022_64 目录' }
$qtCore = Join-Path $env:KESTREL_QT_DIR 'bin\Qt6Core.dll'
if ((Get-Item -LiteralPath $qtCore).VersionInfo.FileVersion -ne '6.8.3.0') {
    throw '请用 Windows x64 的 Qt 6.8.3 构建，确保 DLL 与随包的源码、许可一致'
}
& "$PSScriptRoot\dev.ps1" -Preset win-release -Deploy
$out = Join-Path $root 'dist\installer'
New-Item -ItemType Directory -Path $out -Force | Out-Null
& $Iscc "/DInnoMajor=$($innoVersion.Major)" "/DInnoMinor=$($innoVersion.Minor)" "/DInnoPatch=$($innoVersion.Build)" "/DAppVersion=$appVersion" "/DPayloadDir=$root\dist\app" "/O$out" "$root\packaging\windows\kestrel.iss"
if ($LASTEXITCODE) { throw "Inno编译失败：$LASTEXITCODE" }
Write-Host "安装包：$out\Kestrel-$appVersion-windows-x64-setup.exe"
