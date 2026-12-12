# 只读采样本轮应用的进程树；不调用全局性能跟踪或清空工作集。
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Linq;
using System.Runtime.InteropServices;
using System.Threading;

public sealed class ProcessMemoryProbe : IDisposable {
    [StructLayout(LayoutKind.Sequential)] struct Counters {
        public uint cb, faults;
        public UIntPtr peakWs, ws, peakPaged, paged, peakNonpaged, nonpaged, commit, peakCommit, privateBytes;
    }
    [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)] struct Entry {
        public uint size, use, pid; public UIntPtr heap;
        public uint module, threads, parent; public int priority; public uint flags;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst=260)] public string name;
    }
    [DllImport("kernel32", SetLastError=true)] static extern IntPtr CreateToolhelp32Snapshot(uint flags,uint pid);
    [DllImport("kernel32", CharSet=CharSet.Unicode)] static extern bool Process32FirstW(IntPtr snapshot,ref Entry entry);
    [DllImport("kernel32", CharSet=CharSet.Unicode)] static extern bool Process32NextW(IntPtr snapshot,ref Entry entry);
    [DllImport("kernel32", SetLastError=true)] static extern IntPtr OpenProcess(uint access,bool inherit,int pid);
    [DllImport("kernel32")] static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32", SetLastError=true)] static extern IntPtr CreateJobObjectW(IntPtr attributes,IntPtr name);
    [DllImport("kernel32", SetLastError=true)] static extern bool AssignProcessToJobObject(IntPtr job,IntPtr process);
    [DllImport("kernel32", SetLastError=true)] static extern bool QueryInformationJobObject(IntPtr job,int info,[Out] byte[] buffer,int length,out int used);
    [DllImport("kernel32", SetLastError=true)] static extern IntPtr CreateWaitableTimerExW(IntPtr attributes,IntPtr name,uint flags,uint access);
    [DllImport("kernel32", SetLastError=true)] static extern bool SetWaitableTimer(IntPtr timer,ref long due,int period,IntPtr callback,IntPtr state,bool resume);
    [DllImport("kernel32", SetLastError=true)] static extern uint WaitForSingleObject(IntPtr handle,uint timeout);
    [DllImport("psapi", SetLastError=true)] static extern bool GetProcessMemoryInfo(IntPtr process,ref Counters counters,int size);
    [DllImport("psapi", SetLastError=true)] static extern bool QueryWorkingSet(IntPtr process,IntPtr buffer,int size);
    public sealed class Row {
        public double ms, workingSetMiB, privateMiB, nativePeakWorkingSetMiB, nativePeakPrivateMiB, cpuMs;
        public int pid, parent, threads, handles, tick;
        public string name;
    }
    public sealed class Resident {
        public double privateWorkingSetMiB, shareableWorkingSetMiB;
        public int pages;
    }
    readonly int root;
    readonly DateTime rootStart;
    readonly Stopwatch clock=Stopwatch.StartNew();
    readonly List<Row> rows=new List<Row>();
    readonly ManualResetEvent stop=new ManualResetEvent(false);
    readonly Thread worker;
    // 专项采样只查询本轮进程所属的无资源限制 Job，不遍历整机进程或修改进程优先级。
    readonly IntPtr job;
    byte[] members;
    int tick;
    Exception failure;
    bool disposed;
    public ProcessMemoryProbe(Process process) : this(process,false) {}
    public ProcessMemoryProbe(Process process,bool fast) {
        root=process.Id; rootStart=process.StartTime;
        if(fast) {
            job=CreateJobObjectW(IntPtr.Zero,IntPtr.Zero);
            if(job==IntPtr.Zero) throw new Win32Exception();
            if(!AssignProcessToJobObject(job,process.Handle)) {
                var error=new Win32Exception(); CloseHandle(job); throw error;
            }
            members=new byte[8+32*IntPtr.Size];
        }
        worker=new Thread(Run) {IsBackground=true}; worker.Start();
    }
    void Run() {
        try {
            if(job!=IntPtr.Zero) SampleStartup();
            do {
                if(job==IntPtr.Zero) Sample(); else SampleJob();
            } while (!stop.WaitOne(50));
        } catch(Exception e) {failure=e;}
    }
    // 普通 WaitOne(1) 实测约 15 ms，容易错过短命的 Git。只为本轮采样线程设置高精度计时器。
    void SampleStartup() {
        var timer=CreateWaitableTimerExW(IntPtr.Zero,IntPtr.Zero,2,0x100002);
        if(timer==IntPtr.Zero) throw new Win32Exception();
        try {
            while(clock.ElapsedMilliseconds<1500 && !stop.WaitOne(0)) {
                SampleJob();
                long due=-20000; // 相对时间 2 ms，单位为 100 ns。
                if(!SetWaitableTimer(timer,ref due,0,IntPtr.Zero,IntPtr.Zero,false) || WaitForSingleObject(timer,0xffffffff)!=0)
                    throw new Win32Exception();
            }
        } finally {CloseHandle(timer);}
    }
    // JobObjectBasicProcessIdList 包含所有层级的存活成员。父进程字段未知时留零，不伪造直接父子关系。
    void SampleJob() {
        ++tick;
        while(!QueryInformationJobObject(job,3,members,members.Length,out _)) {
            int code=Marshal.GetLastWin32Error();
            if(code!=234) throw new Win32Exception(code);
            Array.Resize(ref members,members.Length*2);
        }
        int count=BitConverter.ToInt32(members,4);
        for(int i=0;i<count;i++) {
            uint pid=BitConverter.ToUInt32(members,8+i*IntPtr.Size);
            SampleProcess(new Entry {pid=pid},rootStart,null,pid==root);
        }
    }
    void Sample() {
        ++tick;
        var list=new List<Entry>();
        var snapshot=CreateToolhelp32Snapshot(2,0);
        if(snapshot==new IntPtr(-1)) throw new Win32Exception();
        try {
            var e=new Entry {size=(uint)Marshal.SizeOf<Entry>()};
            if(!Process32FirstW(snapshot,ref e)) throw new Win32Exception();
            do {list.Add(e);} while(Process32NextW(snapshot,ref e));
        } finally {CloseHandle(snapshot);}
        var entry=list.Find(e=>e.pid==(uint)root);
        if(entry.pid==0) return;
        SampleProcess(entry,rootStart,list,true);
    }
    void SampleProcess(Entry e,DateTime ownerStart,List<Entry> list,bool main) {
        using(var p=FindProcess(e.pid)) {
            if(p==null) return;
            DateTime started;
            try {started=p.StartTime;} catch(InvalidOperationException) {return;} catch(Win32Exception) {return;}
            // 父 PID 可复用；比本轮父进程更早出生的进程不属于本轮。
            if(main ? started!=ownerStart : started<ownerStart) return;
            var handle=OpenProcess(0x410,false,p.Id);
            if(handle==IntPtr.Zero) return;
            try {
                var c=new Counters {cb=(uint)Marshal.SizeOf<Counters>()};
                if(!GetProcessMemoryInfo(handle,ref c,Marshal.SizeOf<Counters>())) return;
                var row=new Row {ms=clock.Elapsed.TotalMilliseconds,tick=tick,pid=p.Id,parent=(int)e.parent,name=e.name ?? p.ProcessName+".exe",
                    workingSetMiB=c.ws.ToUInt64()/1048576.0,privateMiB=c.privateBytes.ToUInt64()/1048576.0,
                    nativePeakWorkingSetMiB=c.peakWs.ToUInt64()/1048576.0,nativePeakPrivateMiB=c.peakCommit.ToUInt64()/1048576.0,
                    cpuMs=p.TotalProcessorTime.TotalMilliseconds,threads=(int)e.threads,handles=list==null ? 0 : p.HandleCount};
                lock(rows) rows.Add(row);
            } catch(InvalidOperationException) {return;} catch(Win32Exception) {if(p.HasExited)return;throw;} finally {CloseHandle(handle);}
            if(list!=null) foreach(var child in list.Where(x=>x.parent==e.pid && x.pid!=e.pid)) SampleProcess(child,started,list,false);
        }
    }
    static Process FindProcess(uint pid) {
        try{return Process.GetProcessById((int)pid);}catch(ArgumentException){return null;}
    }
    public Row[] Snapshot() {if(failure!=null) throw new InvalidOperationException("进程采样失败",failure);lock(rows) return rows.ToArray();}
    public static Resident WorkingSet(int pid) {
        var handle=OpenProcess(0x410,false,pid);
        if(handle==IntPtr.Zero) throw new Win32Exception();
        try {
            using(var p=Process.GetProcessById(pid)) {
                int size=checked((int)(p.WorkingSet64/4096+8192)*8+8);
                var buffer=Marshal.AllocHGlobal(size);
                try {
                    if(!QueryWorkingSet(handle,buffer,size)) throw new Win32Exception();
                    long pages=Marshal.ReadIntPtr(buffer).ToInt64(),priv=0,shared=0;
                    for(long i=0;i<pages;i++) {
                        long flags=Marshal.ReadIntPtr(buffer,checked((int)(8+i*8))).ToInt64();
                        if((flags&256)==0) priv++;else shared++;
                    }
                    return new Resident {pages=(int)pages,privateWorkingSetMiB=priv/256.0,shareableWorkingSetMiB=shared/256.0};
                } finally {Marshal.FreeHGlobal(buffer);}
            }
        } finally {CloseHandle(handle);}
    }
    public void Dispose() {if(disposed)return;disposed=true;stop.Set();worker.Join();stop.Dispose();if(job!=IntPtr.Zero)CloseHandle(job);}
}
'@
