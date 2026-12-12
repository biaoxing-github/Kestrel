# 复用同版本 CPUI 字体系统，不创建窗口；旋转顺序以降低缓存和负载偏差。
param([Parameter(Mandatory)][string]$Output)
$ErrorActionPreference='Stop'
$root=Split-Path $PSScriptRoot -Parent
. "$PSScriptRoot/enter-msvc.ps1"
& cargo build --manifest-path "$root/rust-ui/Cargo.toml" --locked --release --example font_startup_probe
if ($LASTEXITCODE) { throw '字体探针构建失败' }
$exe=Join-Path $root 'rust-ui/target/release/examples/font_startup_probe.exe'
$out=[IO.Directory]::CreateDirectory($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output)).FullName
$rows=[Collections.Generic.List[object]]::new()
$modes=@('names','exact-files')
for($round=0;$round -le 30;$round++){
    for($i=0;$i -lt $modes.Count;$i++){
        $mode=$modes[($i+$round)%$modes.Count]
        $info=[Diagnostics.ProcessStartInfo]::new($exe)
        $info.UseShellExecute=$false
        $info.CreateNoWindow=$true
        $info.RedirectStandardOutput=$true
        $info.ArgumentList.Add($mode)
        $process=[Diagnostics.Process]::Start($info)
        $output=$process.StandardOutput.ReadToEnd()
        $process.WaitForExit()
        if($process.ExitCode){throw "字体探针退出码 $($process.ExitCode)"}
        $process.Dispose()
        $row=$output|ConvertFrom-Json -AsHashtable
        $row.round=$round
        $rows.Add($row)
    }
}
$rows|ConvertTo-Json -Depth 6|Set-Content -LiteralPath "$out/font-raw.json" -Encoding utf8
