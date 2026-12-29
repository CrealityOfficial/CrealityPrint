if (-not ('GpuPaintRegression.NativeRunner' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;

namespace GpuPaintRegression {
public sealed class Measurement {
    public uint ExitCode;
    public bool TimedOut;
    public double DurationMs;
    public double CpuMs;
    public ulong PeakProcessCommitBytes;
    public ulong PeakJobCommitBytes;
    public ulong? PeakWorkingSetBytes;
    public ulong? FirstWorkingSetBytes;
    public ulong? LastWorkingSetBytes;
    public int MemorySamples;
}
public static class NativeRunner {
    [StructLayout(LayoutKind.Sequential)] struct Security { public int Length; public IntPtr Descriptor; public int Inherit; }
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)] struct Startup {
        public int Size; public string Reserved; public string Desktop; public string Title;
        public uint X, Y, XSize, YSize, XCount, YCount, Fill, Flags;
        public short Show, ReservedSize; public IntPtr ReservedData, Input, Output, Error;
    }
    [StructLayout(LayoutKind.Sequential)] struct ProcessInfo { public IntPtr Process, Thread; public uint ProcessId, ThreadId; }
    [StructLayout(LayoutKind.Sequential)] struct BasicLimits {
        public long ProcessTime, JobTime; public uint Flags; public UIntPtr MinSet, MaxSet;
        public uint ActiveProcesses; public UIntPtr Affinity; public uint Priority, Scheduling;
    }
    [StructLayout(LayoutKind.Sequential)] struct IoCounters { public ulong ReadOps, WriteOps, OtherOps, ReadBytes, WriteBytes, OtherBytes; }
    [StructLayout(LayoutKind.Sequential)] struct ExtendedLimits {
        public BasicLimits Basic; public IoCounters Io; public UIntPtr ProcessLimit, JobLimit, PeakProcess, PeakJob;
    }
    [StructLayout(LayoutKind.Sequential)] struct MemoryCounters {
        public uint Size, PageFaults; public UIntPtr PeakWorkingSet, WorkingSet, PeakPagedPool, PagedPool,
            PeakNonPagedPool, NonPagedPool, Pagefile, PeakPagefile;
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr CreateJobObject(IntPtr attributes, string name);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool SetInformationJobObject(IntPtr job, int kind, ref ExtendedLimits info, uint size);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool QueryInformationJobObject(IntPtr job, int kind, out ExtendedLimits info, uint size, IntPtr returned);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool AssignProcessToJobObject(IntPtr job, IntPtr process);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool TerminateJobObject(IntPtr job, uint exitCode);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool TerminateProcess(IntPtr process, uint exitCode);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr CreateFile(string name, uint access, uint share, ref Security attributes, uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern bool CreateProcess(string app, StringBuilder command, IntPtr processAttributes, IntPtr threadAttributes, bool inherit, uint flags, IntPtr environment, string directory, ref Startup startup, out ProcessInfo info);
    [DllImport("kernel32.dll", SetLastError = true)] static extern uint ResumeThread(IntPtr thread);
    [DllImport("kernel32.dll", SetLastError = true)] static extern uint WaitForSingleObject(IntPtr handle, uint timeout);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool GetExitCodeProcess(IntPtr process, out uint exitCode);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool GetProcessTimes(IntPtr process, out long creation, out long exit, out long kernel, out long user);
    [DllImport("psapi.dll", SetLastError = true)] static extern bool GetProcessMemoryInfo(IntPtr process, ref MemoryCounters memory, uint size);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);

    // Quote a single argv value using the Windows C runtime parsing rules.
    static string Quote(string value) {
        var result = new StringBuilder("\""); int slashes = 0;
        foreach (char c in value) {
            if (c == '\\') { ++slashes; continue; }
            if (c == '"') { result.Append('\\', slashes * 2 + 1); result.Append(c); }
            else { result.Append('\\', slashes); result.Append(c); }
            slashes = 0;
        }
        result.Append('\\', slashes * 2); result.Append('"'); return result.ToString();
    }
    static void Check(bool ok) { if (!ok) throw new Win32Exception(Marshal.GetLastWin32Error()); }
    static IntPtr Open(string path, bool input) {
        var sa = new Security { Length = Marshal.SizeOf(typeof(Security)), Inherit = 1 };
        IntPtr handle = CreateFile(path, input ? 0x80000000u : 0x40000000u, 3, ref sa, input ? 3u : 2u, 0x80, IntPtr.Zero);
        if (handle == new IntPtr(-1)) throw new Win32Exception(Marshal.GetLastWin32Error());
        return handle;
    }
    public static Measurement Run(string executable, string[] args, string directory,
        string stdout, string stderr, int timeoutMs, int sampleMs) {
        IntPtr job = IntPtr.Zero, output = IntPtr.Zero, error = IntPtr.Zero, input = IntPtr.Zero;
        ProcessInfo process = new ProcessInfo(); var result = new Measurement();
        try {
            job = CreateJobObject(IntPtr.Zero, null); Check(job != IntPtr.Zero);
            var limits = new ExtendedLimits(); limits.Basic.Flags = 0x2000; // KILL_ON_JOB_CLOSE
            Check(SetInformationJobObject(job, 9, ref limits, (uint)Marshal.SizeOf(typeof(ExtendedLimits))));
            output = Open(stdout, false); error = Open(stderr, false); input = Open("NUL", true);
            var startup = new Startup { Size = Marshal.SizeOf(typeof(Startup)), Flags = 0x100, Input = input, Output = output, Error = error };
            var command = new StringBuilder(Quote(executable)); foreach (string arg in args) command.Append(" " + Quote(arg));
            var timer = Stopwatch.StartNew();
            // Suspension guarantees job assignment before even a sub-millisecond
            // test can allocate or exit. No console window or GUI loop is created.
            Check(CreateProcess(executable, command, IntPtr.Zero, IntPtr.Zero, true, 0x08000004,
                IntPtr.Zero, directory, ref startup, out process));
            Check(AssignProcessToJobObject(job, process.Process));
            Check(ResumeThread(process.Thread) != 0xffffffff);
            while (true) {
                var memory = new MemoryCounters { Size = (uint)Marshal.SizeOf(typeof(MemoryCounters)) };
                if (GetProcessMemoryInfo(process.Process, ref memory, memory.Size)) {
                    ulong working = memory.WorkingSet.ToUInt64(), peak = memory.PeakWorkingSet.ToUInt64();
                    if (!result.FirstWorkingSetBytes.HasValue) result.FirstWorkingSetBytes = working;
                    result.LastWorkingSetBytes = working;
                    result.PeakWorkingSetBytes = Math.Max(result.PeakWorkingSetBytes ?? 0, peak);
                    ++result.MemorySamples;
                }
                uint waited = WaitForSingleObject(process.Process, (uint)sampleMs);
                if (waited == 0) break;
                if (waited != 258) throw new Win32Exception(Marshal.GetLastWin32Error());
                if (timer.ElapsedMilliseconds >= timeoutMs) {
                    result.TimedOut = true; Check(TerminateJobObject(job, 124));
                    Check(WaitForSingleObject(process.Process, 10000) == 0); break;
                }
            }
            timer.Stop(); result.DurationMs = timer.Elapsed.TotalMilliseconds;
            Check(GetExitCodeProcess(process.Process, out result.ExitCode));
            long created, exited, kernel, user;
            Check(GetProcessTimes(process.Process, out created, out exited, out kernel, out user));
            result.CpuMs = (kernel + user) / 10000.0;
            Check(QueryInformationJobObject(job, 9, out limits, (uint)Marshal.SizeOf(typeof(ExtendedLimits)), IntPtr.Zero));
            result.PeakProcessCommitBytes = limits.PeakProcess.ToUInt64();
            result.PeakJobCommitBytes = limits.PeakJob.ToUInt64();
            return result;
        } finally {
            if (process.Process != IntPtr.Zero) { TerminateProcess(process.Process, 125); CloseHandle(process.Process); }
            if (process.Thread != IntPtr.Zero) CloseHandle(process.Thread);
            if (job != IntPtr.Zero) CloseHandle(job);
            if (input != IntPtr.Zero) CloseHandle(input);
            if (output != IntPtr.Zero) CloseHandle(output);
            if (error != IntPtr.Zero) CloseHandle(error);
        }
    }
}
}
'@
}
