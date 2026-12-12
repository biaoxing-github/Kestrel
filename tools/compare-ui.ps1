<# 同机 Windows 三方对照：使用真实项目、固定的窗口几何和独立会话。 #>
param(
    [Parameter(Mandatory)][string]$Winc,
    [Parameter(Mandatory)][string]$Output,
    [string]$Project = 'D:\lightweight-editor',
    [ValidateRange(3,200)][int]$Runs = 12,
    [switch]$ScreenshotsOnly
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
. "$PSScriptRoot\ui-comparison-native.ps1"
Assert-ComparisonDesktop
$Project = (Resolve-Path -LiteralPath $Project).ProviderPath
if ($Project -ne 'D:\lightweight-editor') { throw '本项目对照要求使用 D:\lightweight-editor' }
$Winc = (Resolve-Path -LiteralPath $Winc).ProviderPath
$qt = (Resolve-Path -LiteralPath "$root\build\win-release\kestrel-startup-probe.exe").ProviderPath
$rust = (Resolve-Path -LiteralPath "$root\rust-ui\target\release\kestrel-rust-ui.exe").ProviderPath
$qtBin = if ($env:KESTREL_QT_DIR) { Join-Path $env:KESTREL_QT_DIR bin } else { 'D:\Qt\6.8.3\msvc2022_64\bin' }
$source = Join-Path $Project 'app\main.cpp'
$data = Join-Path (Split-Path $Winc -Parent) data
if (!(Test-Path -LiteralPath "$data\config.json") -or !(Test-Path -LiteralPath "$data\README.txt")) {
    throw 'Winc 必须是本轮独立解压的便携版，并在 data 中提供明确的 config.json'
}
$outputRoot = [IO.Directory]::CreateDirectory([IO.Path]::GetFullPath($Output)).FullName
$out = [IO.Directory]::CreateDirectory((Join-Path $outputRoot (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))).FullName
$wincState = Join-Path $data state.json
$hadWincState = Test-Path -LiteralPath $wincState
$savedWincState = if ($hadWincState) { [IO.File]::ReadAllBytes($wincState) }
$wincConfig = Join-Path $data config.json
$savedWincConfig = [IO.File]::ReadAllBytes($wincConfig)
$samples = [Collections.Generic.List[object]]::new()
$memory = [Collections.Generic.List[object]]::new()
$rejected = [Collections.Generic.List[object]]::new()
$clientWidth=2112
$clientHeight=1320

function Save-Json($Value,[string]$Name) {
    $Value | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath (Join-Path $out $Name) -Encoding utf8
}
function Quantile([double[]]$Values,[double]$P) {
    $sorted = @($Values | Sort-Object)
    $i = ($sorted.Count - 1) * $P
    $lo = [int][Math]::Floor($i)
    $hi = [int][Math]::Ceiling($i)
    return [Math]::Round($sorted[$lo] + ($sorted[$hi]-$sorted[$lo])*($i-$lo),3)
}
function Stats([double[]]$Values) {
    return [ordered]@{n=$Values.Count;p50=(Quantile $Values 0.5);p95=(Quantile $Values 0.95)}
}
function Measure-Window([string]$Kind,[string]$Phase,[int]$Round,[int]$Attempt) {
    $key="$Kind-$Phase-$Attempt"
    $target = if($Phase -eq 'file'){ $source } else { $null }
    $environment = @{CPUI_TRACE=$null}
    switch ($Kind) {
        'Qt' {
            $exe=$qt
            $arguments=@((Join-Path $out "$key-qt-paint.json"))
            if ($target) {$arguments+=@($target)}
            $environment.PATH="$qtBin;$env:PATH"
        }
        'Rust' {
            $exe=$rust
            $arguments=@('--data-dir',(Join-Path $out "profile-$key"),'--workspace',$Project)
            if ($target) {$arguments+=@($target)}
        }
        'Winc' {
            $exe=$Winc
            $arguments=@('--new-instance',$Project)
            if ($target) {$arguments+=@($target)}
            # Winc 窗口状态以系统 DIP 计，不把 Kestrel 的额外 110% 当系统 DPI。
            $layout=@{width=1408;height=880;x=22;y=22;maximized=$false;scale=$script:systemDpi/96.0}
            $state=@{window=$layout;last=$Project;recent=@($Project)
                sessions=@(@{folder=$Project;files=@();window=$layout});version='0.2.719'}
            [IO.File]::WriteAllText($wincState,($state | ConvertTo-Json -Compress -Depth 6))
            $environment.WINC_BENCH=$null
        }
    }
    $clock=[Diagnostics.Stopwatch]::StartNew()
    $proc=Start-ComparisonProcess $exe $Project $arguments $environment
    try {
        $handle=Get-ComparisonWindow $proc
        $first=$clock.Elapsed.TotalMilliseconds
        $geom=Get-ComparisonGeometry $handle
        if($Kind -eq 'Qt' -and $Phase -eq 'project' -and $Round -eq 0){
            $script:systemDpi=$geom.dpi
        }
        $wantedW=[Math]::Round(1408*$script:systemDpi/96)
        $wantedH=[Math]::Round(880*$script:systemDpi/96)
        if($geom.width -ne $wantedW -or $geom.height -ne $wantedH -or $geom.dpi -ne $script:systemDpi){
            $reason="$key 客户区 $($geom.width)×$($geom.height) / $($geom.dpi) DPI，预期 $wantedW×$wantedH / $script:systemDpi DPI"
            $rejected.Add([ordered]@{
                app=$Kind;phase=$Phase;round=$Round;attempt=$Attempt;pid=$proc.Id
                visibleMs=[Math]::Round($first,3);reason=$reason
            })
            if($Round -eq 0){throw $reason}
            return $false
        }
        $expected=if($Kind -eq 'Winc'){'lightweight-editor|app.main.cpp|main.cpp'}else{'lightweight-editor.*Kestrel'}
        [void](Wait-Comparison {
            if($proc.HasExited){throw "进程提前退出：$Kind / $($proc.ExitCode)"}
            $title=[CompareWindow]::Title($handle)
            if($title -match $expected){$title}
        } "$Kind 工作区窗口标题")
        $samples.Add([pscustomobject]@{
            app=$Kind;phase=$Phase;round=$Round;attempt=$Attempt;visibleMs=[Math]::Round($first,3);pid=$proc.Id
            initialWidth=$geom.width;initialHeight=$geom.height;dpi=$geom.dpi
            establishedTitle=[CompareWindow]::Title($handle)
        })
        $takeMemory = !$ScreenshotsOnly -and $Round -gt 0 -and ($Round % 3 -eq 0 -or $Round -eq $Runs)
        if ($Round -eq 0 -or $takeMemory) {
            # 内存从同一客户区面积采样；等实际窗口和重绘完成后才稳定采样。
            $actual=Set-ComparisonGeometry $handle $clientWidth $clientHeight
            # 1500 ms 是空置内存采样口径，不作为窗口就绪的条件。
            Start-Sleep -Milliseconds 1500
            if ($takeMemory) {
                $proc.Refresh()
                $memory.Add([pscustomobject]@{app=$Kind;phase=$Phase;round=$Round;pid=$proc.Id
                    workingSetMiB=[Math]::Round($proc.WorkingSet64/1MB,3)
                    privateMiB=[Math]::Round($proc.PrivateMemorySize64/1MB,3)
                    width=$actual.width;height=$actual.height;dpi=$actual.dpi})
            }
            if ($Round -eq 0) {
                Save-ComparisonWindow $handle (Join-Path $out "$Kind-$Phase.png")
            }
        }
        return $true
    } finally {Stop-ComparisonProcess $proc; $proc.Dispose()}
}

$ctx=[CompareWindow]::SetThreadDpiAwarenessContext([IntPtr](-4))
$script:systemDpi=0
try {
    # 基准不访问更新站点；只改专用便携副本，并在结束时还原。
    $config = Get-Content -LiteralPath $wincConfig -Raw | ConvertFrom-Json -AsHashtable
    if (!$config.Contains('update')) { $config['update'] = @{} }
    $config['update']['autoCheck'] = $false
    [IO.File]::WriteAllText($wincConfig, ($config | ConvertTo-Json -Depth 40))
    $hostInfo=Get-CimInstance Win32_OperatingSystem | Select-Object Caption,BuildNumber,Version
    $cpu=Get-CimInstance Win32_Processor | Select-Object Name,NumberOfCores,NumberOfLogicalProcessors
    Save-Json ([ordered]@{
        time=(Get-Date -Format o);project=$Project;source=$source;os=$hostInfo;cpu=$cpu
        qt=$qt;rust=$rust;winc=$Winc;pollMs=8;warmupRounds=1;runs=$Runs
        rejects='仅排除初始 DPI 或客户区不一致的启动样本；每应用每场景允许一次补样，第二次停止。'
        visible='进程启动至出现可见、未被 DWM cloak、客户区至少 400x300 的顶层窗口；不是首帧或内容就绪'
        memory='独立进程，调整客户区至 2112×1320 并空置 1500 ms；非预热轮，每 3 轮和末轮采样；仅主进程'
    }) 'environment.json'
    foreach($phase in 'project','file'){
        $apps=@('Qt','Rust','Winc')
        foreach($app in $apps){[void](Measure-Window $app $phase 0 0)}
        if(!$ScreenshotsOnly){
            $accepted=@{Qt=0;Rust=0;Winc=0}
            $invalid=@{Qt=0;Rust=0;Winc=0}
            # 只按几何和 DPI 筛选；不按时延删样本。
            for($n=1;$n -le ($Runs+1);$n++){
                for($i=0;$i -lt 3;$i++){
                    $app=$apps[($i+$n-1)%3]
                    if($accepted[$app] -eq $Runs){continue}
                    if(Measure-Window $app $phase ($accepted[$app]+1) $n){
                        $accepted[$app]++
                    } else {
                        $invalid[$app]++
                        if($invalid[$app] -ge 2){throw $rejected[$rejected.Count-1].reason}
                    }
                }
            }
        }
        Save-Json $samples.ToArray() 'startup-raw.json'
        Save-Json $memory.ToArray() 'memory-raw.json'
    }
    if(!$ScreenshotsOnly){
        $summary=foreach($phase in 'project','file'){
            foreach($app in 'Qt','Rust','Winc'){
                $start=@($samples | Where-Object {$_.app -eq $app -and $_.phase -eq $phase -and $_.round -gt 0})
                $mem=@($memory | Where-Object {$_.app -eq $app -and $_.phase -eq $phase})
                [ordered]@{app=$app;phase=$phase;visibleMs=(Stats $start.visibleMs)
                    workingSetMiB=(Stats $mem.workingSetMiB);privateMiB=(Stats $mem.privateMiB)
                    startupGeometry=@($start | Group-Object initialWidth,initialHeight,dpi | Select-Object Name,Count)
                    memoryGeometry=@($mem | Group-Object width,height,dpi | Select-Object Name,Count)}
            }
        }
        Save-Json $summary 'summary.json'
    }
    Write-Output $out
} finally {
    if($samples.Count){Save-Json $samples.ToArray() 'startup-raw.json'}
    if($memory.Count){Save-Json $memory.ToArray() 'memory-raw.json'}
    if($rejected.Count){Save-Json $rejected.ToArray() 'geometry-rejected.json'}
    if($hadWincState){[IO.File]::WriteAllBytes($wincState,$savedWincState)}
    elseif(Test-Path -LiteralPath $wincState){Remove-Item -LiteralPath $wincState}
    [IO.File]::WriteAllBytes($wincConfig,$savedWincConfig)
    if($ctx -ne [IntPtr]::Zero){[void][CompareWindow]::SetThreadDpiAwarenessContext($ctx)}
}
