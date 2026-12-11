# Windows GUI 探针：只枚举调用方创建的 PID，捕获窗口而非桌面。
Add-Type -AssemblyName System.Drawing.Common
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;
public static class CompareWindow {
    public delegate bool Visitor(IntPtr window, IntPtr parameter);
    [StructLayout(LayoutKind.Sequential)] public struct Rect { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)] public struct Point { public int X,Y; }
    [DllImport("user32")] public static extern bool EnumWindows(Visitor visitor, IntPtr p);
    [DllImport("user32")] public static extern bool EnumChildWindows(IntPtr window, Visitor visitor, IntPtr p);
    [DllImport("user32")] public static extern uint GetWindowThreadProcessId(IntPtr window, out uint pid);
    [DllImport("user32")] public static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32")] public static extern bool IsIconic(IntPtr window);
    [DllImport("user32")] public static extern bool IsZoomed(IntPtr window);
    [DllImport("user32")] public static extern bool IsWindowEnabled(IntPtr window);
    [DllImport("user32")] public static extern bool ShowWindowAsync(IntPtr window,int command);
    [DllImport("dwmapi")] public static extern int DwmGetWindowAttribute(IntPtr window, uint attribute, out int value, int size);
    [DllImport("user32")] public static extern bool GetWindowRect(IntPtr window, out Rect rect);
    [DllImport("user32")] public static extern bool GetClientRect(IntPtr window, out Rect rect);
    [DllImport("user32")] public static extern uint GetDpiForWindow(IntPtr window);
    [DllImport("user32")] public static extern bool ClientToScreen(IntPtr window, ref Point point);
    [DllImport("user32")] public static extern IntPtr SetThreadDpiAwarenessContext(IntPtr context);
    [DllImport("user32")] public static extern bool PrintWindow(IntPtr window, IntPtr dc, uint flags);
    [DllImport("user32")] public static extern bool SetWindowPos(IntPtr window, IntPtr after, int x, int y, int width, int height, uint flags);
    [DllImport("user32")] public static extern bool GetGUIThreadInfo(uint id, ref GuiThreadInfo info);
    [StructLayout(LayoutKind.Sequential)] public struct GuiThreadInfo {
        public uint Size, Flags;
        public IntPtr Active, Focus, Capture, MenuOwner, MoveSize, Caret;
        public Rect CaretRect;
    }
    [DllImport("user32",CharSet=CharSet.Unicode)] public static extern int GetClassName(IntPtr window,StringBuilder text,int size);
    [DllImport("user32",CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr window,StringBuilder text,int size);
    [DllImport("user32",CharSet=CharSet.Unicode)] public static extern IntPtr SendMessage(IntPtr window,uint message,IntPtr wp,IntPtr lp);
    [DllImport("user32",SetLastError=true)] public static extern IntPtr SendMessageTimeoutW(IntPtr window,uint message,IntPtr wp,IntPtr lp,uint flags,uint timeout,out IntPtr result);
    [DllImport("user32",CharSet=CharSet.Unicode,EntryPoint="SendMessageW")] static extern IntPtr SendTextMessage(IntPtr window,uint message,IntPtr wp,StringBuilder lp);
    [DllImport("user32",CharSet=CharSet.Unicode)] public static extern bool PostMessage(IntPtr window,uint message,IntPtr wp,IntPtr lp);
    [DllImport("kernel32")] static extern uint GetCurrentThreadId();
    [DllImport("user32")] static extern IntPtr GetThreadDesktop(uint tid);
    [DllImport("user32")] static extern IntPtr OpenInputDesktop(uint flags, bool inherit, uint access);
    [DllImport("user32")] static extern bool CloseDesktop(IntPtr desktop);
    [DllImport("user32",CharSet=CharSet.Unicode)] static extern bool GetUserObjectInformation(
        IntPtr desktop, int index, StringBuilder text, int max, out int needed);
    static string DesktopName(IntPtr desktop) {
        var name = new StringBuilder(128);
        return GetUserObjectInformation(desktop,2,name,256,out _)
            ? name.ToString() : "";
    }
    public static string DesktopName() { return DesktopName(GetThreadDesktop(GetCurrentThreadId())); }
    public static string InputDesktopName() {
        var desktop = OpenInputDesktop(0,false,1);
        if (desktop==IntPtr.Zero) return "";
        try { return DesktopName(desktop); } finally { CloseDesktop(desktop); }
    }
    public static IntPtr Find(int pid) {
        IntPtr found=IntPtr.Zero;
        EnumWindows((window,_) => {
            uint id;
            GetWindowThreadProcessId(window,out id);
            Rect r;
            if (id==pid && IsWindowVisible(window) && GetClientRect(window,out r) &&
                r.Right>=400 && r.Bottom>=300 &&
                (DwmGetWindowAttribute(window,14,out var cloaked,4)!=0 || cloaked==0)) {
                found=window;
                return false;
            }
            return true;
        },IntPtr.Zero);
        return found;
    }
    public static IntPtr Child(IntPtr parent,string name) {
        IntPtr found=IntPtr.Zero;
        EnumChildWindows(parent,(window,_) => {
            var buffer=new StringBuilder(128);
            GetClassName(window,buffer,buffer.Capacity);
            if (buffer.ToString()==name && IsWindowVisible(window)) {found=window;return false;}
            return true;
        },IntPtr.Zero);
        return found;
    }
    public static IntPtr Dialog(int pid,string title) {
        IntPtr found=IntPtr.Zero;
        EnumWindows((window,_) => {
            GetWindowThreadProcessId(window,out uint id);
            if (id!=pid || !IsWindowVisible(window)) return true;
            var name=new StringBuilder(128);
            if (GetClassName(window,name,name.Capacity)!=0 && name.ToString()=="#32770" &&
                Title(window)==title) {found=window;return false;}
            return true;
        },IntPtr.Zero);
        return found;
    }
    public static IntPtr Titled(int pid,string title) {
        IntPtr found=IntPtr.Zero;
        EnumWindows((window,_) => {
            GetWindowThreadProcessId(window,out uint id);
            if (id!=pid || !IsWindowVisible(window) || Title(window)!=title) return true;
            found=window;
            return false;
        },IntPtr.Zero);
        return found;
    }
    public static string Title(IntPtr window) {
        var buffer=new StringBuilder(512);
        GetWindowText(window,buffer,buffer.Capacity);
        return buffer.ToString();
    }
    public static string EditorText(IntPtr window) {
        int length=(int)SendMessage(window,0xE,IntPtr.Zero,IntPtr.Zero);
        var buffer=new StringBuilder(length+1);
        SendTextMessage(window,0xD,(IntPtr)buffer.Capacity,buffer);
        return buffer.ToString();
    }
    public static IntPtr Focused(IntPtr window) {
        return GuiState(window).Focus;
    }
    public static GuiThreadInfo GuiState(IntPtr window) {
        uint pid;
        uint thread=GetWindowThreadProcessId(window,out pid);
        var info=new GuiThreadInfo {Size=(uint)Marshal.SizeOf<GuiThreadInfo>()};
        GetGUIThreadInfo(thread,ref info);
        return info;
    }
    public static IntPtr ClientPoint(int x,int y) {
        return (IntPtr)((y & 0xffff)<<16 | (x & 0xffff));
    }
    [DllImport("user32")] public static extern bool ScreenToClient(IntPtr window,ref Point point);
}
'@

function Assert-ComparisonDesktop {
    $name = [CompareWindow]::DesktopName()
    if ($name -cnotmatch '^KestrelUiTest-[0-9a-f]{32}$' -or $name -cne $env:KESTREL_TEST_DESKTOP -or
        $name -eq [CompareWindow]::InputDesktopName()) {
        throw '拒绝在当前桌面运行窗口验证；请改用 tools/run-ui-isolated.ps1。'
    }
}

function Start-ComparisonProcess([string]$Executable,[string]$Project,[string[]]$Arguments,[hashtable]$Environment=@{},[switch]$CaptureError) {
    Assert-ComparisonDesktop
    $info=[Diagnostics.ProcessStartInfo]::new($Executable)
    $info.WorkingDirectory=$Project
    $info.UseShellExecute=$false
    $info.CreateNoWindow=$true
    foreach($arg in $Arguments){$info.ArgumentList.Add($arg)}
    foreach($key in $Environment.Keys){
        if ($null -eq $Environment[$key]) {[void]$info.Environment.Remove($key)}
        else {$info.Environment[$key]=[string]$Environment[$key]}
    }
    $info.RedirectStandardError = $CaptureError
    return [Diagnostics.Process]::Start($info)
}

function Wait-Comparison([scriptblock]$Check,[string]$Description,[int]$Ms=10000) {
    $timer=[Diagnostics.Stopwatch]::StartNew()
    do {
        $value=& $Check
        if($value){return $value}
        Start-Sleep -Milliseconds 8
    } while($timer.ElapsedMilliseconds -lt $Ms)
    throw "等待超时：$Description"
}

function Get-ComparisonWindow([Diagnostics.Process]$Process) {
    $handle=Wait-Comparison {
        if($Process.HasExited){throw "进程提前退出：$($Process.ExitCode)"}
        $handle=[CompareWindow]::Find($Process.Id)
        if($handle -ne [IntPtr]::Zero){$handle}
    } "PID $($Process.Id) 出现顶层窗口"
    return $handle
}

function Get-ComparisonGeometry([IntPtr]$Window) {
    $rect = [CompareWindow+Rect]::new()
    if (![CompareWindow]::GetClientRect($Window,[ref]$rect)) { throw '无法读取客户区尺寸' }
    return @{width=$rect.Right;height=$rect.Bottom;dpi=[CompareWindow]::GetDpiForWindow($Window)}
}

function Set-ComparisonGeometry([IntPtr]$Window,[int]$Width,[int]$Height) {
    $before = Get-ComparisonGeometry $Window
    $outer = [CompareWindow+Rect]::new()
    if (![CompareWindow]::GetWindowRect($Window,[ref]$outer)) { throw '无法读取窗口尺寸' }
    $w = ($outer.Right-$outer.Left)-$before.width+$Width
    $h = ($outer.Bottom-$outer.Top)-$before.height+$Height
    if (![CompareWindow]::SetWindowPos($Window,[IntPtr]::Zero,26,26,$w,$h,0x14)) { throw '调整窗口尺寸失败' }
    Wait-Comparison {
        $actual = Get-ComparisonGeometry $Window
        if ($actual.width -eq $Width -and $actual.height -eq $Height) { $actual }
    } "客户区调整为 $Width×$Height 设备像素" 2000
}

function Get-ComparisonImage([IntPtr]$Handle) {
    $context=[CompareWindow]::SetThreadDpiAwarenessContext([IntPtr](-4))
    try {
        $rect=[CompareWindow+Rect]::new()
        if(![CompareWindow]::GetWindowRect($Handle,[ref]$rect)){throw '无法读取窗口尺寸'}
        $image=[System.Drawing.Bitmap]::new(($rect.Right-$rect.Left),($rect.Bottom-$rect.Top))
        try {
            $graphics=[System.Drawing.Graphics]::FromImage($image)
            try {
                $dc=$graphics.GetHdc()
                try {
                    if(![CompareWindow]::PrintWindow($Handle,$dc,2)){throw 'PrintWindow 未完成'}
                } finally {$graphics.ReleaseHdc($dc)}
            } finally {$graphics.Dispose()}
            return $image
        } catch {
            $image.Dispose()
            throw
        }
    } finally {
        if($context -ne [IntPtr]::Zero){[void][CompareWindow]::SetThreadDpiAwarenessContext($context)}
    }
}

function Save-ComparisonWindow([IntPtr]$Handle,[string]$Path) {
    $image = Get-ComparisonImage $Handle
    try { $image.Save($Path,[System.Drawing.Imaging.ImageFormat]::Png) } finally { $image.Dispose() }
}

function Stop-ComparisonProcess([Diagnostics.Process]$Process) {
    if(!$Process.HasExited) {
        $handle=[CompareWindow]::Find($Process.Id)
        if($handle -ne [IntPtr]::Zero) {
            [void][CompareWindow]::PostMessage($handle,0x10,[IntPtr]::Zero,[IntPtr]::Zero)
        }
        if(!$Process.WaitForExit(2500)){$Process.Kill($true);$Process.WaitForExit()}
    }
}
