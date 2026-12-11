<# 从已安装程序正常入口测量进程启动到顶层窗口可见，测试配置不接触用户资料。 #>
param(
    [Parameter(Mandatory)][string]$Executable,
    [Parameter(Mandatory)][string]$Output,
    [string]$ExpectedVersion,
    [ValidateRange(3,200)][int]$Runs = 40
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/ui-comparison-native.ps1"
Assert-ComparisonDesktop
$workspace = 'D:\lightweight-editor'
$profile = [IO.Directory]::CreateDirectory((Join-Path $Output ('profile-' + [Guid]::NewGuid().ToString('N')))).FullName
$envOverride = @{LOCALAPPDATA="$profile/local";APPDATA="$profile/roaming"}
foreach ($path in $envOverride.Values) { [void][IO.Directory]::CreateDirectory($path) }
$rows = [Collections.Generic.List[object]]::new()
if ($ExpectedVersion) { Add-Type -AssemblyName UIAutomationClient,UIAutomationTypes }
$dpi = [CompareWindow]::SetThreadDpiAwarenessContext([IntPtr](-4))
try {
    for ($round=0; $round -le $Runs; $round++) {
        foreach ($scene in 'welcome','workspace') {
            $argument = if ($scene -eq 'welcome') { '--new-window' } else { $workspace }
            $clock = [Diagnostics.Stopwatch]::StartNew()
            $proc = Start-ComparisonProcess $Executable $workspace @($argument) $envOverride -CaptureError
            $stderr = $proc.StandardError.ReadToEndAsync()
            try {
                $window = Get-ComparisonWindow $proc
                $ms = $clock.Elapsed.TotalMilliseconds
                $firstTitle = [CompareWindow]::Title($window)
                $expected = if ($scene -eq 'workspace') { 'lightweight-editor — Kestrel' } else { 'Kestrel — 无项目' }
                # Rust 可先显示通用标题；不把尚未切到预期工作台的窗口算作就绪。
                $ready = $ms
                if ($firstTitle -cne $expected) {
                    [void](Wait-Comparison {
                        if ($proc.HasExited) { throw "等待预期窗口时进程退出：$($proc.ExitCode)" }
                        if ([CompareWindow]::Title($window) -ceq $expected) { $true }
                    } "窗口标题为「$expected」")
                    $ready = $clock.Elapsed.TotalMilliseconds
                }
                $geometry = Get-ComparisonGeometry $window
                $rows.Add([ordered]@{round=$round;scenario=$scene;visibleMs=[Math]::Round($ms,3);
                    readyMs=[Math]::Round($ready,3);width=$geometry.width;height=$geometry.height;dpi=$geometry.dpi;
                    title=$expected;firstTitle=$firstTitle})
                if ($round -eq 0) {
                    if ($ExpectedVersion -and $scene -eq 'welcome') {
                        $root = [Windows.Automation.AutomationElement]::FromHandle($window)
                        $condition = [Windows.Automation.PropertyCondition]::new(
                            [Windows.Automation.AutomationElement]::NameProperty,"v$ExpectedVersion")
                        [void](Wait-Comparison {
                            $element = $root.FindFirst([Windows.Automation.TreeScope]::Descendants,$condition)
                            if ($element) { $true }
                        } "欢迎页显示与安装包一致的版本 v$ExpectedVersion")
                        Write-Output "欢迎页版本 v$ExpectedVersion"
                    }
                    Save-ComparisonWindow $window (Join-Path $Output "$scene.png")
                }
            } catch {
                Stop-ComparisonProcess $proc
                throw "$($_.Exception.Message); $($stderr.GetAwaiter().GetResult())"
            } finally {
                Stop-ComparisonProcess $proc
                $proc.Dispose()
            }
        }
    }
} finally {
    if ($dpi -ne [IntPtr]::Zero) { [void][CompareWindow]::SetThreadDpiAwarenessContext($dpi) }
    ConvertTo-Json -InputObject @($rows.ToArray()) -Depth 4 | Set-Content -LiteralPath "$Output/startup.json" -Encoding utf8
    if ((Split-Path $profile -Parent) -ceq [IO.Path]::GetFullPath($Output).TrimEnd('\','/') -and (Split-Path $profile -Leaf) -match '^profile-[0-9a-f]{32}$') {
        Remove-Item -LiteralPath $profile -Recurse
    }
}
Write-Output "进程至窗口可见：每场景 $Runs 样本 + 1 次预热，结果 $Output/startup.json"
exit 0
