# 诊断程序单独构建，不覆盖正在验收或准备打包的 Release 可执行文件。
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
. "$PSScriptRoot/enter-msvc.ps1"
& cargo build --manifest-path "$root/rust-ui/Cargo.toml" --locked --release --features startup-trace --target-dir "$root/.codex/startup-trace"
if ($LASTEXITCODE) { throw '诊断构建失败' }
Write-Output "$root/.codex/startup-trace/release/kestrel-rust-ui.exe"
