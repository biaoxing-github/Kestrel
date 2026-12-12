<#
.SYNOPSIS
  用已安装的固定版本Inno Setup构建当前win-release安装包；不下载工具。
.EXAMPLE
  pwsh -NoProfile -File tools/package.ps1 -Iscc 'C:\tools\Inno Setup 6\ISCC.exe'
#>
param([string]$Iscc = $env:KESTREL_ISCC, [ValidateSet('Rust','Qt')][string]$Ui = 'Rust')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$toolchain = Get-Content -LiteralPath "$root\packaging\windows\toolchain.json" -Raw | ConvertFrom-Json
if (-not $Iscc) { $Iscc = (Get-Command ISCC.exe -ErrorAction SilentlyContinue).Source }
if (-not $Iscc -or -not (Test-Path -LiteralPath $Iscc)) {
    throw "找不到Inno Setup $($toolchain.innoSetup.version)。请用-Iscc或KESTREL_ISCC指定ISCC.exe；下载：$($toolchain.innoSetup.url)"
}
# 打包版本跟随所选工作台的源版本；Inno 的内置 Ver 则核对实际编译器。
if ($Ui -eq 'Rust') {
    $manifest = Get-Content -LiteralPath "$root/rust-ui/Cargo.toml" -Raw
    if ($manifest -notmatch '(?m)^version = "([0-9]+\.[0-9]+\.[0-9]+)"\r?$') { throw 'Rust 工作台版本未找到' }
    $appVersion = $Matches[1]
    $payload = "$root\dist\app-rust"
    $variant = @('/DRustPayload=1')
} else {
    $cmake = Get-Content -LiteralPath "$root\CMakeLists.txt" -Raw
    if ($cmake -notmatch 'project\(kestrel\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') { throw 'Qt 项目版本未找到' }
    $appVersion = $Matches[1]
    $payload = "$root\dist\app"
    $variant = @()
}
$innoVersion = [version]$toolchain.innoSetup.version
& "$PSScriptRoot\dev.ps1" -Ui $Ui -Preset win-release -Deploy
if ($LASTEXITCODE) { throw "程序构建失败：$LASTEXITCODE" }
$out = Join-Path $root 'dist\installer'
New-Item -ItemType Directory -Path $out -Force | Out-Null
& $Iscc "/DInnoMajor=$($innoVersion.Major)" "/DInnoMinor=$($innoVersion.Minor)" "/DInnoPatch=$($innoVersion.Build)" "/DAppVersion=$appVersion" "/DPayloadDir=$payload" @variant "/O$out" "$root\packaging\windows\kestrel.iss"
if ($LASTEXITCODE) { throw "Inno编译失败：$LASTEXITCODE" }
Write-Host "安装包：$out\Kestrel-$appVersion-windows-x64-setup.exe"
