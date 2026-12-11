# 真实 Qt 文档回归，仅在隔离桌面创建控件，不调用剪贴板或全局输入。
param([Parameter(Mandatory)][string]$Output,[string]$Executable)
$ErrorActionPreference='Stop'
. "$PSScriptRoot/ui-comparison-native.ps1"
Assert-ComparisonDesktop
$root=Split-Path $PSScriptRoot -Parent
$result=Join-Path ([IO.Directory]::CreateDirectory($Output).FullName) 'qt-large-file.json'
$exe=if($Executable){(Resolve-Path -LiteralPath $Executable).Path}else{Join-Path $root 'build/win-release/kestrel-largefile-probe.exe'}
$p=Start-ComparisonProcess $exe 'D:/lightweight-editor' @('D:/lightweight-editor',$result) @{PATH="D:/Qt/6.8.3/msvc2022_64/bin;$env:PATH"} -CaptureError
try {
    $errorRead=$p.StandardError.ReadToEndAsync()
    if(!$p.WaitForExit(25000)){throw 'Qt 大文件回归超时'}
    if(Test-Path -LiteralPath $result){Get-Content -LiteralPath $result -Raw}
    if($p.ExitCode){throw "Qt 大文件回归退出码 $($p.ExitCode)"}
} finally {
    Stop-ComparisonProcess $p
    [IO.File]::WriteAllText((Join-Path $Output 'qt-large-file-stderr.log'),$errorRead.GetAwaiter().GetResult())
}
