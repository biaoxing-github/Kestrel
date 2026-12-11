<#
.SYNOPSIS
  win-release 热缓存基准；只测量，不清缓存、不改系统设置、不优化产品。
.EXAMPLE
  pwsh tools/bench.ps1
  pwsh tools/bench.ps1 -SkipBuild -OutputDirectory .codex/bench-phase3/run
#>
param(
    [switch]$SkipBuild,
    [string]$OutputDirectory = (Join-Path $PSScriptRoot "../.codex/bench-phase3/run-$(Get-Date -Format yyyyMMdd-HHmmss)")
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$output = [IO.Path]::GetFullPath($OutputDirectory)
if ((Test-Path -LiteralPath $output) -and @(Get-ChildItem -LiteralPath $output -Force).Count) {
    throw '结果目录非空；请使用新目录，避免旧的继续信号或原始数据混入本轮'
}
New-Item -ItemType Directory -Force $output | Out-Null
if (-not $env:KESTREL_QT_DIR) { throw '请将 KESTREL_QT_DIR 设为 Qt 6.8.3 的 msvc2022_64 目录' }
if (-not $SkipBuild) {
    & (Join-Path $PSScriptRoot 'dev.ps1') -Preset win-release -Ui Qt
    if ($LASTEXITCODE) { throw 'win-release 构建失败' }
}
$env:PATH = "$env:KESTREL_QT_DIR\bin;$env:PATH"
$bin = Join-Path $root 'build/win-release'

# 独立实现统计，不复制 hyperfine 源码；离群只提示，原始20轮不剔除。
function Get-Quantile([double[]]$Values, [double]$Probability) {
    $sorted = @($Values | Sort-Object)
    if (-not $sorted.Count) { throw '没有有效样本' }
    $position = ($sorted.Count - 1) * $Probability
    $lo = [int][Math]::Floor($position)
    $hi = [int][Math]::Ceiling($position)
    return $sorted[$lo] + ($sorted[$hi] - $sorted[$lo]) * ($position - $lo)
}
function Get-Statistics([double[]]$Values) {
    $median = Get-Quantile $Values 0.5
    $mad = Get-Quantile @($Values | ForEach-Object { [Math]::Abs($_ - $median) }) 0.5
    $outliers = @()
    for ($i = 0; $i -lt $Values.Count; $i++) {
        $distance = [Math]::Abs($Values[$i] - $median)
        if (($mad -eq 0 -and $distance -gt 0) -or ($mad -gt 0 -and 0.67448975 * $distance / $mad -gt 3.5)) {
            $outliers += $i + 1
        }
    }
    [ordered]@{ count = $Values.Count; p50 = $median; p95 = (Get-Quantile $Values 0.95)
        min = ($Values | Measure-Object -Minimum).Minimum; max = ($Values | Measure-Object -Maximum).Maximum
        mad = $mad; outlierRounds = $outliers }
}
function Save-Json($Value, [string]$Path) {
    $Value | ConvertTo-Json -Depth 30 | Set-Content -LiteralPath $Path -Encoding utf8
}
function Start-MeasuredProcess([string]$Exe, [string[]]$Arguments) {
    $info = [Diagnostics.ProcessStartInfo]::new($Exe)
    $info.WorkingDirectory = $root
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    foreach ($argument in $Arguments) { $info.ArgumentList.Add($argument) }
    [Diagnostics.Process]::Start($info)
}
function Wait-MeasuredProcess($Process, [int]$TimeoutMs = 15000) {
    if (-not $Process.WaitForExit($TimeoutMs)) {
        # 只终止本脚本拥有的进程树，不触碰用户实例。
        $Process.Kill($true)
        $Process.WaitForExit()
        throw "测量进程超时：$($Process.Id)"
    }
    if ($Process.ExitCode) { throw "测量进程失败：$($Process.Id)，退出 $($Process.ExitCode)" }
}
function Get-Descendants([int]$ParentId) {
    $all = @(Get-CimInstance Win32_Process)
    $ids = [Collections.Generic.HashSet[int]]::new()
    [void]$ids.Add($ParentId)
    do {
        $changed = $false
        foreach ($item in $all) {
            if ($ids.Contains([int]$item.ParentProcessId) -and $ids.Add([int]$item.ProcessId)) { $changed = $true }
        }
    } while ($changed)
    @($all | Where-Object { $_.ProcessId -ne $ParentId -and $ids.Contains([int]$_.ProcessId) } | ForEach-Object {
        [ordered]@{ pid = [int]$_.ProcessId; parentPid = [int]$_.ParentProcessId; name = $_.Name
            commandLine = $_.CommandLine; creationDate = $_.CreationDate }
    })
}
function Get-MemoryRow([int]$ProcessId) {
    $process = Get-Process -Id $ProcessId -ErrorAction SilentlyContinue
    if ($process) {
        $process.Refresh()
        [ordered]@{ pid = $ProcessId; workingSetBytes = $process.WorkingSet64; privateBytes = $process.PrivateMemorySize64 }
    }
}

Push-Location $root
$oldTrace = $env:GIT_TRACE2_EVENT
try {
    # 环境和候选跟原始样本一起保存；脚本只调用既有Windows工具链。
    $os = Get-CimInstance Win32_OperatingSystem
    $cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
    $environment = [ordered]@{
        at = (Get-Date -Format o); executor = 'Devil'; project = $root; build = $bin
        preset = 'win-release'; cache = 'warm-only'; warmup = 3; rounds = 20
        os = $os.Caption; osVersion = $os.Version; physicalMemoryBytes = (Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory
        cpu = $cpu.Name; logicalProcessors = $cpu.NumberOfLogicalProcessors
        powershell = "$($PSVersionTable.PSVersion)"; qt = '6.8.3'; qtDirectory = $env:KESTREL_QT_DIR
        rustc = (& rustc --version | Out-String).Trim(); cargo = (& cargo --version | Out-String).Trim()
        candidate = (& wsl.exe -d Ubuntu-24.04 --cd /mnt/d/lightweight-editor --exec git rev-parse HEAD | Out-String).Trim()
        ui = (& wsl.exe -d Ubuntu-24.04 --cd /mnt/d/lightweight-editor --exec git rev-parse phase2-ui | Out-String).Trim()
        gpu = @(Get-CimInstance Win32_VideoController | Select-Object Name, DriverVersion, CurrentHorizontalResolution, CurrentVerticalResolution)
        coldCache = '未验证；未清系统缓存或更改系统设置'
    }
    Save-Json $environment (Join-Path $output 'environment.json')
    $startup = [ordered]@{}
    foreach ($kind in @('qt', 'kestrel')) {
        $samples = @()
        foreach ($round in 1..23) {
            $destination = Join-Path $output "$kind-$round.json"
            $env:GIT_TRACE2_EVENT = Join-Path $output "$kind-$round.trace2.jsonl"
            if ($kind -eq 'qt') {
                $process = Start-MeasuredProcess (Join-Path $bin 'kestrel-qt-baseline.exe') @($destination)
            } else {
                $process = Start-MeasuredProcess (Join-Path $bin 'kestrel.exe') @('--bench', $destination, $root)
            }
            Wait-MeasuredProcess $process
            $sample = Get-Content -Raw -LiteralPath $destination | ConvertFrom-Json
            if ($kind -eq 'kestrel' -and $sample.project.Replace('\', '/') -ne $root.Replace('\', '/')) {
                throw '首帧没有打开真实项目'
            }
            if ($round -gt 3) { $samples += [double]$sample.firstFrameMs }
        }
        $startup[$kind] = [ordered]@{ rawMs = $samples; statisticsMs = (Get-Statistics $samples) }
        Write-Host "$kind 热缓存 p50=$($startup[$kind].statisticsMs.p50) ms p95=$($startup[$kind].statisticsMs.p95) ms"
    }
    Save-Json $startup (Join-Path $output 'startup.json')
    $env:GIT_TRACE2_EVENT = Join-Path $output 'scenarios.trace2.jsonl'
    $process = Start-MeasuredProcess (Join-Path $bin 'kestrel-bench-probe.exe') @($root, $output)
    $memory = @()
    try {
        foreach ($phase in @('project-idle', 'single-file', 'terminal-output')) {
            $ready = Join-Path $output "$phase.ready.json"
            $watch = [Diagnostics.Stopwatch]::StartNew()
            while (-not (Test-Path -LiteralPath $ready)) {
                if ($process.HasExited -or $watch.Elapsed.TotalSeconds -gt 60) { throw "未到达内存阶段：$phase" }
                Start-Sleep -Milliseconds 10
            }
            $childrenBefore = @(Get-Descendants $process.Id)
            $rows = @()
            for ($i = 0; $i -lt 10; $i++) {
                $children = @($childrenBefore | ForEach-Object { Get-MemoryRow $_.pid })
                $rows += [ordered]@{ index = $i; at = (Get-Date -Format o); main = (Get-MemoryRow $process.Id); children = $children }
                if ($i -ne 9) { Start-Sleep -Milliseconds 100 }
            }
            $childrenAfter = @(Get-Descendants $process.Id)
            $gpu = [ordered]@{ status = '未验证'; reason = '计数器不可用或本进程无实例；不能据此推断0 MB' }
            try {
                $counters = (Get-Counter '\GPU Process Memory(*)\Dedicated Usage', '\GPU Process Memory(*)\Shared Usage' -ErrorAction Stop).CounterSamples
                $own = @($counters | Where-Object { $_.InstanceName -match "^pid_$($process.Id)_" } | Select-Object Path, CookedValue)
                if ($own.Count) { $gpu = [ordered]@{ status = 'sampled'; counters = $own } }
            } catch { $gpu.reason = $_.Exception.Message }
            $memory += [ordered]@{ phase = $phase; samples = $rows; childrenBefore = $childrenBefore; childrenAfter = $childrenAfter; gpu = $gpu }
            New-Item -ItemType File -Path (Join-Path $output "$phase.continue") | Out-Null
            Save-Json $memory (Join-Path $output 'memory.json')
        }
        Wait-MeasuredProcess $process
    } finally {
        if (-not $process.HasExited) { $process.Kill($true); $process.WaitForExit() }
    }
    $observedChildren = @($memory | ForEach-Object { $_.childrenBefore; $_.childrenAfter } | Sort-Object pid -Unique)
    $remaining = @(foreach ($child in $observedChildren) {
        $live = Get-CimInstance Win32_Process -Filter "ProcessId=$($child.pid)"
        if ($live -and $live.CreationDate -eq $child.creationDate) { $child }
    })
    Save-Json @{ observed = $observedChildren; remaining = $remaining } (Join-Path $output 'children-after-exit.json')
    $scenarios = Get-Content -Raw -LiteralPath (Join-Path $output 'scenarios.json') | ConvertFrom-Json
    if ($scenarios.error) { throw $scenarios.error }
    $editor = @($scenarios.editor | ForEach-Object {
        [ordered]@{ bytes = $_.bytes; language = $_.language
            scrollLatencyMs = (Get-Statistics $_.scrollLatencyMs); scrollPaintMs = (Get-Statistics $_.scrollPaintMs)
            typingLatencyMs = (Get-Statistics $_.typingLatencyMs); typingPaintMs = (Get-Statistics $_.typingPaintMs) }
    })
    $validCancel = @($scenarios.searchCancel | Where-Object { $null -ne $_.exitMs })
    $summary = [ordered]@{ startup = $startup; editor = $editor
        searchCancel = [ordered]@{ captured = $validCancel.Count; requested = 20
            exitMs = $(if ($validCancel.Count) { Get-Statistics @($validCancel.exitMs) } else { $null })
            dispatchMs = (Get-Statistics @($scenarios.searchCancel.dispatchMs)) }
        terminal = [ordered]@{ payloadBytes = $scenarios.terminal.payloadBytes; completeMs = $scenarios.terminal.completeMs
            megabytesPerSecond = $scenarios.terminal.payloadBytes / 1000000 / ($scenarios.terminal.completeMs / 1000)
            paintMs = (Get-Statistics $scenarios.terminal.paintMs) }
        memory = @($memory | ForEach-Object { [ordered]@{ phase = $_.phase
            workingSetMB = (Get-Statistics @($_.samples.main.workingSetBytes | ForEach-Object { $_ / 1000000 }))
            privateMB = (Get-Statistics @($_.samples.main.privateBytes | ForEach-Object { $_ / 1000000 }))
            children = $_.childrenAfter; gpu = $_.gpu } }) }
    Save-Json $summary (Join-Path $output 'summary.json')
    $summary | ConvertTo-Json -Depth 8 | Write-Output
    Write-Host "原始数据：$output"
} finally {
    $env:GIT_TRACE2_EVENT = $oldTrace
    Pop-Location
}
