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
    int tick;
    Exception failure;
    bool disposed;
    public ProcessMemoryProbe(Process process) {
        root=process.Id; rootStart=process.StartTime;
        worker=new Thread(Run) {IsBackground=true}; worker.Start();
    }
    void Run() {
        try { do { Sample(); } while (!stop.WaitOne(50)); } catch(Exception e) {failure=e;}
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
                var row=new Row {ms=clock.Elapsed.TotalMilliseconds,tick=tick,pid=p.Id,parent=(int)e.parent,name=e.name,
                    workingSetMiB=c.ws.ToUInt64()/1048576.0,privateMiB=c.privateBytes.ToUInt64()/1048576.0,
                    nativePeakWorkingSetMiB=c.peakWs.ToUInt64()/1048576.0,nativePeakPrivateMiB=c.peakCommit.ToUInt64()/1048576.0,
                    cpuMs=p.TotalProcessorTime.TotalMilliseconds,threads=(int)e.threads,handles=p.HandleCount};
                lock(rows) rows.Add(row);
            } catch(InvalidOperationException) {return;} catch(Win32Exception) {if(p.HasExited)return;throw;} finally {CloseHandle(handle);}
            foreach(var child in list.Where(x=>x.parent==e.pid && x.pid!=e.pid)) SampleProcess(child,started,list,false);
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
    public void Dispose() {if(disposed)return;disposed=true;stop.Set();worker.Join();stop.Dispose();}
}
'@
