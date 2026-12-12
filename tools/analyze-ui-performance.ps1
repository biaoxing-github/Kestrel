<# 三方内存与启动诊断。只在隔离桌面运行；与无诊断的百次启动样本分开。 #>
param(
    [Parameter(Mandatory)][string]$Winc,
    [Parameter(Mandatory)][string]$Output,
    [ValidateSet('memory','trace','ready')][string[]]$Sections=@('memory','trace'),
    [ValidateRange(1,10)][int]$MemoryRuns=5,
    [ValidateRange(3,200)][int]$ReadyRuns=30,
    [switch]$FastTree,
    [ValidateSet('project','cpp','plain8','plain32','plain128','long8')][string[]]$MemoryCases
)
$ErrorActionPreference='Stop'
$root=Split-Path $PSScriptRoot -Parent
. "$PSScriptRoot/ui-comparison-native.ps1"
. "$PSScriptRoot/measure-process-native.ps1"
Assert-ComparisonDesktop
Add-Type -AssemblyName UIAutomationClient,UIAutomationTypes
$project=(Resolve-Path 'D:/lightweight-editor').ProviderPath
$qt=(Resolve-Path "$root/build/win-release/kestrel-startup-probe.exe").Path
$rust=(Resolve-Path "$root/rust-ui/target/release/kestrel-rust-ui.exe").Path
$traceExe=Join-Path $root '.codex/startup-trace/release/kestrel-rust-ui.exe'
$Winc=(Resolve-Path $Winc).Path
$data=Join-Path (Split-Path $Winc -Parent) 'data'
$out=[IO.Directory]::CreateDirectory((Join-Path $Output (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))).FullName
if(!(Test-Path -LiteralPath "$data/README.txt")){throw 'Winc 必须是本轮专用便携副本'}
$savedConfig=[IO.File]::ReadAllBytes("$data/config.json")
$state="$data/state.json"
$hadState=Test-Path $state
$savedState=if($hadState){[IO.File]::ReadAllBytes($state)}
$rows=[Collections.Generic.List[object]]::new()
$traceRows=[Collections.Generic.List[object]]::new()
$readyRows=[Collections.Generic.List[object]]::new()
$utf8=[Text.UTF8Encoding]::new($false)
$dpiContext=[CompareWindow]::SetThreadDpiAwarenessContext([IntPtr](-4))
$fixtures=$null
$usesWincConfig='memory' -in $Sections -or 'ready' -in $Sections
$qtBin=if($env:KESTREL_QT_DIR){Join-Path $env:KESTREL_QT_DIR bin}else{'D:/Qt/6.8.3/msvc2022_64/bin'}
$script:sampleDpi=$null

function Save($Value,[string]$Name){$Value|ConvertTo-Json -Depth 16|Set-Content -LiteralPath (Join-Path $out $Name) -Encoding utf8}
function Tick-Delay([double]$Until,[Diagnostics.Stopwatch]$Clock){
    # 空置/曲线采样时点，不用时间代替加载完成断言。
    while($Clock.Elapsed.TotalMilliseconds -lt $Until){Start-Sleep -Milliseconds 20}
}
function Invoke-Readonly([string]$Kind,[IntPtr]$Window,[Diagnostics.Process]$Process){
    if($Kind -eq 'Winc'){return}
    if($Kind -eq 'Qt'){
        $dialog=Wait-Comparison {
            $h=[CompareWindow]::Titled($Process.Id,'打开大文件')
            if($h -ne [IntPtr]::Zero){$h}
        } 'Qt 大文件确认'
        $element=[Windows.Automation.AutomationElement]::FromHandle($dialog)
    } else {$element=[Windows.Automation.AutomationElement]::FromHandle($Window)}
    $condition=[Windows.Automation.PropertyCondition]::new([Windows.Automation.AutomationElement]::NameProperty,'只读打开')
    $button=Wait-Comparison {$element.FindFirst([Windows.Automation.TreeScope]::Descendants,$condition)} '只读打开按钮'
    $button.GetCurrentPattern([Windows.Automation.InvokePattern]::Pattern).Invoke()
}
function Launch([string]$Kind,[string]$Target,[string]$Key,[switch]$Trace){
    $environment=@{WINC_BENCH=$null;CPUI_TRACE=$null}
    switch($Kind){
        'Qt' {
            $exe=$qt
            $arguments=@("$out/$Key-qt-paint.json")
            if($Target){$arguments+=@($Target)}
            $environment.PATH="$qtBin;$env:PATH"
        }
        'Rust' {
            $exe=if($Trace){$traceExe}else{$rust}
            $profile=[IO.Directory]::CreateDirectory("$out/profile-$Key").FullName
            $arguments=@('--data-dir',$profile,'--workspace',$project)
            if($Target){$arguments+=$Target}
            if($Trace){$environment.CPUI_TRACE='1'}
        }
        'Winc' {
            $exe=$Winc
            $layout=@{width=1408;height=880;x=22;y=22;maximized=$false;scale=$script:sampleDpi/96.0}
            $winState=@{window=$layout;last=$project;recent=@($project);sessions=@(@{folder=$project;files=@();window=$layout});version='0.2.719'}
            [IO.File]::WriteAllText($state,($winState|ConvertTo-Json -Depth 6),$utf8)
            $arguments=@('--new-instance',$project)
            if($Target){$arguments+=$Target}
        }
    }
    $launchClock=[Diagnostics.Stopwatch]::StartNew()
    $process=Start-ComparisonProcess $exe $project $arguments $environment -CaptureError
    return @{process=$process;clock=$launchClock;stderr=$process.StandardError.ReadToEndAsync()}
}

if('ready' -in $Sections){
    # 识别正文夹具的横条：每三行密集字符接三行空行；检查中部，避开行号、树和状态栏。
    Add-Type -ReferencedAssemblies ([System.Drawing.Bitmap].Assembly.Location),([System.Drawing.Rectangle].Assembly.Location) -TypeDefinition @'
using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
public static class BodyMarker {
    public static int Bands(Bitmap image) {
        var pixels = image.LockBits(new Rectangle(0, 0, image.Width, image.Height),
            ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
        try {
            int left = image.Width * 4 / 10, width = image.Width / 3;
            var row = new int[width];
            int runs = 0, lastInk = -100;
            for (int y = image.Height / 8; y < image.Height * 7 / 8; ++y) {
                Marshal.Copy(pixels.Scan0 + y * pixels.Stride + left * 4, row, 0, width);
                int edges = 0;
                for (int x = 1; x < width; ++x)
                    if (Math.Abs((row[x] & 255) - (row[x - 1] & 255)) > 35) ++edges;
                if (edges < width / 12) continue;
                if (y - lastInk > 30) ++runs;
                lastInk = y;
            }
            return runs;
        } finally { image.UnlockBits(pixels); }
    }
}
'@
}

function Measure-Ready([string]$Kind,[string]$Target,[int]$Round){
    $key="$Kind-ready-$Round"
    # 不计准备各程序独立配置和状态文件的时间。
    $run=Launch $Kind $Target $key
    $p=$run.process
    try {
        $window=Get-ComparisonWindow $p
        $visible=$run.clock.Elapsed.TotalMilliseconds
        $geometry=Set-ComparisonGeometry $window 2112 1320
        if($null -eq $script:sampleDpi){$script:sampleDpi=$geometry.dpi}
        if($geometry.dpi -ne $script:sampleDpi){throw "$key DPI 不一致"}
        $observed=Wait-Comparison {
            $frame=Get-ComparisonImage $window
            $now=$run.clock.Elapsed.TotalMilliseconds
            try {
                $bands=[BodyMarker]::Bands($frame)
                if($bands -ge 4){
                    if($Round -le 1){$frame.Save("$out/$key.png",[System.Drawing.Imaging.ImageFormat]::Png)}
                    @{ms=$now;bands=$bands}
                }
            } finally {$frame.Dispose()}
        } "$key 条纹正文" 15000
        $readyRows.Add(@{app=$Kind;round=$Round;bodyVisibleMs=$observed.ms;bands=$observed.bands
                         windowVisibleMs=$visible;dpi=$geometry.dpi})
    } finally {
        Stop-ComparisonProcess $p
        [IO.File]::WriteAllText("$out/$key-stderr.log",$run.stderr.GetAwaiter().GetResult(),$utf8)
        $p.Dispose()
    }
}

function Take-Memory([string]$Kind,$Scenario,[int]$Round){
    $key="$Kind-$($Scenario.name)-$Round"
    $run=Launch $Kind $Scenario.path $key
    $clock=$run.clock
    $p=$run.process
    $probe=$null
    try {
        $probe=[ProcessMemoryProbe]::new($p,[bool]$FastTree)
        $window=Get-ComparisonWindow $p
        $visible=$clock.Elapsed.TotalMilliseconds
        $geometry=Set-ComparisonGeometry $window 2112 1320
        if($null -eq $script:sampleDpi){$script:sampleDpi=$geometry.dpi}
        if($geometry.dpi -ne $script:sampleDpi -or $geometry.width -ne 2112 -or $geometry.height -ne 1320){
            throw "$key 客户区 $($geometry.width)×$($geometry.height) / $($geometry.dpi) DPI，与测量条件不一致"
        }
        if($Scenario.bytes -gt 50MB){Invoke-Readonly $Kind $window $p}
        if($Scenario.path -and $Kind -eq 'Rust'){
            [void](Wait-Comparison {
                $editor=[CompareWindow]::Child($window,'Scintilla')
                # WM_GETTEXTLENGTH 返回 UTF-16 单元，文件字节长度必须用 SCI_GETLENGTH。
                $length=[IntPtr]::Zero
                if($editor -ne [IntPtr]::Zero -and [CompareWindow]::SendMessageTimeoutW($editor,2006,[IntPtr]::Zero,[IntPtr]::Zero,2,250,[ref]$length) -ne [IntPtr]::Zero -and
                    $length.ToInt64() -eq $Scenario.bytes){$true}
            } "$Kind 正文长度 $($Scenario.bytes)" 20000)
        }
        $loaded=$null
        if($Scenario.path -and $Kind -eq 'Qt'){
            $loaded=Wait-Comparison {
                $file="$out/$key-qt-paint.json.content"
                if(Test-Path -LiteralPath $file){
                    # 写入尚未关闭时重试读取，不把注入失败当作正文成功。
                    try {Get-Content -LiteralPath $file -Raw|ConvertFrom-Json} catch [System.Management.Automation.RuntimeException] {
                        if($_.FullyQualifiedErrorId -notmatch 'ConvertFromJson'){throw}
                    }
                }
            } "$key Qt 正文就绪记录" 20000
            if($loaded.bytes -ne $Scenario.bytes -or $loaded.readOnly -ne ($Scenario.bytes -gt 50MB)){throw "$key Qt 正文长度或只读状态不符"}
        }
        if($Kind -eq 'Rust' -and $Scenario.path){
            $ro=[IntPtr]::Zero
            $editor=[CompareWindow]::Child($window,'Scintilla')
            if(![CompareWindow]::SendMessageTimeoutW($editor,2140,[IntPtr]::Zero,[IntPtr]::Zero,2,250,[ref]$ro) -or
               ($ro.ToInt64() -ne 0) -ne ($Scenario.bytes -gt 50MB)){throw "$key Rust 只读状态不符"}
        }
        $ready=$clock.Elapsed.TotalMilliseconds
        Tick-Delay ([Math]::Max(7000,$ready+3000)) $clock
        if($p.HasExited){throw "$key 提前退出：$($p.ExitCode)"}
        if($Kind -eq 'Winc' -and [CompareWindow]::Title($window) -notlike '*lightweight-editor*'){
            Save-ComparisonWindow $window "$out/$key-title-mismatch.png"
            throw "$key 窗口标题不含实际项目名"
        }
        $resident=[ProcessMemoryProbe]::WorkingSet($p.Id)
        $modules=@($p.Modules|ForEach-Object {@{name=$_.ModuleName;path=$_.FileName;mappedMiB=$_.ModuleMemorySize/1MB}})
        $probe.Dispose()
        $curve=@($probe.Snapshot())
        if($Round -eq 1){Save-ComparisonWindow $window "$out/$Kind-$($Scenario.name).png"}
        $own=@($curve|Where-Object pid -eq $p.Id)
        $end=$curve[-1].ms
        $steady=@($curve|Where-Object ms -ge ($end-1000)|Group-Object tick|ForEach-Object {
            $items=$_.Group
            @{ws=($items.workingSetMiB|Measure-Object -Sum).Sum;private=($items.privateMiB|Measure-Object -Sum).Sum;count=$items.Count}
        })
        $lastOwn=$own[-1]
        $row=[ordered]@{app=$Kind;scenario=$Scenario.name;round=$Round;pid=$p.Id;file=$Scenario.path;bytes=$Scenario.bytes
            width=$geometry.width;height=$geometry.height;dpi=$geometry.dpi
            contentLengthVerifiedMs=if($loaded){$loaded.contentLoadedMs}elseif($Kind -eq 'Rust' -and $Scenario.path){$ready}else{$null}
            rootWorkingSetMiB=$lastOwn.workingSetMiB;rootPrivateMiB=$lastOwn.privateMiB
            rootPeakWorkingSetMiB=($own.nativePeakWorkingSetMiB|Measure-Object -Maximum).Maximum
            rootPeakPrivateMiB=($own.nativePeakPrivateMiB|Measure-Object -Maximum).Maximum
            rootPrivateResidentMiB=$resident.privateWorkingSetMiB;rootShareableResidentMiB=$resident.shareableWorkingSetMiB
            rootCpuMs=$lastOwn.cpuMs;threads=$lastOwn.threads;handles=$lastOwn.handles
            treeSteadyWorkingSetMiB=($steady.ws|Measure-Object -Average).Average
            treeSteadyPrivateMiB=($steady.private|Measure-Object -Average).Average
            treePeakWorkingSetMiB=($curve|Group-Object tick|ForEach-Object {($_.Group.workingSetMiB|Measure-Object -Sum).Sum}|Measure-Object -Maximum).Maximum
            treePeakPrivateMiB=($curve|Group-Object tick|ForEach-Object {($_.Group.privateMiB|Measure-Object -Sum).Sum}|Measure-Object -Maximum).Maximum
            processes=@($curve|Group-Object pid|ForEach-Object {@{pid=$_.Group[0].pid;name=$_.Group[0].name;samples=$_.Count}})
            modules=$modules;curveFile="$key-curve.json"}
        Save $curve "$key-curve.json"
        $rows.Add($row)
    } finally {
        if($probe){$probe.Dispose()}
        Stop-ComparisonProcess $p
        [IO.File]::WriteAllText("$out/$key-stderr.log",$run.stderr.GetAwaiter().GetResult(),$utf8)
        $p.Dispose()
    }
}
try {
    if($usesWincConfig){
        $config=Get-Content "$data/config.json" -Raw|ConvertFrom-Json -AsHashtable
        if(!$config.Contains('update')){$config.update=@{}}
        $config.update.autoCheck=$false
        [IO.File]::WriteAllText("$data/config.json",($config|ConvertTo-Json -Depth 40),$utf8)
    }
    Save @{time=(Get-Date -Format o);executor='Devil';project=$project;qt=$qt;rust=$rust;winc=$Winc;sections=$Sections
        memoryRuns=$MemoryRuns;memoryCases=$MemoryCases;readyRuns=$ReadyRuns
        ready='新进程启动至隔离窗口捕获到至少四段正文条纹；32 MiB 可编辑 UTF-8，轮换顺序，各一次预热；包含窗口捕获与轮询开销'
        sampling=if($FastTree){'Job 前 1.5 秒请求间隔 2ms，随后 50ms；不采父 PID、线程数和句柄数'}else{'Toolhelp 请求间隔 50ms'}
        memory='2112×1320，同轮 DPI 一致（见原始数据）；启动后至少7秒、正文长度验证后至少3秒；最后1秒进程树均值；实际间隔见原始数据；OS主进程峰值；进程树峰值为采样下界'
        resident='QueryWorkingSet按Shared位区分私有驻留/可共享页；不是私有提交字节；树工作集直接相加可能重复共享页'
        content='Rust 用 SCI_GETLENGTH、Qt 探针在真实打开后核对当前文档路径、字节数与只读状态；Winc 标题仅验证项目，首轮截图人工核对文件标签和非空正文，未自动验证完整字节长度。各内置时刻定义不同，不作统一首帧对比。'} 'environment.json'
    if('memory' -in $Sections){
        $fixtures=[IO.Directory]::CreateDirectory((Join-Path $project ".codex/rust-ui-comparison/fixtures/$([Guid]::NewGuid().ToString('N'))")).FullName
        $scenarios=@(@{name='project';path='';bytes=0},@{name='cpp';path="$project/app/main.cpp";bytes=(Get-Item "$project/app/main.cpp").Length})
        # 128 字节一行，每次写 1 MiB，保持短行与长行输入的差别明确。
        $block=$utf8.GetBytes(((('x'*127)+[char]10)*8192))
        foreach($size in 8,32,128){
            if($MemoryCases -and "plain$size" -notin $MemoryCases){continue}
            $file="$fixtures/plain-$size.txt"
            $stream=[IO.File]::Create($file)
            try {for($n=0;$n -lt $size;$n++){$stream.Write($block,0,$block.Length)}} finally {$stream.Dispose()}
            $scenarios+=@{name="plain$size";path=$file;bytes=$size*1MB}
        }
        $long="$fixtures/long-8.txt"
        if(!$MemoryCases -or 'long8' -in $MemoryCases){
            [IO.File]::WriteAllText($long,('x'*(8MB)),$utf8)
            $scenarios+=@{name='long8';path=$long;bytes=8MB}
        }
        foreach($scenario in $scenarios){
            if($MemoryCases -and $scenario.name -notin $MemoryCases){continue}
            for($round=1;$round -le $MemoryRuns;$round++){
                $apps=@('Qt','Rust','Winc')
                for($i=0;$i -lt 3;$i++){Take-Memory $apps[($i+$round-1)%3] $scenario $round}
            }
            Write-Output "内存完成：$($scenario.name)"
        }
    }
    if('ready' -in $Sections){
        if(!$fixtures){$fixtures=[IO.Directory]::CreateDirectory((Join-Path $project ".codex/rust-ui-comparison/fixtures/$([Guid]::NewGuid().ToString('N'))")).FullName}
        $target="$fixtures/body-32.txt"
        $pattern=$utf8.GetBytes((((('x'*127)+[char]10)*3)+([string][char]10*3)))
        $bytes=[byte[]]::new(32MB)
        for($offset=0;$offset -lt $bytes.Length;$offset+=$pattern.Length){
            [Array]::Copy($pattern,0,$bytes,$offset,[Math]::Min($pattern.Length,$bytes.Length-$offset))
        }
        [IO.File]::WriteAllBytes($target,$bytes)
        $apps=@('Qt','Rust','Winc')
        for($round=0;$round -le $ReadyRuns;$round++){
            for($i=0;$i -lt 3;$i++){Measure-Ready $apps[($i+$round)%3] $target $round}
        }
        Write-Output "正文可见：三方各 $ReadyRuns 次（另各一次预热）"
    }
    if('trace' -in $Sections){
        if(!(Test-Path $traceExe)){throw '先执行 tools/build-startup-trace.ps1'}
        foreach($phase in 'project','cpp'){
            $target=if($phase -eq 'cpp'){"$project/app/main.cpp"}else{''}
            for($round=1;$round -le 20;$round++){
                $key="trace-$phase-$round"
                $run=Launch 'Rust' $target $key -Trace
                $clock=$run.clock
                try {
                    $window=Get-ComparisonWindow $run.process
                    $visible=$clock.Elapsed.TotalMilliseconds
                    [void](Wait-Comparison {
                        if($run.process.HasExited){throw "$key 诊断进程提前退出"}
                        if($target){[CompareWindow]::Child($window,'Scintilla') -ne [IntPtr]::Zero}
                        else{[CompareWindow]::Title($window) -like '*lightweight-editor*'}
                    } "$key 工作台初始化")
                    $traceRows.Add(@{phase=$phase;round=$round;visibleMs=$visible;log="$key.log"})
                } finally {
                    Stop-ComparisonProcess $run.process
                    [IO.File]::WriteAllText("$out/$key.log",$run.stderr.GetAwaiter().GetResult(),$utf8)
                    $run.process.Dispose()
                }
            }
        }
        Save $traceRows.ToArray() 'trace-raw.json'
    }
    Write-Output $out
} finally {
    if($rows.Count){Save $rows.ToArray() 'memory-raw.json'}
    if($readyRows.Count){Save $readyRows.ToArray() 'ready-raw.json'}
    if($traceRows.Count){Save $traceRows.ToArray() 'trace-raw.json'}
    if($usesWincConfig){
        if($hadState){[IO.File]::WriteAllBytes($state,$savedState)}elseif(Test-Path $state){Remove-Item -LiteralPath $state}
        [IO.File]::WriteAllBytes("$data/config.json",$savedConfig)
    }
    # 只清理本脚本创建并保存在项目夹具目录里的 GUID 子目录。
    if($fixtures){
        $resolved=[IO.Path]::GetFullPath($fixtures)
        $prefix=Join-Path $project '.codex/rust-ui-comparison/fixtures'
        if(!$resolved.StartsWith([IO.Path]::GetFullPath($prefix)+[IO.Path]::DirectorySeparatorChar,[StringComparison]::OrdinalIgnoreCase)){throw '夹具清理越界'}
        Remove-Item -LiteralPath $resolved -Recurse -Force
    }
    if($dpiContext -ne [IntPtr]::Zero){[void][CompareWindow]::SetThreadDpiAwarenessContext($dpiContext)}
}
