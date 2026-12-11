<# 默认构建 Rust 工作台；Qt 构建、自检与原安装链用 -Ui Qt。 #>
param(
    [ValidateSet('win-dev','win-release')][string]$Preset = 'win-dev',
    [ValidateSet('Rust','Qt')][string]$Ui = 'Rust',
    [switch]$Run,
    [switch]$SelfTest,
    [switch]$Deploy,
    [string]$TestWorkspace = 'D:/lightweight-editor',
    [string]$TestOutput
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent

if ($Ui -eq 'Qt') {
    & "$PSScriptRoot/dev-qt.ps1" -Preset $Preset -Run:$Run -SelfTest:$SelfTest -Deploy:$Deploy -TestWorkspace $TestWorkspace
    exit $LASTEXITCODE
}

. "$PSScriptRoot/enter-msvc.ps1"
# Release 使用无控制台的 Windows 子系统，也是隔离联调和便携验证的实际产物。
$configuration = if ($Preset -eq 'win-release' -or $SelfTest -or $Deploy) { 'release' } else { 'debug' }
$build = @('build','--locked','--manifest-path',"$root/rust-ui/Cargo.toml")
if ($configuration -eq 'release') { $build += '--release' }
& cargo @build
if ($LASTEXITCODE) { throw "Rust 工作台构建失败：$LASTEXITCODE" }
$exe = "$root/rust-ui/target/$configuration/kestrel-rust-ui.exe"
if ($Deploy) {
    & "$PSScriptRoot/deploy.ps1" -Executable $exe -Ui Rust
    $exe = "$root/dist/app-rust/kestrel.exe"
}
if ($SelfTest) {
    $workspace = (Resolve-Path -LiteralPath $TestWorkspace).ProviderPath
    if ($workspace -ne 'D:\lightweight-editor') { throw 'Rust 联调须打开 D:\lightweight-editor' }
    if (!$TestOutput) { $TestOutput = "$root/.codex/rust-ui-self-test" }
    & "$PSScriptRoot/run-ui-isolated.ps1" -Suite rust -Output $TestOutput -RustExecutable $exe
    exit $LASTEXITCODE
}
if ($Run) {
    $workspace = (Resolve-Path -LiteralPath $TestWorkspace).ProviderPath
    Start-Process -FilePath $exe -WorkingDirectory $workspace -ArgumentList ('--workspace "{0}"' -f $workspace)
}
