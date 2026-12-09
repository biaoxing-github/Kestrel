<# 发布目录只包含当前主程序、Qt依赖和应用本地VC运行库；由dev.ps1在MSVC环境调用。 #>
param(
    [Parameter(Mandatory)] [string]$Executable,
    [Parameter(Mandatory)] [string]$QtDir
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$distRoot = [IO.Path]::GetFullPath((Join-Path $root 'dist'))
$app = [IO.Path]::GetFullPath((Join-Path $distRoot 'app'))
# 只重建本脚本拥有的固定子目录，不清除dist内其他构建或用户材料。
if ((Split-Path $app -Parent) -ne $distRoot) { throw '部署目录不在dist内' }
if (Test-Path -LiteralPath $app) { Remove-Item -LiteralPath $app -Recurse -Force }
New-Item -ItemType Directory -Path $app | Out-Null
Copy-Item -LiteralPath $Executable -Destination (Join-Path $app 'kestrel.exe')

# Qt6.8.3在verbose=0时不会执行插件排除分支；保持verbose=1并核对最终目录。
& "$QtDir\bin\windeployqt.exe" --release --verbose 1 --no-translations --no-compiler-runtime --no-patchqt `
    --no-system-d3d-compiler --no-system-dxc-compiler --no-opengl-sw `
    --skip-plugin-types 'tls,networkinformation,generic' (Join-Path $app 'kestrel.exe')
if ($LASTEXITCODE) { throw 'windeployqt失败' }
# 用 qt.conf 指向应用旁的插件，保留 Qt 官方 DLL 原样。
"[Paths]`nPrefix=.`nPlugins=." | Set-Content -LiteralPath (Join-Path $app 'qt.conf') -Encoding ascii
foreach ($plugin in @('tls', 'networkinformation', 'generic')) {
    if (Test-Path -LiteralPath (Join-Path $app $plugin)) { throw "Qt排除插件仍被部署：$plugin" }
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

# 安装包从 README 提取两份通知，许可原文直接使用仓库中的副本。
$licenses = Join-Path $root 'third_party\licenses'
$readme = Get-Content -LiteralPath (Join-Path $root 'README.md') -Raw -Encoding utf8
$notices = @{
    '第三方许可' = 'THIRD-PARTY-NOTICES.txt'
    'Qt 对应源码' = 'QT-SOURCE.txt'
}
foreach ($heading in $notices.Keys) {
    $section = [regex]::Match($readme, "(?ms)^## $heading\r?\n(.+?)(?=^## |\z)")
    if (-not $section.Success) { throw "README 缺少 $heading" }
    $section.Groups[1].Value.Trim() | Set-Content -LiteralPath (Join-Path $app $notices[$heading]) -Encoding utf8
}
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
$inventory = Get-ChildItem -LiteralPath $app -Recurse -File | Sort-Object FullName | ForEach-Object {
    [ordered]@{ path = [IO.Path]::GetRelativePath($app, $_.FullName); bytes = $_.Length; version = $_.VersionInfo.FileVersion }
}
$inventory | ConvertTo-Json -Depth 3 | Set-Content -LiteralPath (Join-Path $distRoot 'deployment-manifest.json') -Encoding utf8
Write-Host "部署完成：$app"
