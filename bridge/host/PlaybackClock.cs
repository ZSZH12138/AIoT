using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Threading;

// Read-only numeric clock discovery; no injection, text reads, memory dumps or writes.
// Algorithm reference and license: THIRD-PARTY-NOTICES.txt.
internal sealed class PlaybackClock : IDisposable {
    const long ScanBytes = 256L * 1024 * 1024, TotalBytes = 512L * 1024 * 1024;
    const int BlockSize = 1024 * 1024, MaxCandidates = 500000;
    [StructLayout(LayoutKind.Sequential)]
    struct MemoryInfo {
        public IntPtr BaseAddress, AllocationBase;
        public uint AllocationProtect;
        public UIntPtr RegionSize;
        public uint State, Protect, Type;
    }
    [DllImport("kernel32.dll", SetLastError=true)] static extern IntPtr OpenProcess(uint access, bool inherit, int pid);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr process);
    [DllImport("kernel32.dll")] static extern bool IsWow64Process(IntPtr process, out bool wow64);
    [DllImport("kernel32.dll")] static extern UIntPtr VirtualQueryEx(IntPtr process, IntPtr address, out MemoryInfo info, UIntPtr length);
    [DllImport("kernel32.dll")] static extern bool ReadProcessMemory(IntPtr process, IntPtr address, byte[] data, UIntPtr length, out UIntPtr read);
    [DllImport("kernel32.dll")] static extern bool GetExitCodeProcess(IntPtr process, out uint code);
    sealed class Candidate { public long Address, Tick; public int Value; }
    internal sealed class ReadHealth {
        int failures;
        public bool Observe(bool consistent) {
            failures=consistent?0:failures+1;
            return failures<4;
        }
        public void Reset() { failures=0; }
    }
    IntPtr handle;
    readonly int duration;
    List<long> addresses = new List<long>();
    readonly byte[] sampleBytes = new byte[4];
    readonly ReadHealth readHealth = new ReadHealth();
    long lastMotionTick;
    int lastValue = -1;
    public bool Ready { get { return addresses.Count >= 2; } }
    public string Diagnostic { get; private set; }

    public PlaybackClock(int pid, int durationMs) {
        if (IntPtr.Size != 8 || durationMs < 1000 || durationMs > 86400000) throw new ArgumentException("Invalid clock target");
        duration = durationMs;
        using (var process = Process.GetProcessById(pid)) {
            if (!String.Equals(process.ProcessName,"cloudmusic",StringComparison.OrdinalIgnoreCase)) throw new ArgumentException("Unexpected player process");
            handle = OpenProcess(0x410,false,pid);
            bool wow;
            if (handle == IntPtr.Zero || !IsWow64Process(handle,out wow) || wow || process.HasExited) {
                Dispose(); throw new InvalidOperationException("Read-only native player access unavailable");
            }
        }
    }
    static long Tick() { return Stopwatch.GetTimestamp(); }
    static double Ms(long ticks) { return ticks * 1000.0 / Stopwatch.Frequency; }
    bool Region(long at, out MemoryInfo info) { return VirtualQueryEx(handle,new IntPtr(at),out info,new UIntPtr((uint)Marshal.SizeOf(typeof(MemoryInfo)))).ToUInt64()!=0; }
    static bool Readable(MemoryInfo info) {
        if (info.State!=0x1000 || info.Type!=0x20000 || (info.Protect&0x100)!=0) return false;
        uint p=info.Protect&0xff; return p==2 || p==4 || p==8 || p==0x20 || p==0x40 || p==0x80;
    }
    static bool Covers(MemoryInfo info,long at,int length) {
        long start=info.BaseAddress.ToInt64(); ulong size=info.RegionSize.ToUInt64();
        return start>=0 && at>=start && (ulong)(at-start)<=size && (ulong)length<=size-(ulong)(at-start);
    }
    int Read(long at,byte[] data,int length,ref long budget) {
        if (length<=0 || length>data.Length || budget>TotalBytes-length) return 0;
        budget+=length; UIntPtr actual;
        if (!ReadProcessMemory(handle,new IntPtr(at),data,new UIntPtr((uint)length),out actual)) return 0;
        return actual.ToUInt64()<=(ulong)length ? (int)actual.ToUInt64() : 0;
    }
    static int Number(byte[] data,int offset) { return data[offset]|(data[offset+1]<<8)|(data[offset+2]<<16)|(data[offset+3]<<24); }
    bool Alive() { uint code;return handle!=IntPtr.Zero && GetExitCodeProcess(handle,out code) && code==259; }
    public bool Discover(Func<bool> cancelled) {
        addresses.Clear(); lastValue=-1;readHealth.Reset();
        var timer=Stopwatch.StartNew();
        var regions=new List<MemoryInfo>(); var guarded=new HashSet<long>();
        // Exclude whole guarded allocations (thread stacks), not just their guard pages.
        long cursor=0;
        while(timer.ElapsedMilliseconds<4000 && !cancelled() && regions.Count<100000) {
            MemoryInfo info;if(!Region(cursor,out info))break;
            long start=info.BaseAddress.ToInt64();ulong size=info.RegionSize.ToUInt64();
            if(start<0 || size==0 || size>(ulong)(long.MaxValue-start))break;
            long end=start+(long)size;if(end<=cursor)break;
            if((info.Protect&0x100)!=0)guarded.Add(info.AllocationBase.ToInt64());
            if(Readable(info))regions.Add(info);
            cursor=end;
        }
        long requested=0,initial=0,at=0;int regionIndex=0,passes=0,found=0,bestCount=0;
        bool truncated=false;
        var buffer=new byte[BlockSize];var candidates=new List<Candidate>();
        Action<string> report=reason=>Diagnostic=String.Format("result={0};scanBytes={1};readBytes={2};candidates={3};survivors={4};passes={5};aliases={6};truncated={7};elapsedMs={8}",reason,initial,requested,found,candidates.Count,passes,bestCount,truncated,timer.ElapsedMilliseconds);
        // Scan in 64 MiB windows. Keep surviving numeric candidates across windows:
        // a persistent player clock and a newly allocated lyric clock may be far apart.
        while(passes<4 && regionIndex<regions.Count && initial<ScanBytes) {
            if(cancelled() || timer.ElapsedMilliseconds>=16500 || requested>=TotalBytes){report("cancelled_or_limit");return false;}
            long passStart=initial;
            while(regionIndex<regions.Count && initial-passStart<64L*1024*1024 && initial<ScanBytes && candidates.Count<MaxCandidates) {
                if(cancelled() || timer.ElapsedMilliseconds>=16500){report("cancelled_or_limit");return false;}
                MemoryInfo region=regions[regionIndex];
                if(guarded.Contains(region.AllocationBase.ToInt64())){regionIndex++;at=0;continue;}
                long start=region.BaseAddress.ToInt64(),end=start+(long)region.RegionSize.ToUInt64();
                if(at<start)at=start;
                if(at>=end){regionIndex++;at=0;continue;}
                int length=(int)Math.Min(Math.Min((long)BlockSize,end-at),Math.Min(ScanBytes-initial,64L*1024*1024-(initial-passStart)));
                initial+=length;int n=Read(at,buffer,length,ref requested);long tick=Tick();
                for(int i=(int)((4-(at&3))&3);i<=n-4;i+=4) {
                    int value=Number(buffer,i);
                    if(value>=1000 && value<=duration) {
                        candidates.Add(new Candidate{Address=at+i,Value=value,Tick=tick});found++;
                        if(candidates.Count>=MaxCandidates){truncated=true;break;}
                    }
                }
                at+=length;
            }
            passes++;candidates.Sort((a,b)=>a.Address.CompareTo(b.Address));
            int rounds=0;
            for(int round=0;round<3 && candidates.Count>0;round++) {
                for(int wait=0;wait<9 && !cancelled();wait++)Thread.Sleep(100);
                if(cancelled() || timer.ElapsedMilliseconds>=20000){report("cancelled_or_limit");return false;}
                var next=new List<Candidate>();long loaded=-1,pageTick=0;int bytes=0;
                foreach(var c in candidates) {
                    if(cancelled() || timer.ElapsedMilliseconds>=20000){report("cancelled_or_limit");return false;}
                    long page=c.Address&~4095L;
                    if(page!=loaded) {
                        loaded=page;bytes=0;MemoryInfo info;
                        if(Region(page,out info)&&Readable(info)&&Covers(info,page,4096))bytes=Read(page,buffer,4096,ref requested);
                        pageTick=Tick();
                    }
                    int offset=(int)(c.Address-page);if(offset>bytes-4)continue;
                    int value=Number(buffer,offset);double elapsed=Ms(pageTick-c.Tick);
                    if(value>=1 && value<=duration && value>c.Value && Math.Abs(value-(double)c.Value-elapsed)<=Math.Max(250,elapsed*.08))
                        next.Add(new Candidate{Address=c.Address,Value=value,Tick=pageTick});
                }
                candidates=next;rounds++;
            }
            if(cancelled() || !Alive()){report("cancelled_or_exited");return false;}
            if(rounds!=3)continue;
            long now=Tick();foreach(var c in candidates){c.Value+=(int)Math.Round(Ms(now-c.Tick));c.Tick=now;}
            candidates.Sort((a,b)=>a.Value.CompareTo(b.Value));
            int bestStart=-1,secondCount=0;bestCount=0;
            for(int i=0;i<candidates.Count;) {
                int end=i+1;while(end<candidates.Count && candidates[end].Value-candidates[i].Value<=180)end++;
                int count=end-i;if(count>bestCount){secondCount=bestCount;bestCount=count;bestStart=i;}else secondCount=Math.Max(secondCount,count);i=end;
            }
            if(bestCount<2 || secondCount==bestCount)continue;
            for(int i=bestStart;i<bestStart+bestCount && addresses.Count<32;i++)addresses.Add(candidates[i].Address);
            lastMotionTick=Tick();report("found");return true;
        }
        report("no_consensus");return false;
    }
    // Unique largest cluster; isolated invalid/stale aliases cannot decide the clock.
    internal static int Consensus(IList<int> values,int durationMs,out List<int> accepted) {
        var sorted=new List<int>();foreach(int value in values)if(value>=0 && value<=durationMs)sorted.Add(value);
        sorted.Sort();accepted=new List<int>();int best=0,runner=0,start=-1;
        for(int i=0;i<sorted.Count;) {
            int end=i+1;while(end<sorted.Count && sorted[end]-sorted[i]<=250)end++;
            int count=end-i;if(count>best){runner=best;best=count;start=i;}else runner=Math.Max(runner,count);i=end;
        }
        if(best<2 || best==runner)return -1;
        for(int i=start;i<start+best;i++)accepted.Add(sorted[i]);
        return sorted[start+best/2];
    }
    public int ReadPosition(bool playing) {
        if(!Ready || !Alive()){addresses.Clear();return -1;}
        var values=new List<int>();var validAddresses=new List<long>();long requested=0;
        foreach(long at in addresses) {
            MemoryInfo info;if(!Region(at,out info)||!Readable(info)||!Covers(info,at,4)||Read(at,sampleBytes,4,ref requested)!=4)continue;
            int value=Number(sampleBytes,0);if(value<0 || value>duration)continue;
            values.Add(value);validAddresses.Add(at);
        }
        List<int> accepted;int result=Consensus(values,duration,out accepted);
        if(result<0) {
            // A seek can occur between the two reads. Hide the current line, but
            // retry these addresses before paying for another discovery scan.
            if(!readHealth.Observe(false))addresses.Clear();
            return -1;
        }
        readHealth.Observe(true);
        // Keep the actual agreeing aliases. A reused stack slot or old-song clock is removed.
        var keep=new List<long>();for(int i=0;i<values.Count;i++)if(accepted.Contains(values[i]))keep.Add(validAddresses[i]);addresses=keep;
        long now=Tick();if(result!=lastValue || !playing)lastMotionTick=now;
        if(playing && Ms(now-lastMotionTick)>2500){addresses.Clear();return -1;}
        lastValue=result;return result;
    }
    public void Dispose() { if(handle!=IntPtr.Zero){CloseHandle(handle);handle=IntPtr.Zero;}addresses.Clear(); }
}
