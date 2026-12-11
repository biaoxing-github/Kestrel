<# Qt 与 Rust 各自整理主程序和运行依赖，便携产物不覆盖另一版本。 #>
param(
    [Parameter(Mandatory)] [string]$Executable,
    [string]$QtDir,
    [ValidateSet('Qt','Rust')][string]$Ui = 'Qt'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$distRoot = [IO.Path]::GetFullPath((Join-Path $root 'dist'))
$subdir = if ($Ui -eq 'Rust') { 'app-rust' } else { 'app' }
$app = [IO.Path]::GetFullPath((Join-Path $distRoot $subdir))
# 只重建本脚本拥有的固定子目录，不清除dist内其他构建或用户材料。
if ((Split-Path $app -Parent) -ne $distRoot) { throw '部署目录不在dist内' }
if (Test-Path -LiteralPath $app) { Remove-Item -LiteralPath $app -Recurse -Force }
New-Item -ItemType Directory -Path $app | Out-Null
Copy-Item -LiteralPath $Executable -Destination (Join-Path $app 'kestrel.exe')

if ($Ui -eq 'Qt') {
    # Qt6.8.3在verbose=0时不会执行插件排除分支；保持verbose=1并核对最终目录。
    & "$QtDir\bin\windeployqt.exe" --release --verbose 1 --no-translations --no-compiler-runtime `
        --no-system-d3d-compiler --no-system-dxc-compiler --no-opengl-sw `
        --skip-plugin-types 'tls,networkinformation,generic' (Join-Path $app 'kestrel.exe')
    if ($LASTEXITCODE) { throw 'windeployqt失败' }
    foreach ($plugin in @('tls', 'networkinformation', 'generic')) {
        if (Test-Path -LiteralPath (Join-Path $app $plugin)) { throw "Qt排除插件仍被部署：$plugin" }
    }
}

$crt = Join-Path $env:VCToolsRedistDir 'x64\Microsoft.VC143.CRT'
if (-not (Test-Path -LiteralPath $crt)) { throw "找不到当前MSVC可再分发运行库：$crt" }
$dumpbin = (Get-Command dumpbin.exe -ErrorAction Stop).Source
# 覆盖主程序及动态插件的递归依赖，不因开发机System32已有VC DLL就省略应用本地副本。
$pending = [Collections.Generic.Queue[IO.FileInfo]]::new()
$seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
Get-ChildItem -LiteralPath $app -Recurse -File | Where-Object Extension -in '.exe', '.dll' | ForEach-Object { $pending.Enqueue($_) }
while ($pending.Count) {
    $binary = $pending.Dequeue()
    if (-not $seen.Add($binary.FullName)) { continue }
    $output = & $dumpbin /nologo /dependents $binary.FullName
    if ($LASTEXITCODE) { throw "不能读取导入依赖：$($binary.FullName)" }
    foreach ($line in $output) {
        if ($line -notmatch '^\s+([\w.-]+\.dll)\s*$') { continue }
        $name = $Matches[1]
        if ($Ui -eq 'Rust' -and $name -match '^Qt[56]') { throw "Rust 便携版意外链接 Qt：$($binary.Name) → $name" }
        $local = Join-Path $app $name
        $runtime = Join-Path $crt $name
        if (Test-Path -LiteralPath $runtime) {
            if (-not (Test-Path -LiteralPath $local)) {
                Copy-Item -LiteralPath $runtime -Destination $local
                $pending.Enqueue((Get-Item -LiteralPath $local))
            }
        } elseif (-not (Test-Path -LiteralPath $local) -and
                  $name -notmatch '^(api-ms-|ext-ms-)' -and
                  -not (Test-Path -LiteralPath (Join-Path "$env:SystemRoot\System32" $name))) {
            throw "部署缺依赖：$($binary.Name) → $name"
        }
    }
}

if ($Ui -eq 'Rust') {
    Copy-Item -LiteralPath "$root/packaging/windows/kestrel.ico" -Destination $app
    # 发布包携带 Windows 构建锁定依赖的许可原文和归属清单。
    $notices = Join-Path $root 'packaging/windows'
    Copy-Item -LiteralPath "$notices/rust-licenses" -Destination "$app/licenses" -Recurse
    Copy-Item -LiteralPath "$notices/RUST-THIRD-PARTY-NOTICES.txt" -Destination "$app/THIRD-PARTY-NOTICES.txt"
} else {
    # 两份安装包通知独立于 README，许可原文仍使用仓库中的副本。
    $notices = Join-Path $root 'packaging\windows'
    foreach ($name in 'THIRD-PARTY-NOTICES.txt', 'QT-SOURCE.txt') {
        Copy-Item -LiteralPath (Join-Path $notices $name) -Destination (Join-Path $app $name)
    }
    $licenses = Join-Path $root 'third_party\licenses'
    $destLicenses = New-Item -ItemType Directory -Path (Join-Path $app 'licenses')
    Get-ChildItem -LiteralPath $licenses | Copy-Item -Destination $destLicenses.FullName -Recurse
    $originals = @{
        'Scintilla-5.6.9.txt' = 'third_party\scintilla\License.txt'
        'Lexilla-5.5.5.txt' = 'third_party\lexilla\License.txt'
        'alacritty_terminal-0.26.0.txt' = 'third_party\alacritty_terminal\LICENSE-APACHE'
        'notify-9.0.0.txt' = 'third_party\notify\LICENSE-CC0'
        'OFL-IBMPlexSans.txt' = 'app\resources\fonts\OFL-IBMPlexSans.txt'
        'OFL-JetBrainsMono.txt' = 'app\resources\fonts\OFL-JetBrainsMono.txt'
        'Lucide-Feather.txt' = 'app\resources\icons\LICENSE-lucide.txt'
    }
    foreach ($name in $originals.Keys) {
        Copy-Item -LiteralPath (Join-Path $root $originals[$name]) -Destination (Join-Path $destLicenses.FullName $name)
    }
}
$inventory = Get-ChildItem -LiteralPath $app -Recurse -File | Sort-Object FullName | ForEach-Object {
    [ordered]@{ path = [IO.Path]::GetRelativePath($app, $_.FullName); bytes = $_.Length; version = $_.VersionInfo.FileVersion }
}
$inventory | ConvertTo-Json -Depth 3 | Set-Content -LiteralPath (Join-Path $distRoot $(if ($Ui -eq 'Rust') {'deployment-rust-manifest.json'} else {'deployment-manifest.json'})) -Encoding utf8
Write-Host "部署完成：$app"
