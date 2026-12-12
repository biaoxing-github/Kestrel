<# Windows 桌面回归：打开真实项目；编辑、写盘和子进程使用本轮自己的夹具。 #>
param([Parameter(Mandatory)][string]$Output,[string[]]$Cases,[string]$Executable)
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
$project = 'D:\lightweight-editor'
$repo = Split-Path $PSScriptRoot -Parent
if (!$Executable) { $Executable = "$repo/rust-ui/target/release/kestrel-rust-ui.exe" }
$exe = (Resolve-Path -LiteralPath $Executable).ProviderPath
. "$PSScriptRoot\ui-comparison-native.ps1"
Assert-ComparisonDesktop
Add-Type -AssemblyName UIAutomationClient,UIAutomationTypes
$out = [IO.Directory]::CreateDirectory((Join-Path $Output (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))).FullName
# 文件树按视口虚拟化。让监听用例的新文件处在首屏，不依赖历史报告目录的数量。
$fixtureRoot = Join-Path $project '.codex\00-ui-fixtures'
$fixtures = [IO.Directory]::CreateDirectory((Join-Path $fixtureRoot ([Guid]::NewGuid().ToString('N')))).FullName
$utf8 = [Text.UTF8Encoding]::new($false)
$utf8Bom = [Text.UTF8Encoding]::new($true)
$results = [Collections.Generic.List[object]]::new()
$descendants = [Windows.Automation.TreeScope]::Descendants
$scope = [CompareWindow]::SetThreadDpiAwarenessContext([IntPtr](-4))
$source = Join-Path $project 'app\main.cpp'

function Assert-Case([bool]$Condition,[string]$Reason) {
    if (!$Condition) { throw $Reason }
}
function Find-Ui([string]$Name,[string]$Type='') {
    $condition = [Windows.Automation.PropertyCondition]::new([Windows.Automation.AutomationElement]::NameProperty,$Name)
    foreach ($e in $script:root.FindAll($descendants,$condition)) {
        try {
            if ($e.Current.IsEnabled -and (!$Type -or $e.Current.ControlType.ProgrammaticName -eq "ControlType.$Type")) { return $e }
        } catch [Windows.Automation.ElementNotAvailableException] {
            # 虚拟列表可能刚好在枚举时换页。
        }
    }
}
function Wait-Ui([string]$Name,[string]$Type='') {
    Wait-Comparison {Find-Ui $Name $Type} "界面出现「$Name」"
}
function Invoke-Ui([string]$Name) {
    $e = Wait-Ui $Name Button
    $e.GetCurrentPattern([Windows.Automation.InvokePattern]::Pattern).Invoke()
}
function Set-UiText([string]$Name,[string]$Value) {
    $e = Wait-Ui $Name Edit
    $e.GetCurrentPattern([Windows.Automation.ValuePattern]::Pattern).SetValue($Value)
}
function Open-PaletteQuery([string]$Query) {
    Invoke-Ui '搜索文件、命令'
    Set-UiText '输入文件名或命令' $Query
    # 设置值与后台结果分开交付；不能点到空查询里碰巧同名的旧条目。
    [void](Wait-Comparison {
        $e = Find-Ui '输入文件名或命令' Edit
        if ($e -and $e.GetCurrentPattern([Windows.Automation.ValuePattern]::Pattern).Current.Value -ceq $Query -and
            ($Query -eq '打开文件' -or !(Find-Ui '打开文件' Button))) {$true}
    } "命令面板应用查询「$Query」")
}
function Invoke-CommandFromPalette([string]$Name) {
    Open-PaletteQuery $Name
    Invoke-Ui $Name
}
function Editor {
    Wait-Comparison {
        $e = [CompareWindow]::Child($script:window,'Scintilla')
        if ($e -ne [IntPtr]::Zero) {$e}
    } '可见 Scintilla 文档'
}
function Sci([IntPtr]$Editor,[uint32]$Message,[int]$W=0,[int]$L=0) {
    [CompareWindow]::SendMessage($Editor,$Message,[IntPtr]$W,[IntPtr]$L).ToInt64()
}
function Char([IntPtr]$Editor,[string]$Text) {
    # WM_CHAR 是控件的正常输入入口；不发全局字符、不覆盖剪贴板。
    foreach ($unit in $Text.ToCharArray()) { [void](Sci $Editor 0x102 ([int]$unit) 1) }
}
function Open-App([string]$Target='', [hashtable]$DefaultProfile) {
    $args = @()
    if (!$DefaultProfile) { $args = @('--data-dir',$script:profile,'--workspace',$project) }
    if ($Target) {
        if ($DefaultProfile) { $args += @('--workspace',$project) }
        $args += $Target
    }
    $environment = @{PYTHONNOUSERSITE='1';PYTHONDONTWRITEBYTECODE='1'}
    if ($DefaultProfile) {
        foreach ($key in $DefaultProfile.Keys) { $environment[$key] = $DefaultProfile[$key] }
    }
    $script:process = Start-ComparisonProcess $exe $project $args $environment -CaptureError
    $stderr = $script:process.StandardError.ReadToEndAsync()
    $script:children.Add(@{process=$script:process;stderr=$stderr})
    $script:window = Get-ComparisonWindow $script:process
    [void](Set-ComparisonGeometry $script:window 2112 1320)
    $script:root = [Windows.Automation.AutomationElement]::FromHandle($script:window)
    # 初始工作台标题及标签来自真实窗体，之后才驱动输入。
    [void](Wait-Comparison {
        if ([CompareWindow]::Title($script:window) -eq 'lightweight-editor — Kestrel') { $true }
    } '真实工作区标题')
}
function Start-Sibling([string[]]$Arguments) {
    $p = Start-ComparisonProcess $exe $project (@('--data-dir',$script:profile) + $Arguments) -CaptureError
    $script:children.Add(@{process=$p;stderr=$p.StandardError.ReadToEndAsync()})
    $p
}
function Forward-Open([string[]]$Arguments) {
    $sender = Start-Sibling $Arguments
    Assert-Case ($sender.WaitForExit(4000)) '转发者没有立即退出'
    if ($sender.ExitCode -ne 0) {
        $child = $script:children | Where-Object {$_.process -eq $sender}
        throw "转发失败（$($sender.ExitCode)）：$($child.stderr.GetAwaiter().GetResult())"
    }
    Assert-Case ([CompareWindow]::IsWindowVisible($script:window)) '转发导致原窗口消失'
}
function Read-ProbeFile([string]$Path) {
    # 测量读句柄允许编辑器替换文件，不参与制造保存失败。
    try {
        $file = [IO.File]::Open($Path,'Open','Read',([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
    } catch [IO.IOException] {
        if (($_.Exception.HResult -band 0xffff) -in 2,32,33) { return }
        throw
    }
    try {
        $bytes = [IO.MemoryStream]::new()
        try { $file.CopyTo($bytes); return ,$bytes.ToArray() } finally { $bytes.Dispose() }
    } finally { $file.Dispose() }
}
function Read-ProbeText([string]$Path) {
    $bytes = Read-ProbeFile $Path
    if ($null -ne $bytes) { $utf8.GetString($bytes) }
}
function Close-App([switch]$CheckVisibility) {
    [void][CompareWindow]::PostMessage($script:window,0x10,[IntPtr]::Zero,[IntPtr]::Zero)
    if ($CheckVisibility) {
        [void](Wait-Comparison { ![CompareWindow]::IsWindowVisible($script:window) } '主窗口应先消失，不等待 Java 语言服务退出' 350)
    }
    Assert-Case ($script:process.WaitForExit(4000)) '干净退出超时'
    Assert-Case ($script:process.ExitCode -eq 0) "程序退出码 $($script:process.ExitCode)"
}
function Screen([string]$Name) {
    $file = Join-Path $out "$Name.png"
    Save-ComparisonWindow $script:window $file
    $file
}
function Client-Origin([IntPtr]$Child) {
    $origin = [CompareWindow+Point]::new()
    Assert-Case ([CompareWindow]::ClientToScreen($Child,[ref]$origin)) '无法读取控件位置'
    $origin
}
function Click-Control([IntPtr]$Handle,[int]$X,[int]$Y) {
    # 只向本轮专用窗口派发鼠标消息；即使桌面锁定也不移动实体指针。
    $coords = [CompareWindow]::ClientPoint($X,$Y)
    [void][CompareWindow]::SendMessage($Handle,0x200,[IntPtr]::Zero,$coords)
    [void][CompareWindow]::SendMessage($Handle,0x201,[IntPtr]1,$coords)
    [void][CompareWindow]::SendMessage($Handle,0x202,[IntPtr]::Zero,$coords)
}
function Invoke-DefinitionClick([IntPtr]$Ed,[int]$Byte) {
    # 从正文位置反算客户区设备像素，不能依赖显示缩放或固定字符宽度。
    $x = (Sci $Ed 2164 0 $Byte) + 2
    $y = (Sci $Ed 2165 0 $Byte) + 4
    $point = [CompareWindow]::ClientPoint($x,$y).ToInt32()
    $hit = Sci $Ed 2562 $x $y
    Assert-Case ($hit -eq $Byte) "坐标换算错误：$Byte -> $hit"
    [void](Sci $Ed 0x201 9 $point)
    [void](Sci $Ed 0x202 8 $point)
}
function Assert-SolidGutter([IntPtr]$Ed,[int]$Left,[int]$Width,[int]$Y,[int]$H,[string]$Hex,[string]$Name) {
    # 直接抓编辑器子窗口，避免主窗缩放前后的坐标与截图不一致。
    $file = Join-Path $out "$Name.png"
    $pixels = Get-ComparisonImage $Ed
    if ($H -eq 0) { $H = $pixels.Height }
    $mismatch = 0
    $color = [Drawing.ColorTranslator]::FromHtml($Hex).ToArgb()
    try {
        $pixels.Save($file,[Drawing.Imaging.ImageFormat]::Png)
        for ($dy=0; $dy -lt $H; $dy++) {
            for ($dx=0; $dx -lt $Width; $dx++) {
                if ($pixels.GetPixel($Left+$dx,$Y+$dy).ToArgb() -ne $color) { $mismatch++ }
            }
        }
    } finally {$pixels.Dispose()}
    $dpi = [CompareWindow]::GetDpiForWindow($Ed)
    $row = [ordered]@{theme=$Name;dpi=$dpi;expected=$Hex;width=$Width;height=$H;mismatch=$mismatch;image=$file}
    $row | ConvertTo-Json -Compress | Add-Content -LiteralPath (Join-Path $out 'fold-gutter-pixels.jsonl') -Encoding utf8
    Assert-Case ($mismatch -eq 0) "$Name 的空折叠栏出现 $mismatch 个非背景像素，系统 DPI=$dpi"
}
function Run-Case([string]$Name,[scriptblock]$Run,[switch]$UpgradeOnly) {
    if ($Cases -and $Name -notin $Cases) { return }
    if ($UpgradeOnly -and !$Cases) { return }
    $dir = [IO.Directory]::CreateDirectory((Join-Path $fixtures $Name)).FullName
    $script:profile = [IO.Directory]::CreateDirectory((Join-Path $out "$Name-profile")).FullName
    $script:process = $null
    $script:children = [Collections.Generic.List[hashtable]]::new()
    $script:window = [IntPtr]::Zero
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $failure = $null
    try { & $Run $dir } catch {
        $failure = $_.Exception.Message
        if ($script:window -ne [IntPtr]::Zero -and !$script:process.HasExited) {
            try { [void](Screen "$Name-failed") } catch { Write-Warning $_.Exception.Message }
        }
    } finally {
        foreach ($c in $script:children) {
            Stop-ComparisonProcess $c.process
            $log = $c.stderr.GetAwaiter().GetResult()
            if ($log) { $log | Set-Content -LiteralPath (Join-Path $out "$Name-$($c.process.Id).stderr.log") }
            $c.process.Dispose()
        }
    }
    $row = [ordered]@{case=$Name;pass=(!$failure);seconds=[Math]::Round($timer.Elapsed.TotalSeconds,3);failure=$failure}
    $results.Add($row)
    $row | ConvertTo-Json -Compress
}

try {
    Run-Case 'review-fixes' {
        param($dir)
        $file=Join-Path $dir 'review.txt'
        [IO.File]::WriteAllText($file,'seed',$utf8)
        [IO.File]::WriteAllText("$script:profile/settings.json",'{"editor.tabSize":4}',$utf8)
        Open-App $file
        $ed=Editor
        [void](Sci $ed 2013)
        Char $ed ("{"+[char]10+'abc')
        Assert-Case ([CompareWindow]::EditorText($ed) -ceq ("{"+[char]10+'    abc')) '快速输入时换行缩进未同步执行'
        Invoke-CommandFromPalette '保存'
        [IO.File]::WriteAllText("$script:profile/settings.json",'{"ui.theme":"missing-theme"}',$utf8)
        [void](Wait-Comparison {
            $condition=[Windows.Automation.PropertyCondition]::new([Windows.Automation.AutomationElement]::ControlTypeProperty,[Windows.Automation.ControlType]::Text)
            @($script:root.FindAll($descendants,$condition) | Where-Object {$_.Current.Name -like '*找不到设置指定的主题*'}).Count -gt 0
        } '设置错误无需打开浮层即可在状态栏看到')
        [IO.File]::WriteAllText("$script:profile/settings.json",'{}',$utf8)
        [void](Sci $ed 2013)
        Char $ed ('needle ' * 1101)
        Invoke-CommandFromPalette '文件内替换'
        Set-UiText '查找内容' 'needle'
        [void](Wait-Ui '共 1000+ 个' Text)
        Set-UiText '替换内容' 'done'
        Invoke-Ui '全部替换'
        [void](Wait-Comparison {([CompareWindow]::EditorText($ed) -ceq ('done ' * 1101))} '全部替换不受计数上限截断')
        Invoke-Ui '关闭查找'
        Invoke-CommandFromPalette '保存'
        # 会话损坏只影响会话写入，不应把干净文档的退出流程锁住。
        [IO.File]::WriteAllText("$script:profile/state.json",'{broken',$utf8)
        [void][CompareWindow]::PostMessage($script:window,0x10,[IntPtr]::Zero,[IntPtr]::Zero)
        Assert-Case ($script:process.WaitForExit(5000) -and $script:process.ExitCode -eq 0) '会话写入失败阻止窗口退出'
    }

    Run-Case 'qt-default-profile-import' {
        param($dir)
        $file = Join-Path $dir 'migrated.txt'
        $other = Join-Path $dir 'other.txt'
        $disk = '磁盘原文'
        $dirty = 'Qt 未保存的正文'
        [IO.File]::WriteAllText($file,$disk,$utf8)
        [IO.File]::WriteAllText($other,'另一个标签',$utf8)
        $local = Join-Path $dir 'local'
        $roaming = Join-Path $dir 'roaming'
        $qt = [IO.Directory]::CreateDirectory((Join-Path $local 'Kestrel')).FullName
        $qtRoaming = [IO.Directory]::CreateDirectory((Join-Path $roaming 'Kestrel')).FullName
        $profilePath = Join-Path $local 'Kestrel Rust'
        $envOverride = @{LOCALAPPDATA=$local;APPDATA=$roaming}
        $projectForward = $project.Replace('\','/')
        $state = @{
            'workspace.recent'=@($projectForward)
            'workspace.tabs'=@{ $projectForward=@{active=1;tabs=@(
                @{path=$other.Replace('\','/');cursor=0;firstLine=0},
                @{path=$file.Replace('\','/');cursor=3;firstLine=0}
            )}}
            'theme.current'='builtin:zinc'
        } | ConvertTo-Json -Depth 7
        [IO.File]::WriteAllText((Join-Path $qt 'state.json'),$state,$utf8)
        $settings = '{"editor.fontSize":17}'
        [IO.File]::WriteAllText((Join-Path $qtRoaming 'settings.json'),$settings,$utf8)
        $sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
        $sessionId = [Diagnostics.Process]::GetCurrentProcess().SessionId
        $sourceFiles = @{}
        foreach ($instance in 'default','named-fixture') {
            $identity = "Kestrel-u$sid-s$sessionId-$instance".ToLowerInvariant()
            $key = [Convert]::ToHexString([Security.Cryptography.SHA1]::HashData($utf8.GetBytes($identity))).ToLowerInvariant()
            $workspaceKey = [Convert]::ToHexString([Security.Cryptography.SHA1]::HashData($utf8.GetBytes($projectForward.ToLowerInvariant()))).ToLowerInvariant()
            $store = [IO.Directory]::CreateDirectory((Join-Path $qt "backup/instances/$key/$workspaceKey")).FullName
            $bak = Join-Path $store "$instance.bak"
            $body = if ($instance -eq 'default') { $dirty } else { '不得导入的命名实例正文' }
            $head = @{
                schema=1; backupId=$instance; workspace=$projectForward; path=$file.Replace('\','/')
                encoding='UTF-8'; bom=$false; eol='LF'
                disk=@{exists=$true;mtimeMs=([DateTimeOffset][IO.File]::GetLastWriteTimeUtc($file)).ToUnixTimeMilliseconds();size=$utf8.GetByteCount($disk)}
                cursor=6;firstLine=0;textVersion=1;textBytes=$utf8.GetByteCount($body)
            } | ConvertTo-Json -Depth 4 -Compress
            $serialized = $head + [char]10 + $body
            [IO.File]::WriteAllText($bak,$serialized,$utf8)
            $sourceFiles[$bak] = $serialized
        }

        # 一份坏备份和一个缺路径标签不能拖垮其他合法恢复文件。
        $badHead = @{schema=2;backupId='broken';workspace=$projectForward;path=$file.Replace('\','/');encoding='UTF-8';bom=$false;eol='LF';disk=@{exists=$false;size=0};cursor=0;firstLine=0;textBytes=0} | ConvertTo-Json -Depth 4 -Compress
        $defaultBackup = @($sourceFiles.Keys | Where-Object {$_ -like '*default.bak'})[0]
        $brokenPath = Join-Path (Split-Path $defaultBackup) 'broken.bak'
        [IO.File]::WriteAllText($brokenPath,$badHead+[char]10,$utf8)
        $stateObject = $state | ConvertFrom-Json -AsHashtable
        $stateObject['workspace.tabs'][$projectForward].tabs += @{cursor=0}
        $state=$stateObject | ConvertTo-Json -Depth 8
        [IO.File]::WriteAllText((Join-Path $qt 'state.json'),$state,$utf8)

        # 不传 data-dir 或 workspace：验证生产参数、最近项目及活动标签。
        Open-App -DefaultProfile $envOverride
        [void](Wait-Ui 'other.txt' TabItem)
        $ed = Editor
        Assert-Case ([CompareWindow]::EditorText($ed) -ceq $dirty -and (Sci $ed 2159) -ne 0 -and (Sci $ed 2008) -eq 6) '首次默认启动没有恢复活动标签、未保存正文或光标'
        $migrationReport=Read-ProbeText (Join-Path $profilePath 'QT-IMPORT.txt')
        Assert-Case ($migrationReport -match '跳过无效备份：1' -and $migrationReport -match '跳过无效标签：1') '没有统计跳过损坏的 Qt 备份和缺路径标签'
        Assert-Case ((Read-ProbeText $file) -ceq $disk -and (Read-ProbeText (Join-Path $profilePath 'settings.json')) -ceq $settings) '恢复覆盖了工作区原文或未迁入漫游设置'
        Invoke-CommandFromPalette '保存'
        [void](Wait-Comparison { if ((Read-ProbeText $file) -ceq $dirty -and (Sci $ed 2159) -eq 0) {$true} } '恢复后可以正常保存')
        Close-App

        # Qt 原 .bak 保留；若重复迁移，已保存正文会再次变脏。
        Open-App -DefaultProfile $envOverride
        $ed = Editor
        Assert-Case ([CompareWindow]::EditorText($ed) -ceq $dirty -and (Sci $ed 2159) -eq 0) '第二次启动覆盖了 Rust 已保存状态'
        Assert-Case ((Read-ProbeText (Join-Path $qt 'state.json')) -ceq $state -and
            (Read-ProbeText (Join-Path $qtRoaming 'settings.json')) -ceq $settings) 'Rust 写入了 Qt 原设置或会话'
        foreach ($path in $sourceFiles.Keys) {
            Assert-Case ((Read-ProbeText $path) -ceq $sourceFiles[$path]) 'Rust 写入了 Qt 原恢复副本'
        }
        Close-App
    }

    Run-Case 'fold-gutter' {
        param($dir)
        $plain = Join-Path $dir 'two-lines.txt'
        [IO.File]::WriteAllText($plain,("recent" + [char]10 + "minutes"),$utf8)
        [IO.File]::WriteAllText("$script:profile/settings.json",'{"ui.theme":"shadcn-paper"}',$utf8)
        Open-App $plain
        $ed = Editor
        foreach ($size in @(@(2112,1320),@(960,1000))) {
            [void](Set-ComparisonGeometry $script:window $size[0] $size[1])
            $gitWidth = Sci $ed 2243 1
            $foldWidth = Sci $ed 2243 2
            Assert-Case ($gitWidth -gt 0 -and $foldWidth -gt 0) '编辑器侧栏被隐藏'
            # 两行纯文本没有折叠/差异标记，检查两条侧栏全高，包括正文下方。
            Assert-SolidGutter $ed (Sci $ed 2243 0) ($gitWidth+$foldWidth) 0 0 '#fffcf0' "Flexoki-Light-plain-$($size[0])"
        }
        Close-App
        [IO.File]::WriteAllText("$script:profile/settings.json",'{"ui.theme":"shadcn-zinc"}',$utf8)
        $file = Join-Path $dir 'fold.cpp'
        $original = "// 第一行`n// 空白折叠栏`n// 第三行`n`nint add(int a) {`n    return a + 1;`n}`n"
        [IO.File]::WriteAllText($file,$original,$utf8)
        Open-App $file
        $ed = Editor
        $line = 4
        [void](Wait-Comparison { if ((Sci $ed 2223 $line) -band 0x2000) {$true} } '语法分析生成函数折叠')
        $left = (Sci $ed 2243 0) + (Sci $ed 2243 1)
        $width = Sci $ed 2243 2
        Assert-Case ($width -gt 4) '折叠点击区不存在'
        $lineHeight = Sci $ed 2279
        if (Find-Ui '缺少 C/C++ 语言服务（clangd）' Text) {
            Invoke-Ui '不再提示'
            [void](Wait-Comparison { if (!(Find-Ui '缺少 C/C++ 语言服务（clangd）' Text)) {$true} } '提示卡片已关闭')
        }
        Assert-SolidGutter $ed ($left+2) ($width-4) $lineHeight ($lineHeight*3-1) '#2d353b' 'Everforest'
        $x = [int]($left+$width/2)
        $y = [int]((Sci $ed 2165 0 (Sci $ed 2167 $line))+$lineHeight/2)
        Click-Control $ed $x $y
        [void](Wait-Comparison { if ((Sci $ed 2230 $line) -eq 0 -and (Sci $ed 2228 ($line+1)) -eq 0) {$true} } '点击折叠栏收起函数')
        Click-Control $ed $x $y
        [void](Wait-Comparison { if ((Sci $ed 2230 $line) -eq 1 -and (Sci $ed 2228 ($line+1)) -eq 1) {$true} } '同一命中区恢复折叠行')
        Assert-Case ([CompareWindow]::EditorText($ed) -ceq $original) '折叠改变了文档内容'
        Invoke-Ui '切换亮色 / 深色'
        [void](Wait-Comparison { if ((Sci $ed 2482 33) -eq 0xf0fcff) {$true} } '切换到 Qt 同款 Flexoki Light 色板')
        Assert-SolidGutter $ed ($left+2) ($width-4) $lineHeight ($lineHeight*3-1) '#fffcf0' 'Flexoki-Light'
        Close-App
    }

    Run-Case 'editor-viewport-wheel-wrap' {
        param($dir)
        $file = Join-Path $dir 'scroll.txt'
        $original = ('column ' * 550) + [char]10 + ((1..250 | ForEach-Object {"line $_"}) -join [char]10)
        [IO.File]::WriteAllText($file,$original,$utf8)
        Open-App $file
        $ed = Editor
        $parent = Client-Origin $script:window
        $w = Get-ComparisonGeometry $script:window
        $barSize = [Math]::Round(6*1.1*$w.dpi/96)
        $viewport = Wait-Comparison {
            $g = Get-ComparisonGeometry $ed
            $x = (Client-Origin $ed).X - $parent.X
            if ([Math]::Abs($w.width - $x - $g.width - $barSize) -le 1 -and
                $g.height -gt 0 -and (Sci $ed 2275) -gt (2*$g.width)) {$g}
        } '原生视口已为 Qt 样式滚动条留出设备像素'
        $location = Client-Origin $ed
        [void](Sci $ed 2160 1 4)
        $caret = Sci $ed 2008
        $anchor = Sci $ed 2009
        Assert-Case ($caret -eq 4 -and $anchor -eq 1) "未建立初始选区：$anchor/$caret"
        $bottom = $location.Y - $parent.Y + $viewport.height
        Assert-Case ($bottom -lt $w.height -and $bottom -gt 100) '滚动条测试坐标超出编辑分区'

        # 隔离桌面会立即返回 CursorLeft；只向控件验证原生滚轮，滑块拖拽另由 CPUI 离屏场景验证。
        $first = Sci $ed 2152
        $offset = Sci $ed 2398
        $point = [CompareWindow]::ClientPoint(($location.X+80),($location.Y+120))
        [void][CompareWindow]::SendMessage($ed,0x20a,[IntPtr]((0xff88L -shl 16)),$point)
        [void][CompareWindow]::SendMessage($ed,0x20e,[IntPtr]((120L -shl 16)),$point)
        $afterRow = Sci $ed 2152
        $afterX = Sci $ed 2398
        Assert-Case ($afterRow -gt $first -and $afterX -gt $offset) "原生滚轮未前进：行 $first → $afterRow，横向 $offset → $afterX"
        Assert-Case (((Sci $ed 2008) -eq $caret) -and ((Sci $ed 2009) -eq $anchor)) "滚轮改变了选区：$(Sci $ed 2009)/$(Sci $ed 2008)"
        [void](Screen 'editor-viewport')

        Invoke-CommandFromPalette '切换自动换行'
        [void](Wait-Comparison {
            $g = Get-ComparisonGeometry $ed
            if ((Sci $ed 2269) -ne 0 -and (Sci $ed 2235) -gt 1 -and $g.height -gt $viewport.height) {$true}
        } '换行隐藏横向滚动条并归还高度')
        [void](Set-ComparisonGeometry $script:window 1792 1120)
        [void](Wait-Comparison {
            $g = Get-ComparisonGeometry $ed
            if ($g.width -lt $viewport.width -and $g.height -lt $viewport.height -and (Sci $ed 2235) -gt 1) {$true}
        } '缩小窗口后重新排列折行和视口')
        Assert-Case ([CompareWindow]::EditorText($ed) -ceq $original) '滚动和换行改变正文'
        Close-App
    }

    Run-Case 'project-instance-open-queue' {
        param($dir)
        $file = Join-Path $dir '保留编辑.txt'
        $later = Join-Path $dir '相对 文件.txt'
        $last = Join-Path $dir '第二次打开.txt'
        [IO.File]::WriteAllText($file,'primary',$utf8)
        [IO.File]::WriteAllText($later,'queued-first',$utf8)
        [IO.File]::WriteAllText($last,'queued-last',$utf8)
        Open-App $file
        $ed = Editor
        # 最小化前最大化，用 Windows 的原生状态核对而不是只看按钮文案。
        [void][CompareWindow]::ShowWindowAsync($script:window,3)
        [void](Wait-Comparison {if ([CompareWindow]::IsZoomed($script:window)) {$true}} '本轮窗口已最大化')
        [void][CompareWindow]::ShowWindowAsync($script:window,6)
        [void](Wait-Comparison {if ([CompareWindow]::IsIconic($script:window)) {$true}} '本轮窗口已最小化')
        Forward-Open @($project)
        [void](Wait-Comparison {
            if (![CompareWindow]::IsIconic($script:window) -and [CompareWindow]::IsZoomed($script:window)) {$true}
        } '同项目启动恢复原有最大化窗体')
        Assert-Case ((Get-ComparisonWindow $script:process) -eq $script:window) '同工作区另建了窗口'
        [void](Sci $ed 2160 0 0)
        Char $ed '脏'
        Invoke-CommandFromPalette '关闭标签'
        [void](Wait-Ui '保存修改？' Text)
        Forward-Open @([IO.Path]::GetRelativePath($project,$later))
        Forward-Open @('--workspace',$project,$last)
        Assert-Case (!(Find-Ui (Split-Path -Leaf $later) Button) -and !(Find-Ui (Split-Path -Leaf $last) Button)) '待确认时提前打开了文件'
        Invoke-Ui '取消'
        [void](Wait-Ui (Split-Path -Leaf $later) Button)
        [void](Wait-Comparison {
            if ([CompareWindow]::EditorText((Editor)) -ceq 'queued-last') {$true}
        } '关闭模态确认后按转发顺序打开两个文件')
        Invoke-Ui '保留编辑.txt'
        [void](Wait-Comparison {
            $edited = Editor
            if ([CompareWindow]::EditorText($edited) -ceq '脏primary' -and (Sci $edited 2159) -ne 0) {$true}
        } '转发切换不丢弃原未保存正文')

        # 系统文件框与应用内确认使用不同入口，都不能提前交付文件。
        Invoke-CommandFromPalette '打开文件'
        $dialog = Wait-Comparison {
            $handle = [CompareWindow]::Dialog($script:process.Id,'打开文件')
            if ($handle -ne [IntPtr]::Zero -and ![CompareWindow]::IsWindowEnabled($script:window)) {$handle}
        } '本轮原生打开文件框'
        Forward-Open @($later)
        Assert-Case (![CompareWindow]::IsWindowEnabled($script:window) -and
            ([CompareWindow]::EditorText($ed) -ceq '脏primary')) '系统文件框打开时提前切换了文档'
        [void][CompareWindow]::PostMessage($dialog,0x10,[IntPtr]::Zero,[IntPtr]::Zero)
        [void](Wait-Comparison {
            if ([CompareWindow]::IsWindowEnabled($script:window) -and
                [CompareWindow]::EditorText((Editor)) -ceq 'queued-first') {$true}
        } '取消系统文件框后交付排队的文件')
        [void][CompareWindow]::PostMessage($script:window,0x10,[IntPtr]::Zero,[IntPtr]::Zero)
        [void](Wait-Ui '未保存的修改' Text)
        Forward-Open @($later)
        Invoke-Ui '全部保存'
        [void](Wait-Ui '还有外部打开请求尚未处理' Text)
        Forward-Open @($last)
        [void](Wait-Ui '还有 2 条请求。是否仍然退出？' Text)
        [void](Screen 'pending-external-open')
        Invoke-Ui '继续打开'
        [void](Wait-Comparison {
            if ([CompareWindow]::EditorText((Editor)) -ceq 'queued-last') {$true}
        } '取消退出后交付两次转发')
        Assert-Case ((Read-ProbeText $file) -ceq '脏primary') '继续打开撤销了此前已确认的保存'
        Close-App
    }

    Run-Case 'welcome-recent-alignment' {
        param($dir)
        $missing = '这是一个用于验证最近项目长中文名称和路径不会撑开列表的失效目录'
        $projectName = Split-Path -Leaf $project
        [IO.File]::WriteAllText("$script:profile/state.json", (@{
            recent = @($project, (Join-Path $dir $missing))
            theme = 'shadcn-paper'
        } | ConvertTo-Json -Compress), $utf8)
        $welcome = Start-Sibling @('--new-window')
        $script:process = $welcome
        $script:window = Get-ComparisonWindow $welcome
        $script:root = [Windows.Automation.AutomationElement]::FromHandle($script:window)
        $buttons = [Windows.Automation.PropertyCondition]::new(
            [Windows.Automation.AutomationElement]::ControlTypeProperty, [Windows.Automation.ControlType]::Button)
        foreach ($size in @(@(2112, 1320), @(960, 1000))) {
            [void](Set-ComparisonGeometry $script:window $size[0] $size[1])
            $openNew = Wait-Ui '在新窗口中打开' Button
            $remove = Wait-Ui '移除失效项目' Button
            $rows = @(Wait-Comparison {
                $items = @($script:root.FindAll($descendants, $buttons) | Where-Object {
                    $_.Current.Name.StartsWith($projectName) -or $_.Current.Name.StartsWith($missing)
                })
                if ($items.Count -eq 2) { $items }
            } '显示长短两个最近项目')
            $a, $b = $rows[0].Current.BoundingRectangle, $rows[1].Current.BoundingRectangle
            $rightA, $rightB = $openNew.Current.BoundingRectangle, $remove.Current.BoundingRectangle
            [void](Screen "welcome-recent-$($size[0])")
            Assert-Case ($a.Left -eq $b.Left -and $a.Right -eq $b.Right -and
                $rightA.Left -eq $rightB.Left -and $rightA.Right -eq $rightB.Right -and
                $a.Right -le $rightA.Left) '长名称挤占最近项目的行宽或操作列'
        }
        Invoke-Ui '移除失效项目'
        [void](Wait-Comparison { !(Find-Ui '移除失效项目' Button) } '失效项目移除后不再显示')
        Invoke-Ui $projectName
        [void](Wait-Comparison {
            [CompareWindow]::Title($script:window) -eq "$projectName — Kestrel"
        } '最近项目打开真实工作区')
        Close-App
    }

    Run-Case 'project-and-welcome-state' {
        param($dir)
        $a = Join-Path $dir 'project-only.txt'
        $b = Join-Path $dir 'welcome-only.txt'
        [IO.File]::WriteAllText($a,'from-project',$utf8)
        [IO.File]::WriteAllText($b,'from-welcome',$utf8)
        Open-App $a
        [void](Wait-Comparison {
            $state = Read-ProbeText "$script:profile\state.json" | ConvertFrom-Json -AsHashtable
            if ($state -and $state.recent -contains $project) {$true}
        } '真实项目已写入最近项目列表')
        $welcome = Start-Sibling @('--new-window',$b)
        $welcomeWindow = Get-ComparisonWindow $welcome
        [void](Wait-Comparison {
            if ([CompareWindow]::Title($welcomeWindow) -eq 'Kestrel — 无项目') {$true}
        } '新窗口不接管已开的工作区')
        $projectWindow, $projectRoot = $script:window, $script:root
        try {
            $script:window = $welcomeWindow
            $script:root = [Windows.Automation.AutomationElement]::FromHandle($welcomeWindow)
            $ed = Editor
            Char $ed '改'
            Invoke-CommandFromPalette '打开最近项目…'
            Invoke-Ui 'lightweight-editor'
            [void](Wait-Ui 'lightweight-editor 已在其他窗口打开' Text)
            Assert-Case ([CompareWindow]::Title($welcomeWindow) -eq 'Kestrel — 无项目' -and
                [CompareWindow]::EditorText($ed) -ceq '改from-welcome' -and (Sci $ed 2159) -ne 0) '打开已占用项目导致切换或丢失未保存编辑'
            Invoke-CommandFromPalette '保存'
            [void](Wait-Comparison {if ((Read-ProbeText $b) -ceq '改from-welcome') {$true}} '欢迎窗仍可正常保存')
        } finally {
            $script:window, $script:root = $projectWindow, $projectRoot
        }
        Forward-Open @([IO.Path]::GetRelativePath($project,$b))
        [void](Wait-Comparison {
            if ([CompareWindow]::EditorText((Editor)) -ceq '改from-welcome') {$true}
        } '项目包含的相对文件优先发往项目窗口，而不是新欢迎窗')
        [void][CompareWindow]::PostMessage($welcomeWindow,0x10,[IntPtr]::Zero,[IntPtr]::Zero)
        Assert-Case ($welcome.WaitForExit(4000) -and $welcome.ExitCode -eq 0) '新欢迎窗未正常退出'
        Close-App
        $state = Read-ProbeText "$script:profile\state.json" | ConvertFrom-Json -AsHashtable
        $projectTabs = $state.projects['project:d:/lightweight-editor'].tabs
        $welcomeTabs = $state.projects['welcome:'].tabs
        Assert-Case ($projectTabs.Count -eq 2 -and $welcomeTabs.Count -eq 1) '两个窗口先后写状态时覆盖了彼此的标签'
        Assert-Case ($welcomeTabs[0].path -eq $b -and $state.recent[0] -eq $project) '欢迎窗持久化越过了自己的工作区'
    }

    Run-Case 'tab-overflow' {
        param($dir)
        $files = @(1..7 | ForEach-Object {
            $name = 'tab-{0:d2}-overflow-verification-document.txt' -f $_
            $path = Join-Path $dir $name
            [IO.File]::WriteAllText($path,$name,$utf8)
            $path
        })
        Open-App $files[0]
        foreach ($file in $files[1..6]) { Forward-Open @($file) }
        $last = Split-Path -Leaf $files[-1]
        [void](Wait-Comparison {if ([CompareWindow]::EditorText((Editor)) -ceq $last) {$true}} '打开最后一个标签')
        $tab = Wait-Ui $last TabItem
        $left = Wait-Ui '向左滚动标签' Button
        Assert-Case ($tab.Current.BoundingRectangle.Right -le $left.Current.BoundingRectangle.Left) '溢出按钮遮住了活动标签'
        [void](Screen 'tab-overflow')
        $left.GetCurrentPattern([Windows.Automation.InvokePattern]::Pattern).Invoke()
        $right = Wait-Ui '向右滚动标签' Button
        $right.GetCurrentPattern([Windows.Automation.InvokePattern]::Pattern).Invoke()
        [void](Wait-Ui $last TabItem)
        Assert-Case ([CompareWindow]::EditorText((Editor)) -ceq $last) '滚动标签误切换了活动文档'
        Close-App
    }

    Run-Case 'startup-disk-index' {
        param($dir)
        # BOM 占 3 字节，让第 64 个换行的 CR 落在首块最后一字节，LF 在下一块。
        $file = Join-Path $dir 'indexed.txt'
        $prefix = ("x`n" * 63) + ('a' * (8192 - 3 - 126 - 1)) + "`r`n"
        $body = ("0123456789abcdef" * 4096) + "`r"
        [IO.File]::WriteAllText($file, $prefix + ($body * 161), $utf8Bom)
        Open-App $file
        $ed = Editor
        $end = $prefix.Length + 161 * $body.Length
        Assert-Case ((Sci $ed 2006) -eq $end -and (Sci $ed 2154) -eq 226 -and
            (Sci $ed 2167 64) -eq $prefix.Length -and (Sci $ed 2166 ($prefix.Length-1)) -eq 63 -and
            (Sci $ed 2167 192) -eq ($prefix.Length + 128 * $body.Length) -and
            (Sci $ed 2167 225) -eq $end) '启动索引的 BOM、跨块 CRLF、独立 CR 或末行偏移不符'
        # 预读时推迟的仓库查询必须自行完成，不能靠用户打开 Git 面板才启动。
        $branch = git -C $project branch --show-current
        if (!$branch) { $branch = git -C $project rev-parse --short=8 HEAD }
        [void](Wait-Ui $branch Button)
        Close-App
    }

    Run-Case 'long-line-viewport' {
        param($dir)
        # 第一个排版窗口边界落在四字节字符中；跳转、命中和编辑必须仍使用完整文档坐标。
        $file = Join-Path $dir 'single-line.txt'
        [IO.File]::WriteAllText($file, ('x' * 4095) + '🐦' + ('y' * (4MB)) + 'tail', $utf8)
        Open-App $file
        $ed = Editor
        $target = 16384
        [void](Sci $ed 2025 $target)
        $x = Sci $ed 2164 0 $target
        $y = Sci $ed 2165 0 $target
        Assert-Case ((Sci $ed 2418 4095) -eq 4099 -and (Sci $ed 2398) -gt 0 -and
            (Sci $ed 2023 $x ($y+2)) -eq $target -and (Sci $ed 2136 0) -eq (4MB+4103)) '超长单行字符边界、行末或横向定位错误'
        Char $ed 'Z'
        Assert-Case ((Sci $ed 2007 $target) -eq 90) '横向滚动后编辑位置错误'
        [void](Sci $ed 2176)
        Assert-Case ((Sci $ed 2007 $target) -eq 121 -and (Sci $ed 2006) -eq (4MB+4103)) '超长单行撤销未恢复正文'
        Close-App
    }

    Run-Case 'disk-search-104mib' {
        # 夹具放在系统临时目录，实际打开的工作区仍是当前项目。
        $temp = [IO.Directory]::CreateTempSubdirectory('KestrelDiskFind-')
        $file = Join-Path $temp.FullName 'large-find.txt'
        try {
            $line = ('ordinary text ' * 73) + [char]10
            $block = $utf8.GetBytes($line * 1024)
            $stream = [IO.File]::Create($file)
            try {
                while ($stream.Length -lt 104MB) {
                    $length = [Math]::Min([long]$block.Length, 104MB - $stream.Length)
                    $stream.Write($block, 0, [int]$length)
                }
                foreach ($marker in @(@(32, 'Needle'), @((16MB + 32), 'needle'), @((100MB + 32), 'needle'))) {
                    $stream.Position = $marker[0]
                    $bytes = $utf8.GetBytes($marker[1])
                    $stream.Write($bytes, 0, $bytes.Length)
                }
            } finally {
                $stream.Dispose()
            }
            Open-App $file
            Invoke-Ui '只读打开'
            $ed = Editor
            Assert-Case ((Sci $ed 2006) -eq 104MB -and (Sci $ed 2140) -eq 1 -and ((Sci $ed 2379) -band 1)) '未装入 104 MiB 只读磁盘文档'
            Invoke-CommandFromPalette '文件内查找'
            Set-UiText '查找内容' 'needle'
            [void](Wait-Ui '共 3 个' Text)
            Invoke-Ui '区分大小写'
            [void](Wait-Ui '共 2 个' Text)
            Close-App
        } finally {
            [IO.File]::Delete($file)
            $temp.Delete()
        }
    } -UpgradeOnly

    Run-Case 'floating-find' {
        param($dir)
        $file = Join-Path $dir 'find.txt'
        $original = "alpha 正文`nalpha 末尾`n"
        [IO.File]::WriteAllText($file,$original,$utf8)
        # 在隔离桌面用单键走原生快捷键路由，不模拟全局 Ctrl 或占用剪贴板。
        [IO.File]::WriteAllText("$script:profile/settings.json",'{"keybindings":{"editor.goToDefinition":"","editor.find":"F12"}}',$utf8)
        Open-App $file
        $ed = Editor
        function Press-Find {
            [void][CompareWindow]::PostMessage($ed,0x100,[IntPtr]123,[IntPtr]0x00580001)
            [void][CompareWindow]::PostMessage($ed,0x101,[IntPtr]123,[IntPtr]0xc0580001)
        }
        function Wait-Query([string]$Expected) {
            [void](Wait-Comparison {
                $q = Find-Ui '查找内容' Edit
                if ($q -and [CompareWindow]::Focused($script:window) -eq $script:window -and
                    $q.GetCurrentPattern([Windows.Automation.ValuePattern]::Pattern).Current.Value -ceq $Expected) { $true }
            } "查找框获得输入焦点，内容为「$Expected」")
        }
        Click-Control $ed 150 12
        [void](Sci $ed 2160 12 6)
        Press-Find
        Wait-Query '正文'
        [void](Screen 'find-selection')
        # 回到正文后再次查找；无选区沿用查找词，输入直接覆盖而不改正文。
        Click-Control $ed 150 12
        [void](Sci $ed 2160 0 0)
        Press-Find
        Wait-Query '正文'
        $focus = [CompareWindow]::Focused($script:window)
        [void][CompareWindow]::PostMessage($focus,0x100,[IntPtr]88,[IntPtr]0x002d0001)
        Wait-Query 'x'
        [void][CompareWindow]::PostMessage($focus,0x101,[IntPtr]88,[IntPtr]0xc02d0001)
        Assert-Case ([CompareWindow]::EditorText($ed) -ceq $original) '查找输入误改了正文'
        Invoke-Ui '关闭查找'
        [void](Wait-Comparison { [CompareWindow]::Focused($script:window) -eq $ed } '关闭查找后焦点回到正文')
        $before = Client-Origin $ed
        $size = Get-ComparisonGeometry $ed
        Invoke-CommandFromPalette '文件内替换'
        [void](Wait-Ui '替换内容' Edit)
        $after = Client-Origin $ed
        $actual = Get-ComparisonGeometry $ed
        Assert-Case (($after.Y -eq $before.Y -and $after.X -eq $before.X) -and $actual.height -eq $size.height) '查找浮层挤动了正文'
        Set-UiText '查找内容' 'alpha'
        Set-UiText '替换内容' 'beta'
        [void](Wait-Ui '共 2 个' Text)
        [void](Screen 'find-replace-floating')
        Invoke-Ui '全部替换'
        $wanted = $original.Replace('alpha','beta')
        [void](Wait-Comparison { if ([CompareWindow]::EditorText($ed) -ceq $wanted) {$true} } '实际替换两处')
        Invoke-Ui '关闭查找'
        [void](Wait-Comparison { if (!(Find-Ui '查找内容' Edit)) {$true} } '关闭查找浮层')
        Invoke-CommandFromPalette '保存'
        [void](Wait-Comparison { if ((Read-ProbeText $file) -ceq $wanted -and (Sci $ed 2159) -eq 0) {$true} } '命令面板保存编辑结果')
        Close-App
    }

    Run-Case 'rename-and-reload' {
        param($dir)
        $folder = [IO.Directory]::CreateDirectory((Join-Path $dir 'before')).FullName
        $file = Join-Path $folder 'before.txt'
        $original = ((1..180 | ForEach-Object {"line-$_"}) -join "`n") + "`n"
        [IO.File]::WriteAllText($file,$original,$utf8)
        Open-App $file
        $ed = Editor
        $signal = Join-Path $folder 'watch-ready.txt'
        [IO.File]::WriteAllText($signal,'ready',$utf8)
        [void](Wait-Ui 'watch-ready.txt' Button)
        Char $ed 'x'
        $wanted = 'x'+$original
        Assert-Case ((Sci $ed 2159) -ne 0) '未生成未保存编辑'
        $originalBackup = Wait-Comparison {
            foreach ($entry in Get-ChildItem "$script:profile\backup\*.json" -ErrorAction SilentlyContinue) {
                $data = Read-ProbeText $entry.FullName | ConvertFrom-Json
                if ($data.path -and [IO.Path]::GetFullPath($data.path) -eq $file -and $data.text -ceq $wanted) {
                    $entry.FullName
                }
            }
        } '改名前已写入未保存恢复副本'
        $renamed = Join-Path $folder 'after.txt'
        [IO.File]::Move($file,$renamed)
        [void](Wait-Ui 'after.txt' TabItem)
        $nextFolder = Join-Path $dir 'after'
        [IO.Directory]::Move($folder,$nextFolder)
        $target = Join-Path $nextFolder 'after.txt'
        [void](Wait-Comparison {
            $s = Read-ProbeText (Join-Path $script:profile 'state.json')
            if ($s) {
                $paths = ($s | ConvertFrom-Json).projects.PSObject.Properties.Value.tabs.path
                if (($paths | ForEach-Object {[IO.Path]::GetFullPath($_)}) -contains $target) {$true}
            }
        } '目录改名后的新路径持久化')
        [void](Wait-Comparison {
            foreach ($entry in Get-ChildItem "$script:profile\backup\*.json" -ErrorAction SilentlyContinue) {
                $data = Read-ProbeText $entry.FullName | ConvertFrom-Json
                if ($data.path -and [IO.Path]::GetFullPath($data.path) -eq $target -and $data.text -ceq $wanted -and !(Test-Path -LiteralPath $originalBackup)) {$true}
            }
        } '恢复副本按新路径写入并移除旧副本')
        Assert-Case ((Editor) -eq $ed -and ([CompareWindow]::EditorText($ed) -ceq $wanted) -and (Sci $ed 2159) -ne 0) '改名后丢失了标签、正文或未保存状态'
        Invoke-CommandFromPalette '保存'
        [void](Wait-Comparison { if ((Read-ProbeText $target) -ceq $wanted) {$true} } '保存写入新路径')
        Assert-Case (!(Test-Path -LiteralPath $file) -and !(Test-Path -LiteralPath $renamed)) '保存错误地重新创建了旧路径'
        # 用系统原子替换，并保留一个备份文件，验证标签不会错误跟到备份。
        $temp = Join-Path $nextFolder 'replace.txt'
        $backup = Join-Path $nextFolder 'replace.bak'
        $next = $wanted.Replace('line-150','changed-150')
        [void](Sci $ed 2160 160 160)
        [void](Sci $ed 2613 20)
        [IO.File]::WriteAllText($temp,$next,$utf8)
        [IO.File]::Replace($temp,$target,$backup)
        [void](Wait-Comparison { if ([CompareWindow]::EditorText($ed) -ceq $next -and (Sci $ed 2152) -eq 20) {$true} } '原子替换保持活动标签并恢复视口')
        Assert-Case ((Sci $ed 2008) -eq 160 -and ((Editor) -eq $ed) -and (Find-Ui 'after.txt' TabItem)) '重载改变了标签路径、插入点或编辑控件'
        [IO.File]::Delete($target)
        [void](Wait-Ui 'after.txt · 已删除' TabItem)
        [IO.File]::WriteAllText($target,$original,$utf8)
        [void](Wait-Ui 'after.txt' TabItem)
        [void](Wait-Comparison { if ([CompareWindow]::EditorText($ed) -ceq $original) {$true} } '重建文件后恢复活动标签')
        Close-App
    }

    Run-Case 'reload-size-policy' {
        param($dir)
        $file = Join-Path $dir 'policy.cpp'
        $staged = Join-Path $dir 'next.txt'
        $oldDisk = Join-Path $dir 'previous.bak'
        $original = "int first() { return 1; }`n"
        $small = "int second() { return 2; }`n"
        [IO.File]::WriteAllText($file,$original,$utf8)
        [IO.File]::WriteAllText("$script:profile\settings.json",'{"files.largeFileMB":11,"editor.tabSize":7,"editor.insertSpaces":false}',$utf8)
        Open-App $file
        $ed = Editor
        Assert-Case ((Sci $ed 4002) -eq 3) '初次打开没有 C++ 词法器'
        [IO.File]::WriteAllText((Join-Path $dir 'watch-ready.txt'),'ready',$utf8)
        [void](Wait-Ui 'watch-ready.txt' Button)

        # 同目录原子改盘，避免文件监听读到尚未完整写入的夹具。
        $line = '// '+('x' * 1020)+"`n"
        $large = $line * 10241
        [IO.File]::WriteAllText($staged,$large,$utf8)
        [IO.File]::Replace($staged,$file,$oldDisk)
        [void](Wait-Comparison {if ((Sci $ed 2006) -eq (10MB+1024)) {$true}} '接受超过 10 MiB 但低于确认阈值的磁盘版本')
        [void](Wait-Comparison {
            if ((Sci $ed 2121) -eq 7 -and (Sci $ed 2123) -eq 7 -and (Sci $ed 2125) -eq 1) {$true}
        } '换为磁盘文档后仍应用项目缩进设置')
        $lexer = Sci $ed 4002
        Assert-Case ($lexer -eq 0 -and (Sci $ed 2140) -eq 0) "超过 10 MiB 应为可编辑纯文本，实际词法器：$lexer"
        Assert-Case (((Sci $ed 2379) -band 1) -eq 1) '可编辑大文件仍分配逐字节样式'
        [void](Sci $ed 2160 0 0)
        Char $ed 'z'
        Assert-Case ((Sci $ed 2159) -ne 0) '无样式大文件不能编辑'
        [void](Sci $ed 2176)
        Assert-Case ((Sci $ed 2006) -eq (10MB+1024) -and (Sci $ed 2159) -eq 0) '大文件撤销未恢复原文及保存点'
        # 在编码块边界附近插入非 BMP 字符，验证磁盘文档按 UTF-8 边界分块并流式保存。
        $insertAt = 262143
        [void](Sci $ed 2160 $insertAt $insertAt)
        Char $ed '😀'
        $largeSaved = $large.Insert($insertAt,'😀')
        $largeSavedBytes = $utf8.GetByteCount($largeSaved)
        Invoke-CommandFromPalette '保存'
        [void](Wait-Comparison {
            if ((Read-ProbeText $file) -ceq $largeSaved -and (Sci $ed 2006) -eq $largeSavedBytes -and (Sci $ed 2159) -eq 0) {$true}
        } '大文件分块保存保留非 BMP UTF-8 字节')
        # 经正常字符入口把大文件改小，保存后恢复语言而不丢撤销历史。
        [void](Sci $ed 2013)
        Char $ed 'a'
        Invoke-CommandFromPalette '保存'
        [void](Wait-Comparison {if ((Read-ProbeText $file) -ceq 'a' -and (Sci $ed 4002) -eq 3 -and
            ((Sci $ed 2379) -band 1) -eq 0 -and (Sci $ed 2159) -eq 0) {$true}} '缩小保存后恢复语言和样式')
        [void](Sci $ed 2176)
        Assert-Case ((Sci $ed 2006) -eq $largeSavedBytes -and (Sci $ed 2159) -ne 0) '恢复着色丢失大文件撤销历史'
        [void](Sci $ed 2011)
        Assert-Case ((Sci $ed 2006) -eq 1 -and (Sci $ed 2159) -eq 0) '重做不能回到保存点'

        [IO.File]::WriteAllText($staged,$small,$utf8)
        [IO.File]::Replace($staged,$file,$oldDisk)
        [void](Wait-Comparison {
            if ([CompareWindow]::EditorText($ed) -ceq $small -and (Sci $ed 4002) -eq 3) {$true}
        } '缩小到 10 MiB 以下后恢复 C++ 词法器')
        Assert-Case (((Sci $ed 2379) -band 1) -eq 0) '重载小文件没有恢复样式缓冲'

        [IO.File]::WriteAllText($staged,($line * 11265),$utf8)
        [IO.File]::Replace($staged,$file,$oldDisk)
        [void](Wait-Ui '以只读方式打开大文件？' Text)
        Assert-Case ((Sci $ed 2006) -eq $small.Length -and (Sci $ed 2140) -eq 0) '确认前已替换现有正文或切换只读'
        Invoke-Ui '取消'
        Assert-Case ((Editor) -eq $ed -and [CompareWindow]::EditorText($ed) -ceq $small) '取消改变了文档或标签'
        Invoke-Ui '重新加载'
        Invoke-Ui '只读打开'
        [void](Wait-Comparison {
            if ((Sci $ed 2006) -eq (11MB+1024) -and (Sci $ed 2140) -eq 1 -and
                (Sci $ed 4002) -eq 0 -and ((Sci $ed 2379) -band 1)) {$true}
        } '在原标签装入只读文档，不分配语法样式')
        Char $ed 'x'
        Assert-Case ((Sci $ed 2006) -eq (11MB+1024) -and (Sci $ed 2159) -eq 0) '大文件只读模式仍能写入字符'

        [IO.File]::WriteAllText($staged,$original,$utf8)
        [IO.File]::Replace($staged,$file,$oldDisk)
        [void](Wait-Comparison {
            if ([CompareWindow]::EditorText($ed) -ceq $original -and (Sci $ed 2140) -eq 1 -and
                (Sci $ed 4002) -eq 0) {$true}
        } '已确认只读标签缩小后仍保留打开模式')
        [void](Wait-Ui 'policy.cpp · 只读' TabItem)
        Assert-Case ((Editor) -eq $ed) '跨阈值读盘更换了编辑控件'
        Close-App
    }

    Run-Case 'editor' {
        param($dir)
        $file = Join-Path $dir 'mixed.txt'
        $original = "alpha 中文😀" + [char]13 + [char]10 + "line-2" + [char]10 + "line-3" + [char]13 + 'tail'
        [IO.File]::WriteAllText($file,$original,$utf8Bom)
        Open-App $file
        $ed = Editor
        Assert-Case ([CompareWindow]::EditorText($ed) -ceq $original) '加载时改变了 Unicode/混合换行'
        Invoke-CommandFromPalette '文件内替换'
        Set-UiText '查找内容' 'alpha'
        Set-UiText '替换内容' 'beta'
        Invoke-Ui '全部替换'
        [void](Wait-Comparison {
            if ([CompareWindow]::EditorText([CompareWindow]::Child($script:window,'Scintilla')) -ceq $original.Replace('alpha','beta')) {$true}
        } '替换只改变命中内容')
        Screen 'editor-find-replace'
        Invoke-Ui '关闭查找'
        # SCI_UNDO 调用与编辑器撤销使用同一命令；不声称验证了实体键盘。
        [void](Sci $ed 2176)
        [void](Wait-Comparison {if ([CompareWindow]::EditorText($ed) -ceq $original){$true}} '撤销恢复原文')
        [void](Sci $ed 2160 0 0)
        Char $ed '已'
        $expected='已'+$original
        Invoke-CommandFromPalette '保存'
        [void](Wait-Comparison {
            $bytes=Read-ProbeFile $file
            $wanted=$utf8Bom.GetPreamble()+$utf8.GetBytes($expected)
            if ($null -ne $bytes -and [Convert]::ToBase64String($bytes) -ceq [Convert]::ToBase64String($wanted)) {$true}
        } '保存字节与 BOM、Unicode、CRLF/LF/CR 一致')
        Assert-Case ((Sci $ed 2159) -eq 0) '保存后仍为 dirty'
        Invoke-CommandFromPalette '轮换主题'
        [void](Wait-Comparison {
            $state = Read-ProbeText "$script:profile\state.json" | ConvertFrom-Json
            if ($state.theme -and $state.theme -ne 'shadcn-zinc') {$true}
        } '轮换主题')
        [void](Sci $ed 2160 0 0)
        Char $ed 'x😀'
        $expected='x😀'+$expected
        Invoke-CommandFromPalette '保存'
        [void](Wait-Comparison {
            $bytes=Read-ProbeFile $file
            $wanted=$utf8Bom.GetPreamble()+$utf8.GetBytes($expected)
            if ($null -ne $bytes -and [Convert]::ToBase64String($bytes) -ceq [Convert]::ToBase64String($wanted)) {$true}
        } '非 BMP 文本可保存')
        Close-App
    }

    Run-Case 'external-and-recovery' {
        param($dir)
        $file = Join-Path $dir 'recovery.txt'
        $original = (1..180 | ForEach-Object {"line-$_"}) -join [char]10
        [IO.File]::WriteAllText($file,$original,$utf8)
        Open-App $file
        $ed = Editor
        # 持有不允许删除/替换的读句柄触发真实保存失败。
        Char $ed 'x'
        $lock = [IO.File]::Open($file,'Open','Read','Read')
        try {
            Invoke-CommandFromPalette '保存'
            [void](Wait-Comparison {
                $n=$script:root.FindAll($descendants,[Windows.Automation.Condition]::TrueCondition)
                if ($n | Where-Object {$_.Current.Name -match '写入 .+recovery\.txt 失败.*(ReplaceFileW|os error 32|os error 5)'}) {$true}
            } '保存失败反馈')
            Assert-Case ((Sci $ed 2159) -ne 0 -and (Read-ProbeText $file) -ceq $original) '保存失败破坏磁盘或清除了修改'
        } finally {$lock.Dispose()}
        Invoke-CommandFromPalette '关闭标签'
        [void](Wait-Ui '保存修改？' Text)
        Invoke-Ui '取消'
        [void](Editor)
        Assert-Case ([CompareWindow]::EditorText($ed) -ceq ('x'+$original)) '取消关闭丢失未保存文本'
        $existingCopy = Wait-Comparison {
            Get-ChildItem "$script:profile\backup\*.json" -ErrorAction SilentlyContinue |
                Where-Object { (Read-ProbeText $_.FullName | ConvertFrom-Json).text -ceq ('x'+$original) } |
                Select-Object -First 1 -ExpandProperty FullName
        } '已保存未提交编辑的恢复副本'
        [IO.File]::WriteAllBytes($file,[byte[]](97,0,98))
        [void](Wait-Ui '磁盘上的文件已改变' Text)
        Invoke-Ui '重新加载'
        [void](Wait-Ui '保存修改？' Text)
        Invoke-Ui '不保存'
        [void](Wait-Ui "二进制文件不按文本打开：$file" Text)
        Assert-Case ((Read-ProbeText $existingCopy | ConvertFrom-Json).text -ceq ('x'+$original) -and
            [CompareWindow]::EditorText($ed) -ceq ('x'+$original) -and (Sci $ed 2159) -ne 0) '重新加载失败移除了恢复副本或改变了未保存正文'
        # 文件被删除后重新加载同样是读取失败；不能把它当成关闭并丢弃。
        [IO.File]::Delete($file)
        [void](Wait-Ui 'recovery.txt · 已删除' TabItem)
        Invoke-Ui '重新加载'
        [void](Wait-Ui '保存修改？' Text)
        Invoke-Ui '不保存'
        $readError = '^读取 .+[/\\]recovery\.txt 失败: .+\(os error 2\)$'
        try {
            [void](Wait-Comparison {
                $nodes = $script:root.FindAll($descendants,[Windows.Automation.Condition]::TrueCondition)
                if ($nodes | Where-Object {$_.Current.Name -match $readError}) {$true}
            } '显示重新加载已删除文件的读取错误')
        } catch {
            $messages = $script:root.FindAll($descendants,[Windows.Automation.Condition]::TrueCondition) |
                ForEach-Object {$_.Current.Name} | Where-Object {$_ -like '读取*'}
            throw "$($_.Exception.Message)；实际状态：$($messages -join '；')"
        }
        Assert-Case ((Find-Ui 'recovery.txt · 已删除' TabItem) -and
            (Read-ProbeText $existingCopy | ConvertFrom-Json).text -ceq ('x'+$original) -and
            [CompareWindow]::EditorText($ed) -ceq ('x'+$original) -and (Sci $ed 2159) -ne 0) '重载已删除文件时丢失了标签、正文或恢复副本'
        $new = "磁盘新版本" + [char]10 + $original
        [IO.File]::WriteAllText($file,$new,$utf8)
        [void](Wait-Ui '磁盘上的文件已改变' Text)
        Invoke-CommandFromPalette '保存'
        [void](Wait-Ui '磁盘版本已改变：请选择重新加载或保留自己的内容' Text)
        Assert-Case ((Read-ProbeText $file) -ceq $new) '外部改动被静默覆盖'
        Invoke-Ui '保留我的版本'
        $null = Wait-Comparison {
            if (!(Find-Ui '磁盘上的文件已改变' Text)) {$true}
        } '清除已处理的外改提示'
        Invoke-CommandFromPalette '保存'
        [void](Wait-Comparison {if ((Read-ProbeText $file) -ceq ('x'+$original)) {$true}} '确认后保存自己的版本')
        [void](Sci $ed 2613 80)
        [void](Sci $ed 2160 60 60)
        Char $ed '恢'
        $expected = [CompareWindow]::EditorText($ed)
        $first = Sci $ed 2152
        [void](Wait-Comparison {
            $backup=Get-ChildItem "$script:profile\backup\*.json" -ErrorAction SilentlyContinue | Select-Object -First 1
            if ($backup) {
                $data=Read-ProbeText $backup.FullName | ConvertFrom-Json
                if ($data.text -ceq $expected -and $data.first_line -eq $first) {$true}
            }
        } '恢复副本已保存正文与首个可见行')
        $script:process.Kill()
        [void]$script:process.WaitForExit(4000)
        Open-App
        $ed = Editor
        Assert-Case ([CompareWindow]::EditorText($ed) -ceq $expected -and (Sci $ed 2159) -ne 0) '重启没有恢复为未保存文档'
        Assert-Case ((Sci $ed 2152) -eq $first) "恢复滚动位置改变：应为 $first，实际 $(Sci $ed 2152)"
        Invoke-CommandFromPalette '保存'
        [void](Wait-Comparison {if ((Read-ProbeText $file) -ceq $expected) {$true}} '恢复副本能正常保存')
        Char $ed '丢'
        $lastCopy = Wait-Comparison {
            if (Test-Path -LiteralPath $existingCopy) {$existingCopy}
        } '退出验证前已产生单独的未保存快照'
        [IO.File]::Delete($file)
        [void](Wait-Ui 'recovery.txt · 已删除' TabItem)
        [void][CompareWindow]::PostMessage($script:window,0x10,[IntPtr]::Zero,[IntPtr]::Zero)
        [void](Wait-Ui '未保存的修改' Text)
        Invoke-Ui '不保存'
        Assert-Case ($script:process.WaitForExit(4000) -and $script:process.ExitCode -eq 0 -and
            !(Test-Path -LiteralPath $lastCopy)) '明确选择放弃后不能正常退出或仍有旧恢复副本'
    }

    Run-Case 'settings-and-theme' {
        param($dir)
        $doc = Join-Path $dir 'settings-review.txt'
        [IO.File]::WriteAllText($doc,"实际设置页验证$([char]10)",$utf8)
        Open-App $doc
        $ed = Editor
        $baselineHeight = Sci $ed 2279
        Invoke-CommandFromPalette '打开设置'
        [void](Wait-Ui '在 JSON 中编辑' Button)
        foreach ($size in 15..17) {
            Invoke-Ui '增加字号'
            [void](Wait-Comparison {
                if ((Read-ProbeText "$script:profile\settings.json") -match ('"editor.fontSize"\s*:\s*'+$size+'\b')) {$true}
            } "设置通过步进箭头原子写回 $size px")
        }
        Invoke-Ui '关闭设置'
        [void](Wait-Comparison {
            if ([CompareWindow]::Child($script:window,'Scintilla') -eq $ed -and (Sci $ed 2279) -gt $baselineHeight) {$true}
        } '编辑区立即应用字号')
        Invoke-CommandFromPalette '打开设置'
        Invoke-Ui '恢复默认：字号'
        [void](Wait-Comparison {if ((Read-ProbeText "$script:profile\settings.json") -notmatch '"editor.fontSize"') {$true}} '复位移除 JSONC 单键')
        Screen 'settings'
        Invoke-Ui '关闭设置'
        [void](Wait-Comparison {if ((Sci $ed 2279) -eq $baselineHeight) {$true}} '复位恢复编辑器的行高')
        Invoke-Ui '切换亮色 / 深色'
        [void](Wait-Comparison {
            $saved=Get-Content "$script:profile\state.json" -Raw -ErrorAction SilentlyContinue | ConvertFrom-Json
            if ($saved.theme -and $saved.theme -ne 'shadcn-zinc') {$true}
        } '主题状态已写回')
        $selected = Read-ProbeText "$script:profile\state.json" | ConvertFrom-Json
        Assert-Case ($selected.theme -eq 'shadcn-paper') '首次切换亮色没有使用 Qt 默认的 Flexoki Light'
        Invoke-Ui 'Flexoki Light'
        [void](Wait-Ui '亮色主题 · LIGHT' Text)
        [void](Wait-Ui '深色主题 · DARK' Text)
        [void](Wait-Ui '导入 VS Code .json 主题' Button)
        [void](Wait-Ui 'Alt T' Button)
        Assert-Case (!(Find-Ui '上一页' Button) -and !(Find-Ui '下一页' Button)) '出现了 Qt 没有的翻页控件'
        Screen 'theme-menu'
        Invoke-Ui 'GitHub Light Default'
        [void](Wait-Comparison {
            if ((Read-ProbeText "$script:profile\state.json" | ConvertFrom-Json).theme -eq 'github-light') {$true}
        } '色样选项立即应用并持久化')
        Open-PaletteQuery 'Catppuccin Mocha'
        [void](Wait-Ui 'Catppuccin Mocha' Button)
        Screen 'command-theme'
        Invoke-Ui 'Catppuccin Mocha'
        [void](Wait-Comparison {
            if ((Read-ProbeText "$script:profile\state.json" | ConvertFrom-Json).theme -eq 'catppuccin-mocha') {$true}
        } '命令面板执行主题匹配结果')
        Invoke-Ui '切换亮色 / 深色'
        [void](Wait-Comparison {
            if ((Read-ProbeText "$script:profile\state.json" | ConvertFrom-Json).theme -eq 'github-light') {$true}
        } '明暗切换恢复上次使用的亮色，而非重置默认主题')
        Close-App
    }

    Run-Case 'git-branches' {
        # 真实项目只读浏览，所有切换和抓取写入留给临时仓库的门面测试。
        Open-App
        $branch = git -C $project branch --show-current
        $remote = git -C $project for-each-ref '--format=%(if)%(symref)%(then)%(else)%(refname:lstrip=2)%(end)' refs/remotes | Where-Object { $_ } | Select-Object -First 1
        if ($branch) {
            Invoke-Ui $branch
            [void](Wait-Ui "当前 · $branch" Button)
            [void](Wait-Ui '当前分支' Text)
            Invoke-Ui '关闭'
        }
        Invoke-CommandFromPalette '切换分支…'
        [void](Wait-Ui '抓取远程分支' Button)
        if ($branch) { [void](Wait-Ui "当前 · $branch" Button) }
        if ($remote) { [void](Wait-Ui "远程 · $remote" Button) }
        Screen 'git-branches'
        Set-UiText '搜索分支名称' '无法匹配:分支'
        [void](Wait-Ui '没有匹配的分支' Text)
        if ($remote) {
            Set-UiText '搜索分支名称' $remote.ToUpperInvariant()
            [void](Wait-Ui "远程 · $remote" Button)
        }
        Invoke-Ui '关闭'
        Invoke-Ui 'Git'
        Invoke-Ui '切换分支…'
        [void](Wait-Ui '搜索分支名称' Edit)
        Invoke-Ui '关闭'
        [void](Wait-Ui '提交' Button)
        Close-App
    }

    Run-Case 'search-git-lsp-missing' {
        Open-App $source
        [void](Editor)
        [void](Wait-Ui '缺少 C/C++ 语言服务（clangd）' Text)
        Screen 'lsp-missing'
        Invoke-Ui '不再提示'
        [void](Wait-Comparison {
            $saved=Get-Content "$script:profile\state.json" -Raw -ErrorAction SilentlyContinue | ConvertFrom-Json
            if ($saved.lsp_dismissed -contains 'c' -and $saved.lsp_dismissed -contains 'cpp') {$true}
        } 'C/C++ 共用服务“不再提示”按组保存')
        Invoke-Ui 'Git'
        [void](Wait-Ui '提交' Button)
        Screen 'git'
        Invoke-Ui '搜索'
        $query = 'const int startupScale = kestrel::Settings::startupUiScale(&scaleError);'
        Set-UiText '项目搜索内容' $query
        $fileText = [IO.File]::ReadAllText($source)
        $offset = $fileText.IndexOf($query,[StringComparison]::Ordinal)
        Assert-Case ($offset -ge 0) '真实项目中的对照搜索文本已变更'
        $line = 1 + $fileText.Substring(0,$offset).Split([char]10).Length - 1
        Invoke-Ui "app/main.cpp:$line · $query"
        $ed=Editor
        $length = $utf8.GetByteCount($query)
        $start = $utf8.GetByteCount($fileText.Substring(0,$offset))
        [void](Wait-Comparison {if ((Sci $ed 2143) -eq $start -and (Sci $ed 2145) -eq $start+$length) {$true}} '搜索结果跳转并按 UTF-8 选择')
        Screen 'search'
        Close-App
    }

    Run-Case 'task-and-pty' {
        param($dir)
        $scriptFile = Join-Path $dir 'compare_task.py'
        $started = Join-Path $dir 'started.txt'
        $finished = Join-Path $dir 'finished.txt'
        $py = @'
from os import getpid
from pathlib import Path
from time import sleep
print("KESTREL_TASK_STDOUT", flush=True)
Path(__file__).with_name("started.txt").write_text(str(getpid()), encoding="utf-8")
sleep(40)
Path(__file__).with_name("finished.txt").write_text("not stopped", encoding="utf-8")
'@
        [IO.File]::WriteAllText($scriptFile,$py,$utf8)
        Open-App $scriptFile
        $ed = Editor
        Char $ed ("# 保存后才执行" + [char]10)
        Invoke-CommandFromPalette '运行任务…'
        [void](Wait-Ui 'Python：运行当前文件' Button)
        Screen 'tasks'
        Invoke-Ui 'Python：运行当前文件'
        $childId = Wait-Comparison {
            $number = Read-ProbeText $started
            if ($number -match '^\d+$') { [int]$number }
        } '真实 Python 任务执行'
        $child = [Diagnostics.Process]::GetProcessById($childId)
        Assert-Case ((Read-ProbeText $scriptFile) -ceq ("# 保存后才执行" + [char]10 + $py)) '任务未保存自己的脏文档'
        [void](Wait-Ui '停止任务' Button)
        Screen 'terminal-task'
        Invoke-Ui '停止任务'
        [void](Wait-Ui 'Python：运行当前文件 · 已停止' Button)
        Assert-Case ($child.WaitForExit(2500)) '回报已停止但实际子进程仍在运行'
        Assert-Case (!(Test-Path -LiteralPath $finished)) '停止后任务仍运行到完成'
        Close-App
    }

    Run-Case 'lsp-definition-picker' {
        param($dir)
        $file = Join-Path $dir 'definition.go'
        $one = Join-Path $dir 'first.go'
        $two = Join-Path $dir '第二个.go'
        $text = "package main`n// 😀 identifier`n"
        [IO.File]::WriteAllText($file,$text,$utf8)
        [IO.File]::WriteAllText($one,"package main`n// first`n",$utf8)
        [IO.File]::WriteAllText($two,$text,$utf8)
        [IO.File]::WriteAllText((Join-Path $dir 'go.mod'),"module example.com/kestrel-definition-check`n`ngo 1.22`n",$utf8)
        $python = (Get-Command python.exe -ErrorAction Stop).Source
        $server = Join-Path $repo 'tests/rust_ui_definition_server.py'
        $json = @{lsp=@{go=@{command=@($python,'-S','-B',$server,$one,$two)}}} | ConvertTo-Json -Depth 5
        [IO.File]::WriteAllText("$script:profile\settings.json",$json,$utf8)
        Open-App $file
        [void](Editor)
        [void](Wait-Ui 'LSP(Go) 已就绪' Button)
        Invoke-CommandFromPalette '跳转到定义'
        [void](Wait-Ui '选择定义' Edit)
        $prefix = [IO.Path]::GetRelativePath($project,$dir).Replace('\','/')
        [void](Wait-Ui "$prefix/first.go:2" Button)
        [void](Wait-Ui "$prefix/第二个.go:2" Button)
        [void](Screen 'lsp-definition-picker')
        Set-UiText '选择定义' '第二个'
        [void](Wait-Comparison {if (!(Find-Ui "$prefix/first.go:2" Button)) {$true}} '过滤掉另一个定义')
        Invoke-Ui "$prefix/第二个.go:2"
        [void](Wait-Comparison {
            $ed = [CompareWindow]::Child($script:window,'Scintilla')
            if ($ed -ne [IntPtr]::Zero -and (Find-Ui '第二个.go' TabItem) -and
                [CompareWindow]::EditorText($ed) -ceq $text -and (Sci $ed 2008) -eq $utf8.GetByteCount("package main`n// 😀 ")) {$true}
        } '打开选中的文件，并按 UTF-16 选区定位到非 BMP 字符后的标识符')
        Invoke-CommandFromPalette '跳转到实现'
        [void](Wait-Comparison {
            $ed = [CompareWindow]::Child($script:window,'Scintilla')
            if ($ed -ne [IntPtr]::Zero -and (Find-Ui 'first.go' TabItem) -and
                [CompareWindow]::EditorText($ed) -ceq "package main`n// first`n" -and
                (Sci $ed 2008) -eq $utf8.GetByteCount("package main`n// ")) {$true}
        } '实现请求到达独立的目标位置')
        Close-App
    }

    Run-Case 'gopls' {
        param($dir)
        $gopls = (Get-Command gopls.exe -ErrorAction Stop).Source
        $file = Join-Path $dir 'main.go'
        [IO.File]::WriteAllText((Join-Path $dir 'go.mod'),"module example.com/kestrel-ui-check"+[char]10+[char]10+"go 1.22"+[char]10,$utf8)
        $goSource = 'package main'+[char]10+'func main(){ /* 😀中文 */ answer()}'+[char]10+("// 占位行`n"*80)+'func answer( ){ }'+[char]10
        [IO.File]::WriteAllText($file,$goSource,$utf8)
        $json = @{'editor.formatOnSave'=$true;lsp=@{go=@{command=@($gopls,'-rpc.trace','-logfile',"$script:profile\gopls.log")}}} | ConvertTo-Json -Depth 5
        [IO.File]::WriteAllText("$script:profile\settings.json",$json,$utf8)
        Open-App $file
        $ed = Editor
        [void](Wait-Ui 'LSP(Go) 已就绪' Button)
        Invoke-CommandFromPalette '格式化文档'
        [void](Wait-Comparison {
            if ([CompareWindow]::EditorText($ed) -match 'func answer\(\) \{\s*\}' -and (Sci $ed 2159) -ne 0) {$true}
        } '真实 gopls 格式化回写')
        $text = [CompareWindow]::EditorText($ed)
        $pos = $utf8.GetByteCount($text.Substring(0,$text.IndexOf('answer',[StringComparison]::Ordinal)))
        $target = $utf8.GetByteCount($text.Substring(0,$text.LastIndexOf('answer',[StringComparison]::Ordinal)))
        [void](Sci $ed 2613 0)
        Invoke-DefinitionClick $ed ($pos+2)
        [void](Wait-Comparison {
            $y = Sci $ed 2165 0 $target
            if ((Sci $ed 2008) -eq $target -and $y -ge 0 -and $y+(Sci $ed 2279) -le (Get-ComparisonGeometry $ed).height) {$true}
        } '真实 gopls Ctrl 单击跳转到定义')
        # 等配置实际重应用，确认重算行距没有把刚跳到的文末目标推到视口外。
        $changed = $json | ConvertFrom-Json -AsHashtable
        $changed['editor.tabSize'] = 7
        [IO.File]::WriteAllText("$script:profile\settings.json",($changed | ConvertTo-Json -Depth 6),$utf8)
        [void](Wait-Comparison {if ((Sci $ed 2121) -eq 7) {$true}} '语言服务场景应用新缩进设置')
        $y = Sci $ed 2165 0 $target
        Assert-Case ($y -ge 0 -and $y+(Sci $ed 2279) -le (Get-ComparisonGeometry $ed).height) '刷新样式后定义离开视口'
        Invoke-CommandFromPalette '返回上一位置'
        [void](Wait-Comparison {if ((Sci $ed 2008) -eq $pos+2) {$true}} '返回中文和非 BMP 字符后的点击点')
        Invoke-CommandFromPalette '前进到下一位置'
        [void](Wait-Comparison {if ((Sci $ed 2008) -eq $target) {$true}} '前进到定义')
        Screen 'gopls'
        $end = $utf8.GetByteCount($text)-1
        [void](Sci $ed 2160 $end $end)
        Char $ed '  '
        Assert-Case ([CompareWindow]::EditorText($ed) -cne $text) '未制造未格式化改动'
        Invoke-CommandFromPalette '保存'
        [void](Wait-Comparison {if ((Read-ProbeText $file) -ceq $text -and (Sci $ed 2159) -eq 0) {$true}} '保存前实际格式化并保存相同字节')

        # 真实诊断的行尾位置应与 Qt 一致，且不把编辑器正文改成提示文本。
        $missing = 'kestrelDiagnosticMissing'
        $offset = $utf8.GetByteCount($text)
        [void](Sci $ed 2160 $offset $offset)
        Char $ed "var _ = $missing"
        $line = Sci $ed 2166 $offset
        [void](Wait-Comparison {
            if ((Sci $ed 2507 8 ($offset+8)) -ne 0) {$true}
        } '真实 gopls 的未定义标识符已在相应位置标红')
        $shape = Sci $ed 2746
        $length = Sci $ed 2741 $line
        $style = Sci $ed 2743 $line
        Assert-Case ($shape -eq 0x100 -and $length -gt 0 -and $style -eq 250) "行 $line 的诊断与 Qt 不一致：形状 $shape，长度 $length，样式 $style"
        Assert-Case ([CompareWindow]::EditorText($ed) -ceq ($text+"var _ = $missing")) '诊断改变了文档正文'
        [void](Screen 'gopls-line-diagnostic')
        [void](Sci $ed 2160 $offset (Sci $ed 2006))
        [void](Sci $ed 2180)
        [void](Wait-Comparison {
            if ([CompareWindow]::EditorText($ed) -ceq $text -and (Sci $ed 2741 $line) -eq 0) {$true}
        } '改正正文后撤回旧的行尾诊断')
        Invoke-CommandFromPalette '保存'
        [void](Wait-Comparison {if ((Sci $ed 2159) -eq 0) {$true}} '改正后文档为已保存状态')
        Close-App
    }

    Run-Case 'java-definition' {
        param($dir)
        # 复用本机固定版本，隔离 JDT 的配置、索引和 Maven 夹具。
        $entry = (Get-Content "$project/core/src/lsp/servers.json" -Raw | ConvertFrom-Json) | Where-Object name -eq 'jdtls'
        $relative = "Kestrel/servers/jdtls/$($entry.version)"
        $local = [IO.Directory]::CreateDirectory("$dir/local").FullName
        $managed = [IO.Directory]::CreateDirectory("$local/$relative").FullName
        Copy-Item -LiteralPath "$env:LOCALAPPDATA/$relative/plugins" -Destination $managed -Recurse
        $config = [IO.Directory]::CreateDirectory("$managed/config_win").FullName
        Copy-Item -LiteralPath "$env:LOCALAPPDATA/$relative/config_win/config.ini" -Destination $config
        $src = [IO.Directory]::CreateDirectory("$dir/sample/src/main/java/sample").FullName
        $pom = '<project xmlns="http://maven.apache.org/POM/4.0.0"><modelVersion>4.0.0</modelVersion><groupId>sample</groupId><artifactId>navigation</artifactId><version>1</version></project>'
        [IO.File]::WriteAllText("$dir/sample/pom.xml",$pom,$utf8)
        $caller = "package sample;`nclass Caller { int load(UserIdMapper mapper) { return mapper.find(42); } }`n"
        $mapper = "package sample;`nclass UserIdMapper {`n    int find(String name) { return 0; }`n    int find(int id) { return convert(id); }`n    int convert(int id) { return id; }`n    String toUuid(Long id) { return id.toString(); }`n    String toUuid(String id) {`n        /* 转换 */ return toUuid(Long.valueOf(id));`n    }`n}`n"
        [IO.File]::WriteAllText("$src/Caller.java",$caller,$utf8)
        [IO.File]::WriteAllText("$src/UserIdMapper.java",$mapper,$utf8)
        Open-App "$src/Caller.java" -DefaultProfile @{LOCALAPPDATA=$local;APPDATA=[IO.Directory]::CreateDirectory("$dir/roaming").FullName}
        $ed = Editor
        [void](Wait-Comparison { if ([CompareWindow]::EditorText($ed) -ceq $caller) { $true } } 'Java 调用文件已载入')
        Invoke-DefinitionClick $ed ($caller.IndexOf('find')+1)
        [void](Wait-Comparison {
            $target = [CompareWindow]::Child($script:window,'Scintilla')
            if ($target -ne [IntPtr]::Zero -and $target -ne $ed -and
                [CompareWindow]::EditorText($target) -ceq $mapper -and (Sci $target 2008) -eq $mapper.IndexOf('find(int')) { $true }
        } '冷启动时单次 Ctrl 单击跨文件跳到 UserIdMapper.find(int)' 30000)
        [void](Screen 'java-definition')
        # 同文件内的重载调用，点击前停在另一处定义，确保不是按旧光标发起查询。
        $target = Editor
        $at = $utf8.GetByteCount($mapper.Substring(0,$mapper.IndexOf('toUuid(Long.valueOf')))+2
        Invoke-DefinitionClick $target $at
        [void](Wait-Comparison {
            (Sci $target 2008) -eq $mapper.IndexOf('toUuid(Long id)') -and
                [CompareWindow]::Child($script:window,'Scintilla') -eq $target
        } 'Java 同文件重载：toUuid(String) 中的调用定位到 toUuid(Long)')
        [void](Screen 'java-same-file')
        # 一次投递两次侧键，不能在同一帧把第二步覆盖掉。
        foreach ($button in 1,2) {
            $from = Editor
            foreach ($press in 1,2) {
                foreach ($msg in 0x20b,0x20c) {
                    [void][CompareWindow]::PostMessage($from,$msg,[IntPtr]($button -shl 16),[IntPtr]0)
                }
            }
            $destination = if ($button -eq 1) { $ed } else { $target }
            $position = if ($button -eq 1) { $caller.IndexOf('find')+1 } else { $mapper.IndexOf('toUuid(Long id)') }
            [void](Wait-Comparison {
                [CompareWindow]::Child($script:window,'Scintilla') -eq $destination -and
                    (Sci $destination 2008) -eq $position
            } "连续两次侧键 $button 应跨越两层")
        }
        [void](Sci $target 2025 ($mapper.IndexOf('find(int')+1))
        Invoke-CommandFromPalette '查找引用'
        [void](Wait-Comparison {
            [CompareWindow]::Child($script:window,'Scintilla') -eq $ed -and
                (Sci $ed 2008) -eq $caller.IndexOf('find')
        } '查找引用排除声明，唯一调用点直接进入')
        Invoke-CommandFromPalette '返回上一位置'
        [void](Wait-Comparison { [CompareWindow]::Child($script:window,'Scintilla') -eq $target } '回到方法声明')
        Invoke-CommandFromPalette '查看调用层级'
        [void](Wait-Ui '调用层级' Edit)
        [void](Screen 'java-calls')
        $buttons = [Windows.Automation.PropertyCondition]::new([Windows.Automation.AutomationElement]::ControlTypeProperty,[Windows.Automation.ControlType]::Button)
        $names = @($script:root.FindAll($descendants,$buttons) | ForEach-Object { $_.Current.Name })
        $up = @($names -like '↑ 上层*load*')
        $down = @($names -like '↓ 下层*convert*')
        Assert-Case ($up.Count -eq 1 -and $down.Count -eq 1) "上下层应各有一项：$($names -like '*层*')"
        Set-UiText '调用层级' 'convert'
        [void](Wait-Comparison { !(Find-Ui $up[0] Button) } '按方法名过滤调用层级')
        Invoke-Ui $down[0]
        [void](Wait-Comparison { (Sci $target 2008) -eq $mapper.IndexOf('convert(int') } '下层进入方法定义')
        Close-App -CheckVisibility
    } -UpgradeOnly

    Run-Case 'qt-managed-language-server' {
        param($dir)
        # 复用本机已经由 Qt 安装的同版本 gopls；不安装、不更新真实服务目录。
        $catalog = Get-Content -LiteralPath "$project/core/src/lsp/servers.json" -Raw | ConvertFrom-Json
        $entry = $catalog | Where-Object name -eq 'gopls'
        $version = $entry.version
        $installed = "$env:LOCALAPPDATA/Kestrel/servers/gopls/$version/gopls.exe"
        $go = (Get-Command go.exe -ErrorAction Stop).Source
        $local = Join-Path $dir 'local'
        $roaming = [IO.Directory]::CreateDirectory((Join-Path $dir 'roaming')).FullName
        $destination = [IO.Directory]::CreateDirectory((Join-Path $local "Kestrel/servers/gopls/$version")).FullName
        Copy-Item -LiteralPath $installed -Destination $destination
        [IO.File]::WriteAllText((Join-Path $dir 'go.mod'),"module example.com/kestrel-upgrade"+[char]10+[char]10+"go 1.22"+[char]10,$utf8)
        $file = Join-Path $dir 'main.go'
        [IO.File]::WriteAllText($file,('package main'+[char]10+'func main(){ }'+[char]10),$utf8)
        # 仅保留 go 和系统目录，确保不会误用 PATH 中另外一份 gopls。
        $qc = @{LOCALAPPDATA=$local;APPDATA=$roaming;PATH="$(Split-Path $go);$env:SystemRoot/System32;$env:SystemRoot"}
        Open-App $file -DefaultProfile $qc
        [void](Wait-Ui 'LSP(Go) 已就绪' Button)
        [void](Wait-Comparison {
            $child = Get-CimInstance Win32_Process -Filter "ParentProcessId = $($script:process.Id) AND Name = 'gopls.exe'"
            if ($child.ExecutablePath -eq (Join-Path $destination 'gopls.exe')) { $true }
        } '安装版从原 Qt 管理目录启动真实 gopls')
        Close-App
    } -UpgradeOnly
} finally {
    $results.ToArray() | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath "$out\results.json" -Encoding utf8
    $fullFixtures = (Resolve-Path -LiteralPath $fixtures).ProviderPath
    if ((Split-Path $fullFixtures -Parent) -eq $fixtureRoot) {
        Remove-Item -LiteralPath $fullFixtures -Recurse
    }
    if ($scope -ne [IntPtr]::Zero) { [void][CompareWindow]::SetThreadDpiAwarenessContext($scope) }
}
Write-Output $out
if ($results | Where-Object { !$_.pass }) { exit 1 }
if ($results.Count -eq 0) { Write-Error '没有执行任何桌面用例'; exit 2 }
exit 0
