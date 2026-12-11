# 为 Qt 和 Rust 共用的原生 C++ 依赖加载同一个 MSVC x64 工具链。
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { throw '找不到带 MSVC x64 工具的 Visual Studio / Build Tools' }
    $env:PATH = "$(Split-Path $vswhere);$env:PATH"   # VsDevCmd 内部还会调用 vswhere
    Import-Module "$vs\Common7\Tools\Microsoft.VisualStudio.DevShell.dll"
    Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=amd64 -host_arch=amd64 -no_logo' | Out-Null
}
