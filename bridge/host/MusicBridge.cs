using System;
using System.Collections.Generic;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.IO;
using System.IO.Pipes;
using System.IO.Ports;
using System.Linq;
using System.Net.WebSockets;
using System.Security.AccessControl;
using System.Security.Cryptography;
using System.Security.Principal;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Web.Script.Serialization;

// One owner of the USB port and MCP endpoint. Audio is restricted to CloudMusic's process tree.
class MusicBridge : IDisposable {
    static readonly UTF8Encoding Utf8 = new UTF8Encoding(false, true);
    readonly string root, portName, endpointFile;
    readonly bool offline;
    readonly CancellationTokenSource stop = new CancellationTokenSource();
    readonly object serialGate = new object(), stateGate = new object(), logGate = new object(), captureGate = new object();
    readonly SemaphoreSlim commandGate = new SemaphoreSlim(1,1), webSend = new SemaphoreSlim(1,1);
    readonly ConcurrentDictionary<string,TaskCompletionSource<Dictionary<string,object>>> rpc = new ConcurrentDictionary<string,TaskCompletionSource<Dictionary<string,object>>>();
    SerialPort serial;
    volatile Process capture;
    ClientWebSocket socket;
    volatile bool ready, desired, mcpConnected, captureReady, disposed, launching;
    volatile bool boardConnected;
    // Survive ResetStreamState: the PC player outlives the serial session.
    volatile bool pauseRequested, followBlocked;
    int linkFailed;
    volatile uint session;
    uint sequence;
    long sentFrames, capturedFrames, capturePeak, rpcId = 1000, lastBoardMs;
    string pendingCommand="resume";
    Dictionary<string,object> media = Obj("status","Unavailable"), board = Obj();
    string lastError = "";
    Dictionary<string,object> lastMusicTool = Obj();
    readonly Stopwatch uptime=Stopwatch.StartNew();
    long suppressAutoUntil, pendingUntil;
    int nonPlayingPolls;
    long nextLinkReport;
    int skippedLinkReports;
    string lastLinkFailure;
    Task reader;
    readonly AutoResetEvent hostAck = new AutoResetEvent(false);
    readonly AutoResetEvent baudAck = new AutoResetEvent(false);
    readonly AutoResetEvent statusAck = new AutoResetEvent(false);
    readonly LyricsTracker lyrics = new LyricsTracker();
    string knownTrack = "", knownSongId = "", knownQueueVersion = "";
    string coverTrack = "";
    string coverRetryTrack = "";
    uint coverSession,coverRetrySession;
    DateTime coverRetryAt = DateTime.MinValue;
    // The board's cover acknowledgments have no session ID. Keep one transfer
    // in flight, with its own track identity and bounded acknowledgment wait.
    sealed class CoverTransfer {
        internal uint Id;
        internal string Key;
        internal bool Begun, Ending;
        internal readonly TaskCompletionSource<bool> Ack =
            new TaskCompletionSource<bool>(TaskCreationOptions.RunContinuationsAsynchronously);
    }
    CoverTransfer transfer;

    static Dictionary<string,object> Obj(params object[] values) { var d=new Dictionary<string,object>(); for(int i=0;i<values.Length;i+=2)d[(string)values[i]]=values[i+1]; return d; }
    static string Json(object value) { return new JavaScriptSerializer { MaxJsonLength=262144 }.Serialize(value); }
    static Dictionary<string,object> Parse(string value) { if(value.Length>262144)throw new InvalidDataException("Message too large"); return new JavaScriptSerializer {MaxJsonLength=262144}.Deserialize<Dictionary<string,object>>(value); }
    static string Str(Dictionary<string,object> d,string key,string fallback="") { object x; return d!=null&&d.TryGetValue(key,out x)&&x!=null?Convert.ToString(x):fallback; }
    static Dictionary<string,object> Map(Dictionary<string,object> d,string key) { object x; return d.TryGetValue(key,out x)?x as Dictionary<string,object>:null; }
    static bool Bool(Dictionary<string,object> d,string key) { object x; return d!=null&&d.TryGetValue(key,out x)&&x is bool&&(bool)x; }
    static string Quote(string value) { return "\""+value.Replace("\\","\\\\").Replace("\"","\\\"")+"\""; }
    static string CleanText(string value,int maxBytes) { var s=new string((value??"").Where(c=>!char.IsControl(c)).ToArray()); while(Utf8.GetByteCount(s)>maxBytes)s=s.Substring(0,s.Length-(char.IsLowSurrogate(s[s.Length-1])?2:1)); return s; }
    void Log(string value) { lock(logGate)Console.Error.WriteLine(DateTimeOffset.Now.ToString("o")+" "+value); }
    void Error(string kind) { lock(stateGate)lastError=kind; Log(kind); }
    MusicBridge(string root,string port,string endpoint,bool offline) { this.root=root;portName=port;endpointFile=endpoint;this.offline=offline;session=(uint)(DateTimeOffset.UtcNow.ToUnixTimeSeconds()); }

    void LinkLost(string reason) {
        lock(serialGate) {
            if(boardConnected && (ready || launching || (desired && pendingCommand=="status")))
                RequestPlayerPause();
            boardConnected=false;ready=false;
            if(transfer!=null)transfer.Ack.TrySetResult(false);
            if(Interlocked.Exchange(ref linkFailed,1)!=0)return;
            // Reopening a missing port used to print the same exception every five seconds.
            if(lastLinkFailure==reason && uptime.ElapsedMilliseconds<nextLinkReport){skippedLinkReports++;return;}
            lastLinkFailure=reason;nextLinkReport=uptime.ElapsedMilliseconds+300000;
            Error(reason);
            ReportSkippedFailures();
        }
    }
    void ReportSkippedFailures() {
        if(skippedLinkReports!=0)Log("board_repeated_failures="+skippedLinkReports);
        skippedLinkReports=0;
    }
    void Write(string line) {
        if(line.Length>4200||line.IndexOf('\n')>=0||line.IndexOf('\r')>=0)throw new InvalidDataException("Invalid serial line");
        lock(serialGate) {
            try {if(serial==null||!serial.IsOpen)throw new IOException("Board disconnected");serial.Write(line+"\n");}
            catch(Exception e){LinkLost("serial_write_failed:"+e.GetType().Name);throw;}
        }
    }
    void OpenBoard() {
        var port=new SerialPort(portName,115200,Parity.None,8,StopBits.One) {Encoding=Utf8,NewLine="\n",DtrEnable=false,RtsEnable=false,ReadTimeout=250,WriteTimeout=1500};
        lock(serialGate)serial=port;
        port.Open();reader=Task.Run(()=>ReadBoard(port));
        // Probe both baud rates, allowing a host restart within the board's lease.
        bool detected=false, hostResponded=false;
        foreach(int speed in new[]{115200,921600}) {
            lock(serialGate)serial.BaudRate=speed;
            // A reset can leave a partial PCM line or the wrong baud rate.
            // Finish that line before probing and allow a lost acknowledgement.
            hostAck.Reset();
            for(int attempt=0; attempt<2 && !detected; attempt++) {
                Write("");Write("MUSIC_HOST 1");
                if(!hostAck.WaitOne(1200))continue;
                hostResponded=true;
                baudAck.Reset();
                Write("MUSIC_BAUD 921600");
                detected=baudAck.WaitOne(1200);
            }
            if(detected)break;
        }
        if(!hostResponded)throw new TimeoutException("Music firmware did not acknowledge host");
        if(!detected)throw new IOException("Music firmware did not acknowledge baud negotiation");
        Thread.Sleep(100); lock(serialGate)serial.BaudRate=921600;
        statusAck.Reset();Write("MUSIC_HOST 1");
        bool statusReady=false;
        for(int attempt=0; attempt<3 && !statusReady; attempt++) {
            Write("MUSIC_STATUS");
            statusReady=statusAck.WaitOne(750);
        }
        if(!statusReady)throw new IOException("Board status unavailable");
        lock(serialGate) {
            if(Volatile.Read(ref linkFailed)!=0)throw new IOException("Board disconnected");
            boardConnected=true;lastLinkFailure=null;ReportSkippedFailures();
        }
        Log("USB ready at 921600; original screen tools are proxied by this host");
    }
    void ReadBoard(SerialPort port) {
        // A baud change can leave a partial UTF-8 character. Discard only that
        // line instead of leaving invalid bytes in SerialPort's character reader.
        var bytes=new byte[4096]; var line=new byte[20000]; int length=0;
        try { while(!stop.IsCancellationRequested && ReferenceEquals(serial,port)) {
            int count; try {count=port.Read(bytes,0,bytes.Length);} catch(TimeoutException){continue;}
            for(int i=0;i<count;i++) {
                if(bytes[i]!='\n') {
                    if(length<line.Length)line[length]=bytes[i];
                    if(length<=line.Length)length++;
                    continue;
                }
                int size=length;length=0;
                if(size==0||size>line.Length)continue;
                string text;
                try {text=Utf8.GetString(line,0,size).TrimEnd('\r');} catch(DecoderFallbackException){continue;}
                lock(serialGate){if(ReferenceEquals(serial,port)&&Volatile.Read(ref linkFailed)==0)OnBoard(text);}
            }
        }}catch(Exception e){lock(serialGate){if(!stop.IsCancellationRequested&&ReferenceEquals(serial,port))LinkLost("serial_failed:"+e.GetType().Name);}}
    }
    // Called under serialGate, just like BeginStream/EndStream and PCM writes.
    void StreamReady(uint id) {
        if(id!=session||!boardConnected||!desired||ready)return;
        sequence=0;launching=true;ready=true;
        Interlocked.Exchange(ref lastBoardMs,uptime.ElapsedMilliseconds);
        Log("music_ready session="+id);
        string command=pendingCommand;
        Task.Run(()=>PlayWhenReady(id,command));
    }
    void RequestPlayerPause() {
        pauseRequested=true;
        followBlocked=true;
    }
    // Run under commandGate, never on the serial reader. A dead COM port must
    // not prevent the local player being paused or cause a reconnect to play it.
    async Task PauseInterruptedPlayer() {
        if(!pauseRequested||stop.IsCancellationRequested)return;
        for(int attempt=0;attempt<3&&!stop.IsCancellationRequested;attempt++) {
            try {
                await Media("pause");
                await Task.Delay(250);
                var current=await Media("status");
                string state=Str(current,"status");
                if(Bool(current,"ok")&&(state=="Paused"||state=="Stopped")) {
                    pauseRequested=false;
                    Log("music_pause_confirmed");
                    return;
                }
            }catch(Exception e){Error("pause_failed:"+e.GetType().Name);}
        }
        pauseRequested=false;
        Error("music_pause_unconfirmed");
    }
    void StreamEnded(uint id,string reason) {
        if(id!=session)return;
        if(reason=="host_timeout"){LinkLost("board_host_lease_expired");return;}
        if(!desired&&!ready)return;
        // "status" follows an already playing PC track, even before MUSIC_READY.
        bool deniedBeforePlayback=reason=="vip_required"&&!ready&&pendingCommand!="status";
        ClearStream();
        suppressAutoUntil=uptime.ElapsedMilliseconds+4000;
        Log("music_stopped session="+id+" reason="+reason);
        if(reason=="stopped"||deniedBeforePlayback)return;
        RequestPlayerPause();
        Task.Run(async()=>{
            await commandGate.WaitAsync();
            try {
                if(!desired)await PauseInterruptedPlayer();
            }catch(Exception e){Error("pause_failed:"+e.GetType().Name);}
            finally{commandGate.Release();}
        });
    }
    void BoardStatus(Dictionary<string,object> b) {
        uint id;
        int state;
        if(!uint.TryParse(Str(b,"session"),out id)||!int.TryParse(Str(b,"state"),out state))return;
        Interlocked.Exchange(ref lastBoardMs,uptime.ElapsedMilliseconds);
        lock(stateGate)board=b;
        if(boardConnected&&desired) {
            if(id>session || (ready&&id==0))LinkLost("board_session_reset");
            else if(b.ContainsKey("playback_allowed")&&!Bool(b,"playback_allowed"))
                StreamEnded(session,"vip_required");
            else if(id==session&&b.ContainsKey("active")&&b["active"] is bool&&
                    b.ContainsKey("pending")&&b["pending"] is bool) {
                if(Bool(b,"active"))StreamReady(id);
                else if(!Bool(b,"pending"))StreamEnded(id,"board_inactive");
            }
        }
        if(id>session)session=id;
        statusAck.Set();
    }
    void OnBoard(string line) {
        if(line=="MUSIC_HOST_OK 1"){hostAck.Set();return;}
        if(line=="MUSIC_BAUD_OK"){baudAck.Set();return;}
        if(line.StartsWith("MUSIC_READY ")) {uint id;if(uint.TryParse(line.Substring(12).Trim(),out id))StreamReady(id);return;}
        if(line.StartsWith("MUSIC_STATUS ")) {try{BoardStatus(Parse(line.Substring(13)));}catch(ArgumentException){}catch(InvalidOperationException){}return;}
        if(line=="MUSIC_HOST_EXPIRED"){LinkLost("board_host_lease_expired");return;}
        if(line.StartsWith("MUSIC_EVENT ")) {
            var parts=line.Split(' ');uint id;
            if(parts.Length>=3&&uint.TryParse(parts[2],out id))StreamEnded(id,parts[1]);
            return;
        }
        if(line.StartsWith("SCREEN_RPC_REPLY ")) {try {var response=Parse(line.Substring(17));TaskCompletionSource<Dictionary<string,object>> waiter;if(rpc.TryRemove(Str(response,"id"),out waiter))waiter.TrySetResult(response);}catch{}return;}
        if(line=="MUSIC_COVER_BEGIN_OK"){if(transfer!=null)transfer.Begun=true;return;}
        if(line=="MUSIC_COVER_OK"){if(transfer!=null&&transfer.Begun&&transfer.Ending)transfer.Ack.TrySetResult(true);return;}
        if(line.StartsWith("MUSIC_COVER_ERROR")&&transfer!=null)transfer.Ack.TrySetResult(false);
        if(line.StartsWith("MUSIC_ERROR ")||line.StartsWith("MUSIC_COVER_ERROR")||line.StartsWith("SCREEN_RPC_BUSY"))Error(line);
        // Never persist raw board logs, URLs, credentials, Wi-Fi details or conversation text.
    }
    async Task<Dictionary<string,object>> ScreenRpc(string name,Dictionary<string,object> args) {
        if(!boardConnected)throw new IOException("Board reconnecting");
        string id=Interlocked.Increment(ref rpcId).ToString();
        var tcs=new TaskCompletionSource<Dictionary<string,object>>(TaskCreationOptions.RunContinuationsAsynchronously);
        rpc[id]=tcs;
        try {Write("SCREEN_RPC "+Json(Obj("jsonrpc","2.0","id",id,"method","tools/call","params",Obj("name",name,"arguments",args??Obj()))));
            if(await Task.WhenAny(tcs.Task,Task.Delay(6000))!=tcs.Task)throw new TimeoutException("Board tool timeout");
            var response=await tcs.Task;object error;if(response.TryGetValue("error",out error))throw new InvalidOperationException(Json(error));return Map(response,"result");
        }finally{TaskCompletionSource<Dictionary<string,object>> ignored;rpc.TryRemove(id,out ignored);}
    }
    async Task<Dictionary<string,object>> Media(string arguments) {
        var start=new ProcessStartInfo(Path.Combine(root,"media","media.exe"),arguments) {UseShellExecute=false,CreateNoWindow=true,RedirectStandardOutput=true,RedirectStandardError=true,StandardOutputEncoding=Utf8,StandardErrorEncoding=Utf8};
        using(var process=Process.Start(start)) {
            var output=process.StandardOutput.ReadToEndAsync();var errors=process.StandardError.ReadToEndAsync();
            int timeout=arguments=="status"?3000:arguments=="status --cover"?6000:25000;
            if(!await Task.Run(()=>process.WaitForExit(timeout))){try{process.Kill();}catch{}throw new TimeoutException("Media helper timeout");}
            string text=await output;await errors;
            if(text.Length>262144)throw new InvalidDataException("Media response too large");
            var result=Parse(text.Trim());
            if(process.ExitCode!=0&&!result.ContainsKey("ok"))result["ok"]=false;
            return result;
        }
    }
    void ClearStream() {
        desired=false;ready=false;launching=false;nonPlayingPolls=0;pendingUntil=0;
        if(transfer!=null)transfer.Ack.TrySetResult(false);
    }
    bool PlaybackAllowed() {
        lock(stateGate)return Bool(board,"playback_allowed");
    }
    Dictionary<string,object> PlaybackDenied() {
        lock(stateGate) {
            object allowed;
            if(!boardConnected||!board.TryGetValue("playback_allowed",out allowed)||!(allowed is bool))
                return Obj("ok",false,"error","mode_unavailable","message","暂时无法确认板端模式，请检查连接和固件版本。");
        }
        return Obj("ok",false,"error","vip_required","message","仅贵宾可收听网易云音乐，请在待机时刷卡进入绿灯贵宾模式。");
    }
    // MusicCommand and OpenBoard share commandGate. Refresh the mode here so
    // a request just after an RFID wake need not wait for the next heartbeat.
    async Task<bool> RefreshPlaybackAccess() {
        statusAck.Reset();
        Write("MUSIC_STATUS");
        if(!await Task.Run(()=>statusAck.WaitOne(1500)))throw new TimeoutException("Board status unavailable");
        return boardConnected&&PlaybackAllowed();
    }
    bool BeginStream(string command) {
        lock(serialGate) {
            if(!boardConnected)throw new IOException("Board reconnecting");
            if(!PlaybackAllowed())return false;
            if(command=="status" && followBlocked)return false;
            if(command!="status")pauseRequested=followBlocked=false;
            ClearStream();desired=true;pendingCommand=command;
            session=Math.Max(session+1,(uint)DateTimeOffset.UtcNow.ToUnixTimeSeconds());
            pendingUntil=uptime.ElapsedMilliseconds+63000; // board allows 60s for voice turns
            sequence=0;lock(stateGate)lastError="";
            Write("MUSIC_START "+session);
            return true;
        }
    }
    void EndStream() {
        lock(serialGate) {
            bool was=desired||ready||launching;
            ClearStream();
            uint boardId;lock(stateGate)uint.TryParse(Str(board,"session"),out boardId);
            if(boardConnected&&(was||boardId==session))Write("MUSIC_STOP "+session);
        }
    }
    async Task PlayWhenReady(uint id,string command) {
        await commandGate.WaitAsync();
        try {
            if(id!=session||!desired||!ready||!boardConnected||stop.IsCancellationRequested)return;
            if(!PlaybackAllowed()){EndStream();return;}
            var result=await Media(command);
            if(id!=session||!desired||!ready||!boardConnected)return;
            if((command=="next"||command=="previous")&&Bool(result,"ok"))result=await Media("resume");
            if(id!=session||!desired||!ready||!boardConnected)return;
            if(command=="status" && Str(result,"status")!="Playing"){EndStream();return;}
            if(!Bool(result,"ok")){EndStream();Error("music_playback_not_confirmed");return;}
            RememberSelected(result);
            ObserveMedia(result);
            launching=false;Log("music_playback_started");
            PublishMusicView(result);
            QueueCover(result);
        }catch(Exception e){if(id==session){EndStream();Error("start_failed:"+e.GetType().Name);}}finally{if(id==session)launching=false;commandGate.Release();}
    }
    // Fetch and pace cover chunks outside commandGate. Serial order is checked
    // at each write so a pause, reconnect or track change can preempt a transfer.
    void QueueCover(Dictionary<string,object> info) {
        if(!Bool(info,"ok")||Str(info,"title").Length==0)return;
        string key=TrackKey(info);
        lock(serialGate) {
            if(!boardConnected||!ready||!desired||launching||transfer!=null||
                (coverSession==session&&coverTrack==key)||
                (coverRetrySession==session&&coverRetryTrack==key&&DateTime.UtcNow<coverRetryAt))return;
            coverRetryTrack=key;coverRetrySession=session;coverRetryAt=DateTime.UtcNow.AddSeconds(15);
            var current=transfer=new CoverTransfer{Id=session,Key=key};
            Task.Run(()=>SendCover(current,null));
        }
    }
    bool CoverCurrent(CoverTransfer current) {
        return transfer==current&&boardConnected&&ready&&desired&&current.Id==session&&
            !stop.IsCancellationRequested&&TrackKey(media)==current.Key;
    }
    bool CoverWrite(CoverTransfer current,string line,bool ending=false) {
        lock(serialGate) {
            if(!CoverCurrent(current)||current.Ack.Task.IsCompleted)return false;
            current.Ending=ending;
            Write(line);
            return true;
        }
    }
    async Task<bool> SendCover(CoverTransfer current,byte[] testPattern) {
        try {
            byte[] bytes=testPattern;
            if(bytes==null) {
                var info=await Media("status --cover");
                if(!Bool(info,"ok")||TrackKey(info)!=current.Key)return false;
                bytes=Convert.FromBase64String(Str(info,"cover_rgb565"));
            }
            if(bytes.Length!=18432||!CoverWrite(current,"MUSIC_COVER_BEGIN "+current.Id+" 18432"))return false;
            for(int offset=0;offset<bytes.Length;offset+=384) {
                if(!CoverWrite(current,"MUSIC_COVER_CHUNK "+current.Id+" "+offset+" "+Convert.ToBase64String(bytes,offset,384)))return false;
                await Task.Delay(30,stop.Token);
            }
            if(!CoverWrite(current,"MUSIC_COVER_END "+current.Id,true))return false;
            if(await Task.WhenAny(current.Ack.Task,Task.Delay(2000,stop.Token))!=current.Ack.Task){
                if(!stop.IsCancellationRequested)Error("cover_ack_timeout");
                return false;
            }
            lock(serialGate) {
                if(!current.Ack.Task.Result||!CoverCurrent(current))return false;
                if(testPattern==null){coverTrack=current.Key;coverSession=current.Id;}
                Log("cover_accepted");
                return true;
            }
        }catch(OperationCanceledException){return false;}
        catch(Exception e){Error("cover_unavailable:"+e.GetType().Name);return false;}
        finally{lock(serialGate){if(transfer==current)transfer=null;}}
    }
    static string TrackKey(Dictionary<string,object> info) {return Str(info,"title")+"\n"+Str(info,"artist")+(Str(info,"album").Length==0?"":"\n"+Str(info,"album"));}
    static int MediaDurationMs(Dictionary<string,object> info) {
        object value;
        if(!Bool(info,"ok")||!info.TryGetValue("duration",out value)||
            !(value is int||value is long||value is decimal||value is double))return 0;
        double seconds=Convert.ToDouble(value);
        return seconds>=1&&seconds<=86400?(int)Math.Round(seconds*1000):0;
    }
    static string TrackToken(string key) {using(var hash=SHA256.Create())return BitConverter.ToString(hash.ComputeHash(Utf8.GetBytes(key))).Replace("-","");}
    void RememberSelected(Dictionary<string,object> info) {
        var chosen=Map(info,"selected");long id;
        if(chosen!=null&&long.TryParse(Str(chosen,"id"),out id)&&id>0){knownTrack=TrackKey(info);knownSongId=id.ToString();knownQueueVersion=LocalTrackCatalog.Version();}
    }
    void ObserveMedia(Dictionary<string,object> info) {
        lock(serialGate) {
            if(TrackKey(media)!=TrackKey(info)) {
                if(transfer!=null)transfer.Ack.TrySetResult(false);
                coverTrack=coverRetryTrack="";
            }
            lock(stateGate)media=info;
        }
        int pid;int.TryParse(Str(info,"pid"),out pid);
        if(TrackKey(info)!=knownTrack || (knownSongId.Length>0 && knownQueueVersion!=LocalTrackCatalog.Version())){knownTrack="";knownSongId="";knownQueueVersion="";}
        long id=0;if(TrackKey(info)==knownTrack)long.TryParse(knownSongId,out id);
        // Windows supplies seconds. LyricsTracker prefers verified catalog duration
        // and only uses this bounded fallback when catalog metadata is missing.
        lyrics.Update(Bool(info,"ok")?pid:0,Str(info,"title"),Str(info,"artist"),Str(info,"status")=="Playing",id,MediaDurationMs(info),Str(info,"album"),knownQueueVersion);
    }
    // ObserveMedia invalidates old cover chunks before publishing a new track.
    void PublishMusicView(Dictionary<string,object> info) {
        if(!ready||!desired||!Bool(info,"ok")||Str(info,"title").Length==0)return;
        var lyric=lyrics.Snapshot();string key=TrackKey(info);
        int pid;int.TryParse(Str(info,"pid"),out pid);
        bool matches=lyric.TrackKey==LyricsTracker.KeyFor(pid,Str(info,"title"),Str(info,"artist"),Str(info,"album"));
        int position=matches?lyric.PositionMs:-1,duration=matches?lyric.DurationMs:0;
        if(duration>0&&position>duration)position=duration;
        string line=matches?lyric.Line:"正在获取歌词";
        if(string.IsNullOrEmpty(line))line=position<0?"正在同步歌词":"♪";
        Write("MUSIC_VIEW "+Json(Obj("session",session,"track",TrackToken(key),"title",CleanText(Str(info,"title"),240),"artist",CleanText(Str(info,"artist"),240),"lyric",CleanText(line,240),"position_ms",position,"duration_ms",duration,"clock",DateTime.Now.ToString("HH:mm"))));
    }
    async Task ViewLoop() {
        while(!stop.IsCancellationRequested){
            try{await commandGate.WaitAsync(stop.Token);try{Dictionary<string,object> info;lock(stateGate)info=media;PublishMusicView(info);}finally{commandGate.Release();}}
            catch(OperationCanceledException){}catch(Exception e){Error("music_view_failed:"+e.GetType().Name);}
            try{await Task.Delay(500,stop.Token);}catch(OperationCanceledException){}
        }
    }
    async Task<Dictionary<string,object>> MusicCommand(string name,Dictionary<string,object> args) {
        args=args??Obj(); await commandGate.WaitAsync();
        try {
            if(name=="get_state")return Snapshot();
            if(name=="get_volume")return Obj("ok",true,"volume",await ReadSpeakerVolume(),"min",0,"max",100);
            if(name=="set_volume")return await SetSpeakerVolume(RequireInteger(args,"volume",0,100));
            if(name=="adjust_volume") {int delta=RequireInteger(args,"delta",-100,100);int current=await ReadSpeakerVolume();return await SetSpeakerVolume(AdjustedVolume(current,delta));}
            if(name=="pause"){EndStream();lock(serialGate)suppressAutoUntil=uptime.ElapsedMilliseconds+3000;return await Media("pause");}
            if(!boardConnected)return Obj("ok",false,"error","Board disconnected; reconnecting automatically");
            string command;
            if(name=="play") {string query=Str(args,"query").Trim(),artist=Str(args,"artist").Trim();if(query.Length==0||query.Length>120||artist.Length>120||query.Any(char.IsControl)||artist.Any(char.IsControl))throw new ArgumentException("Provide a song name of 1-120 characters"); command="play --query "+Quote(query)+(artist.Length>0?" --artist "+Quote(artist):"");}
            else if(name=="resume"||name=="next"||name=="previous")command=name;
            else throw new ArgumentException("Unknown music command");
            if(!await RefreshPlaybackAccess())return PlaybackDenied();
            Dictionary<string,object> result;
            if(name=="play") {
                result=await Media("resolve"+command.Substring(4));
                if(!Bool(result,"ok"))return result;
                var chosen=Map(result,"selected");ulong songId;
                if(chosen==null||!ulong.TryParse(Str(chosen,"id"),out songId)||songId==0)throw new InvalidDataException("Invalid resolved song");
                command="play-id --id "+songId+" --title "+Quote(Str(chosen,"title"))+" --artist "+Quote(Str(chosen,"artist"));
                RememberSelected(result);
            }else result=Obj("ok",true);
            if(!boardConnected)throw new IOException("Board reconnecting");
            if(!PlaybackAllowed())return PlaybackDenied();
            EndStream();await Media("ensure");
            if(!boardConnected)throw new IOException("Board reconnecting");
            await Media("pause");
            if(!boardConnected)throw new IOException("Board reconnecting");
            if(capture==null||capture.HasExited)StartCapture();
            for(int i=0;i<30&&!captureReady;i++)await Task.Delay(100);
            if(!captureReady)throw new IOException("Music capture not ready");
            if(!BeginStream(command))return PlaybackDenied();
            result["boardPlayback"]="queued_after_voice_reply";
            result["message"]="音乐已排队，尚未开始播放。请简短告知用户“这就为你播放”，然后结束本轮回复。";
            return result;
        }finally{commandGate.Release();}
    }
    static int RequireInteger(Dictionary<string,object> args,string key,int min,int max) {
        object value;if(args==null||!args.TryGetValue(key,out value)||(!(value is int)&&!(value is long)))throw new ArgumentException(key+" must be an integer");
        long number=Convert.ToInt64(value);if(number<min||number>max)throw new ArgumentException(key+" must be "+min+"-"+max);return (int)number;
    }
    static int AdjustedVolume(int current,int delta) {return Math.Max(0,Math.Min(100,current+delta));}
    static int ExtractSpeakerVolume(Dictionary<string,object> device) {
        object content;if(device==null||Bool(device,"isError")||!device.TryGetValue("content",out content))throw new InvalidDataException("Board volume unavailable");
        var blocks=content as System.Collections.IEnumerable;if(blocks!=null)foreach(var item in blocks){var block=item as Dictionary<string,object>;if(Str(block,"type")=="text"){var state=Parse(Str(block,"text"));var speaker=Map(state,"audio_speaker");if(speaker!=null)return RequireInteger(speaker,"volume",0,100);}}
        throw new InvalidDataException("Board volume unavailable");
    }
    async Task<int> ReadSpeakerVolume() {return ExtractSpeakerVolume(await ScreenRpc("self.get_device_status",Obj()));}
    async Task<Dictionary<string,object>> SetSpeakerVolume(int volume) {
        var response=await ScreenRpc("self.audio_speaker.set_volume",Obj("volume",volume));
        if(response==null||Bool(response,"isError"))return Obj("ok",false,"error","Board rejected volume change");
        int actual=await ReadSpeakerVolume();var result=Obj("ok",actual==volume,"volume",actual,"min",0,"max",100,"muted",actual==0);
        if(actual!=volume)result["error"]="Board volume readback did not match requested value";
        return result;
    }
    async Task<Dictionary<string,object>> TestCover() {
        CoverTransfer current;
        lock(serialGate) {
            if(!ready||!desired)return Obj("ok",false,"error","Start music before testing cover colors");
            if(transfer!=null)return Obj("ok",false,"error","Cover transfer busy; retry shortly");
            current=transfer=new CoverTransfer{Id=session,Key=TrackKey(media)};
        }
        var bytes=new byte[18432];ushort[] colors={0xf800,0x07e0,0x001f,0xffff,0x8410,0x0000};
        for(int y=0;y<96;y++)for(int x=0;x<96;x++){ushort c=colors[(y/48)*3+x/32];int i=(y*96+x)*2;bytes[i]=(byte)c;bytes[i+1]=(byte)(c>>8);}
        if(!await SendCover(current,bytes))return Obj("ok",false,"error","Cover transfer interrupted or unconfirmed");
        return Obj("ok",true,"top","red green blue","bottom","white gray black");
    }
    Dictionary<string,object> Snapshot() {lock(stateGate)return Obj("ok",true,"mcpConnected",mcpConnected,"boardConnected",boardConnected,"reconnecting",!boardConnected,"port",portName,"desired",desired,"ready",ready,"captureReady",captureReady,"session",session,"sentFrames",Interlocked.Read(ref sentFrames),"capturedFrames",Interlocked.Read(ref capturedFrames),"capturePeak",Interlocked.Read(ref capturePeak),"media",media,"board",board,"lyrics",lyrics.Snapshot(),"lastError",lastError,"lastMusicTool",lastMusicTool);}
    void ResetStreamState() {
        lock(serialGate) {
            ClearStream();pendingCommand="status";
            session=Math.Max(session+1,(uint)DateTimeOffset.UtcNow.ToUnixTimeSeconds());sequence=0;
            coverTrack=coverRetryTrack="";coverSession=coverRetrySession=0;coverRetryAt=DateTime.MinValue;
        }
        knownTrack=knownSongId=knownQueueVersion="";
        lock(stateGate)board=Obj();
        foreach(var pair in rpc){TaskCompletionSource<Dictionary<string,object>> waiter;if(rpc.TryRemove(pair.Key,out waiter))waiter.TrySetException(new IOException("Board disconnected"));}
    }
    void CloseBoard() {
        SerialPort old;
        lock(serialGate){boardConnected=false;old=serial;serial=null;}
        // A reader belongs to its own port, so a closing reader cannot fault the
        // next connection. Dispose outside serialGate to allow that reader out.
        try{if(old!=null)old.Dispose();}catch{}
        try{if(reader!=null)reader.Wait(1500);}catch{}
        reader=null;
    }
    static bool ShouldFollowPlayer(bool connected,bool wanted,bool starting,bool captureOk,bool mediaOk,string playback,int boardState,bool allowed) {
        return connected&&!wanted&&!starting&&captureOk&&mediaOk&&playback=="Playing"&&boardState==3&&allowed;
    }
    bool PendingExpired() {
        return desired&&!ready&&pendingUntil!=0&&uptime.ElapsedMilliseconds>=pendingUntil;
    }
    bool PlayerEnded(string status) {
        // Ignore brief gaps when the player switches tracks or replaces its media session.
        if(!desired||!ready||launching||status=="Playing"){nonPlayingPolls=0;return false;}
        return status=="Paused"||++nonPlayingPolls>=2;
    }
    async Task BoardLoop() {
        int retry=0;
        while(!stop.IsCancellationRequested) {
            if(!boardConnected || Volatile.Read(ref linkFailed)!=0) {
                await commandGate.WaitAsync();
                try {
                    await PauseInterruptedPlayer();
                    CloseBoard();ResetStreamState();
                    if(stop.IsCancellationRequested)break;
                    Interlocked.Exchange(ref linkFailed,0);
                    OpenBoard();retry=0;
                    lock(stateGate)lastError="";
                    // Poll will fetch current media. Never replay a stale play,
                    // next or resume command from before the disconnect.
                }catch(Exception e){LinkLost("board_waiting:"+e.GetType().Name);CloseBoard();retry++;}
                finally{commandGate.Release();}
                try{await Task.Delay(boardConnected?100:Math.Min(5000,1000+retry*500),stop.Token);}catch(OperationCanceledException){}
                continue;
            }
            try {
                if(uptime.ElapsedMilliseconds-Interlocked.Read(ref lastBoardMs)>(ready?3000:8000))LinkLost("board_heartbeat_lost");
                else lock(serialGate) {
                    if(PendingExpired()){
                        EndStream();suppressAutoUntil=uptime.ElapsedMilliseconds+4000;Error("music_start_timeout");
                    }
                    Write("MUSIC_HOST 1");Write("MUSIC_STATUS");
                }
            }catch(Exception e){LinkLost("heartbeat_failed:"+e.GetType().Name);}
            // The board abandons an active session after 500 ms with no PCM.
            // When waiting for READY, query often enough to recover a lost event.
            try{await Task.Delay(desired&&!ready?200:1000,stop.Token);}catch(OperationCanceledException){}
        }
    }
    async Task Poll() {
        while(!stop.IsCancellationRequested) {
            await commandGate.WaitAsync();
            try {
                Dictionary<string,object> info;
                try{info=await Media("status");}
                catch(Exception e){Error("media_status_failed:"+e.GetType().Name);info=Obj("ok",false,"status","Unavailable");}
                string status=Bool(info,"ok")?Str(info,"status"):"Unavailable";
                lock(serialGate)if(PlayerEnded(status))EndStream();
                ObserveMedia(info);
                PublishMusicView(info);
                if(status=="Playing")QueueCover(info);
                if(capture==null||capture.HasExited)StartCapture();
                int boardState;lock(stateGate)int.TryParse(Str(board,"state"),out boardState);
                lock(serialGate) {
                    if(!pauseRequested && boardConnected && !desired && (status=="Paused"||status=="Stopped"))
                        followBlocked=false;
                    bool allowed=!followBlocked&&PlaybackAllowed()&&uptime.ElapsedMilliseconds>=suppressAutoUntil;
                    if(ShouldFollowPlayer(boardConnected,desired,launching,captureReady,Bool(info,"ok"),status,boardState,allowed))
                        BeginStream("status");
                }
            } catch(Exception e){Error("poll_failed:"+e.GetType().Name);}finally{commandGate.Release();}
            try{await Task.Delay(1000,stop.Token);}catch(OperationCanceledException){}
        }
    }
    void StartCapture() {lock(captureGate){
        if(capture!=null&&!capture.HasExited)return;
        var candidates=Process.GetProcessesByName("cloudmusic").OrderBy(p=>{try{return p.StartTime;}catch{return DateTime.MaxValue;}}).ToArray();
        if(candidates.Length==0)return;
        int pid=candidates[0].Id;foreach(var p in candidates)p.Dispose();
        captureReady=false;
        capture=Process.Start(new ProcessStartInfo(Path.Combine(root,"audio","MusicCapture.exe"),"--pid "+pid){UseShellExecute=false,CreateNoWindow=true,RedirectStandardOutput=true,RedirectStandardError=true});
        var current=capture;
        Task.Run(async()=>{
            string text;
            while((text=await current.StandardError.ReadLineAsync())!=null){
                if(text.StartsWith("CAPTURE_READY"))lock(captureGate){
                    if(!ReferenceEquals(capture,current)||current.HasExited)return;
                    captureReady=true;
                }
                if(text.StartsWith("CAPTURE_ERROR")||text.StartsWith("CAPTURE_READY"))Log("capture "+text);
            }
        });
        Task.Run(()=>CaptureLoop(current));
    }}
    void CaptureLoop(Process process) {
        try { var input=process.StandardOutput.BaseStream;var frame=new byte[960];
            while(!stop.IsCancellationRequested){int offset=0;while(offset<frame.Length){int n=input.Read(frame,offset,frame.Length-offset);if(n==0)return;offset+=n;}
                Interlocked.Increment(ref capturedFrames);int peak=0;for(int i=0;i<frame.Length;i+=2){int value=(short)(frame[i]|frame[i+1]<<8);peak=Math.Max(peak,Math.Abs(value));}Interlocked.Exchange(ref capturePeak,peak);
                // Drain live PCM even while offline; never accumulate old audio.
                lock(serialGate)if(boardConnected&&ready&&desired&&ReferenceEquals(capture,process)){
                    uint seq=sequence++;
                    try{Write("MUSIC_PCM "+session+" "+seq+" "+Convert.ToBase64String(frame));Interlocked.Increment(ref sentFrames);}catch{}
                }
            }
        }catch(Exception e){if(!stop.IsCancellationRequested)Error("capture_failed:"+e.GetType().Name);}finally{lock(captureGate)if(ReferenceEquals(capture,process))captureReady=false;}
    }
    static object Schema(Dictionary<string,object> props,string[] required=null) { return Obj("type","object","properties",props,"required",required??new string[0],"additionalProperties",false); }
    static object Tool(string name,string description,object schema) {return Obj("name",name,"description",description,"inputSchema",schema);}
    static object[] Tools() {
        var empty=Schema(Obj());var text=Obj("type","string","maxLength",120);
        const string vipHint="仅贵宾可用。调用工具确认权限，若返回 vip_required 则提示用户刷卡进入绿灯贵宾模式。失败时请说明原因，不要改用其他曲库。";
        var emotions="neutral happy laughing funny sad angry crying loving embarrassed surprised shocked thinking winking cool relaxed delicious kissy confident sleepy silly confused".Split(' ');
        return new object[]{
            Tool("self.music.play","用户说放歌、播放音乐或点歌时优先用电脑网易云音乐，通过USB传给小智喇叭。歌名不明确时先询问，歌手可选。找不到或有歧义时向用户说明，不替换歌手或版本。成功后简短回复，音乐会等本轮语音结束再开始。"+vipHint,Schema(Obj("query",text,"artist",text),new[]{"query"})),
            Tool("self.music.pause","暂停网易云和板端音乐。",empty),Tool("self.music.resume","仅在用户要求继续或恢复播放时使用。若提到了歌名，请调用 self.music.play 点歌。续播等待当前语音回复结束。"+vipHint,empty),
            Tool("self.music.next","切换网易云播放列表下一首并播放。"+vipHint,empty),Tool("self.music.previous","切换网易云播放列表上一首并播放。"+vipHint,empty),Tool("self.music.get_state","读取音乐歌曲、播放状态和板端串流状态。",empty),
            Tool("self.music.get_volume","读取板载喇叭当前音量，整数0到100，0为静音。音乐和语音回复共用此音量。",empty),
            Tool("self.music.set_volume","将板载喇叭音量设置为指定整数0到100，例如音量调到50传volume=50。0为静音，100为最大；影响音乐和语音回复，不改变电脑音量。成功返回实际读回音量，不会自动恢复暂停的音乐。",Schema(Obj("volume",Obj("type","integer","minimum",0,"maximum",100)),new[]{"volume"})),
            Tool("self.music.adjust_volume","调大或调小板载喇叭音量，先读取实际音量再加delta，自动限制到0到100。用户只说大声一点/小声一点时用+10/-10；明确增减值时按该值。影响音乐和语音回复，不会自动恢复暂停的音乐。",Schema(Obj("delta",Obj("type","integer","minimum",-100,"maximum",100)),new[]{"delta"})),
            Tool("self.screen.set_emotion","显示指定情绪颜文字，下一次正常对话自动恢复情绪更新。",Schema(Obj("emotion",Obj("type","string","enum",emotions)),new[]{"emotion"})),
            Tool("self.screen.show_text","显示屏幕文字，最多512 UTF-8字节；可选emotion。",Schema(Obj("text",Obj("type","string","maxLength",512),"emotion",Obj("type","string","maxLength",24)),new[]{"text"})),
            Tool("self.screen.get_state","读取屏幕表情、文字和尺寸。",empty)
        };
    }
    string LoadEndpoint() {
        string hex=File.ReadAllText(endpointFile).Trim();if(hex.Length%2!=0||hex.Length>20000)throw new InvalidDataException("Invalid protected endpoint");
        byte[] protectedBytes=new byte[hex.Length/2];for(int i=0;i<protectedBytes.Length;i++)protectedBytes[i]=Convert.ToByte(hex.Substring(i*2,2),16);
        byte[] bytes=ProtectedData.Unprotect(protectedBytes,null,DataProtectionScope.CurrentUser);
        try{string endpoint=Encoding.Unicode.GetString(bytes);Uri uri;if(!Uri.TryCreate(endpoint,UriKind.Absolute,out uri)||uri.Scheme!="wss"||uri.Host!="api.xiaozhi.me"||uri.AbsolutePath!="/mcp/"||!uri.Query.StartsWith("?token="))throw new InvalidDataException("Unexpected endpoint");return endpoint;}finally{Array.Clear(bytes,0,bytes.Length);}
    }
    async Task SendWeb(ClientWebSocket ws,object value) {byte[] bytes=Utf8.GetBytes(Json(value));await webSend.WaitAsync();try{if(ws.State==WebSocketState.Open)await ws.SendAsync(new ArraySegment<byte>(bytes),WebSocketMessageType.Text,true,stop.Token);}finally{webSend.Release();}}
    async Task HandleMcp(ClientWebSocket ws,string text) {
        object id=null;
        try {
            var request=Parse(text);if(!request.TryGetValue("id",out id))return;
            string method=Str(request,"method");object result;
            if(Str(request,"jsonrpc")!="2.0")throw new ArgumentException("Invalid JSON-RPC version");
            if(method=="initialize")result=Obj("protocolVersion","2024-11-05","capabilities",Obj("tools",Obj()),"serverInfo",Obj("name","prechin-music-screen","version","1.1.0"));
            else if(method=="ping")result=Obj();
            else if(method=="tools/list"){var listed=Tools();result=Obj("tools",listed);Log("MCP tools listed: "+listed.Length);}
            else if(method=="tools/call") {
                var p=Map(request,"params");string name=Str(p,"name");var args=p==null?Obj():Map(p,"arguments");
                if(name.StartsWith("self.music.")){var r=await MusicCommand(name.Substring(11),args);lock(stateGate)lastMusicTool=Obj("tool",name,"query",CleanText(Str(args,"query"),120),"artist",CleanText(Str(args,"artist"),120),"ok",Bool(r,"ok"),"error",CleanText(Str(r,"error"),240),"volume",Str(r,"volume"));result=Obj("content",new[]{Obj("type","text","text",Json(r))},"isError",r.ContainsKey("ok")&&!Bool(r,"ok"));Log("tool="+name+" ok="+(!r.ContainsKey("ok")||Bool(r,"ok")));}
                else if(name=="self.screen.set_emotion"||name=="self.screen.show_text"||name=="self.screen.get_state")result=await ScreenRpc(name,args);
                else throw new ArgumentException("Unknown tool");
            }else{await SendWeb(ws,Obj("jsonrpc","2.0","id",id,"error",Obj("code",-32601,"message","Method not found")));return;}
            await SendWeb(ws,Obj("jsonrpc","2.0","id",id,"result",result));
        }catch(Exception e){Log("MCP request failed:"+e.GetType().Name);try{SendWeb(ws,Obj("jsonrpc","2.0","id",id,"error",Obj("code",-32602,"message","Request failed: "+e.GetType().Name))).GetAwaiter().GetResult();}catch{}}
    }
    async Task McpLoop() {
        string endpoint=LoadEndpoint();int delay=2000;
        while(!stop.IsCancellationRequested) {
            // Let the board yield its standalone endpoint before registering tools.
            if(!boardConnected) {
                try{await Task.Delay(300,stop.Token);}catch(OperationCanceledException){return;}
                continue;
            }
            using(var ws=new ClientWebSocket()) {
                socket=ws;ws.Options.KeepAliveInterval=TimeSpan.FromSeconds(20);
                try {await ws.ConnectAsync(new Uri(endpoint),stop.Token);mcpConnected=true;delay=2000;Log("MCP connected");
                    var buffer=new byte[8192];
                    while(ws.State==WebSocketState.Open&&!stop.IsCancellationRequested) {
                        using(var message=new MemoryStream()) {WebSocketReceiveResult r;do{r=await ws.ReceiveAsync(new ArraySegment<byte>(buffer),stop.Token);if(r.MessageType!=WebSocketMessageType.Text)throw new InvalidDataException("Expected text");message.Write(buffer,0,r.Count);if(message.Length>32768)throw new InvalidDataException("Message too large");}while(!r.EndOfMessage);
                            // Sequential tool dispatch bounds work and keeps per-connection replies isolated.
                            await HandleMcp(ws,Utf8.GetString(message.ToArray()));
                        }
                    }
                }catch(Exception e){if(!stop.IsCancellationRequested)Log("MCP reconnect:"+e.GetType().Name);}finally{mcpConnected=false;socket=null;}
            }
            try{await Task.Delay(delay,stop.Token);}catch(OperationCanceledException){}delay=Math.Min(delay*2,30000);
        }
    }
    async Task HandleLocal(NamedPipeServerStream pipe) {
        using(pipe)using(var input=new StreamReader(pipe,Utf8,false,4096,true))using(var output=new StreamWriter(pipe,Utf8,4096,true){AutoFlush=true}) {
            try {var line=await input.ReadLineAsync();if(line==null||line.Length>4096)throw new ArgumentException("Invalid local command");var request=Parse(line);string method=Str(request,"method");object result;
                if(method=="status")result=Snapshot();
                else if(method=="shutdown"){result=Obj("ok",true);stop.Cancel();}
                else if(method=="screen.test_cover")result=await TestCover();
                else if(method=="speaker.volume")result=await MusicCommand("set_volume",Map(request,"arguments"));
                else if(method.StartsWith("music."))result=await MusicCommand(method.Substring(6),Map(request,"arguments"));
                else if(method.StartsWith("self.screen."))result=await ScreenRpc(method,Map(request,"arguments"));
                else throw new ArgumentException("Unknown local command");
                await output.WriteLineAsync(Json(result));
            }catch(Exception e){try{output.WriteLine(Json(Obj("ok",false,"error",e.GetType().Name)));}catch{}}
        }
    }
    void PipeLoop() {
        var security=new PipeSecurity();security.SetAccessRuleProtection(true,false);security.AddAccessRule(new PipeAccessRule(WindowsIdentity.GetCurrent().User,PipeAccessRights.FullControl,AccessControlType.Allow));
        while(!stop.IsCancellationRequested){try {var pipe=new NamedPipeServerStream("XiaozhiMusicBridge",PipeDirection.InOut,2,PipeTransmissionMode.Byte,PipeOptions.Asynchronous,8192,8192,security);pipe.WaitForConnection();Task.Run(()=>HandleLocal(pipe));}catch(Exception e){if(!stop.IsCancellationRequested)Error("pipe_failed:"+e.GetType().Name);}}
    }
    void Run() {
        if(!offline)LoadEndpoint();Task.Run((Action)PipeLoop);Task.Run((Func<Task>)BoardLoop);Task.Run((Func<Task>)Poll);Task.Run((Func<Task>)ViewLoop);
        if(!offline)Task.Run((Func<Task>)McpLoop);
        Console.CancelKeyPress+=(s,e)=>{e.Cancel=true;stop.Cancel();};
        while(!stop.IsCancellationRequested)Thread.Sleep(200);
    }
    public void Dispose() {
        lock(serialGate){if(disposed)return;disposed=true;ClearStream();}
        try{Media("pause").Wait(3000);}catch{}
        try{Write("MUSIC_STOP "+session);Write("MUSIC_HOST 0");Write("MUSIC_BAUD 115200");Thread.Sleep(150);}catch{}
        stop.Cancel();try{if(capture!=null&&!capture.HasExited)capture.Kill();}catch{}
        lyrics.Dispose();
        try{if(socket!=null)socket.Abort();}catch{}try{if(serial!=null)serial.Dispose();}catch{}
        Log("Bridge stopped; board standalone MCP restored");
    }
    static void SelfTest() {
        int n=0;Action<bool> check=b=>{if(!b)throw new Exception("Self-test "+n);n++;};
        check(Tools().Length==12);check(CleanText("a\nb",20)=="ab");check(Utf8.GetByteCount(CleanText("中文测试",6))==6);
        check(Str(Parse(Json(Obj("title","歌名","ok",true))),"title")=="歌名");check(Bool(Obj("ok",true),"ok"));check(!Bool(Obj("ok","true"),"ok"));
        check(Convert.ToBase64String(new byte[960]).Length==1280);check(Quote("a\"b")=="\"a\\\"b\"");
        check(RequireInteger(Parse("{\"volume\":0}"),"volume",0,100)==0);check(RequireInteger(Parse("{\"volume\":100}"),"volume",0,100)==100);
        foreach(var value in new object[]{-1,101,50.5,"50",true,null,2147483648L}){bool rejected=false;try{RequireInteger(Obj("volume",value),"volume",0,100);}catch(ArgumentException){rejected=true;}check(rejected);}
        check(AdjustedVolume(95,10)==100);check(AdjustedVolume(5,-10)==0);check(AdjustedVolume(50,-10)==40);
        check(ExtractSpeakerVolume(Obj("content",new[]{Obj("type","text","text","{\"audio_speaker\":{\"volume\":0}}")},"isError",false))==0);
        foreach(var device in new[]{Obj("content",new[]{Obj("type","text","text","{}")}),Obj("isError",true)}){bool rejected=false;try{ExtractSpeakerVolume(device);}catch(InvalidDataException){rejected=true;}check(rejected);}
        check(TrackToken("a\nb").Length==64);check(TrackToken("a\nb")!=TrackToken("ab\n"));
        check(MediaDurationMs(Parse("{\"ok\":true,\"duration\":132.5}"))==132500);
        check(MediaDurationMs(Obj("ok",true,"duration",86400))==86400000);
        foreach(object bad in new object[]{null,"3",0,-4,true,86400.1,double.NaN,double.PositiveInfinity})
            check(MediaDurationMs(Obj("ok",true,"duration",bad))==0);
        check(MediaDurationMs(Obj("ok",false,"duration",15))==0);
        check(ShouldFollowPlayer(true,false,false,true,true,"Playing",3,true));
        check(!ShouldFollowPlayer(false,false,false,true,true,"Playing",3,true));
        check(!ShouldFollowPlayer(true,false,false,true,true,"Paused",3,true));
        check(!ShouldFollowPlayer(true,false,false,true,true,"Stopped",3,true));
        check(!ShouldFollowPlayer(true,false,false,true,true,"Playing",2,true)); // provisioning
        check(!ShouldFollowPlayer(true,false,false,true,true,"Playing",6,true)); // voice reply
        check(!ShouldFollowPlayer(true,true,false,true,true,"Playing",3,true));
        check(!ShouldFollowPlayer(true,false,true,true,true,"Playing",3,true));
        check(!ShouldFollowPlayer(true,false,false,false,true,"Playing",3,true));
        check(!ShouldFollowPlayer(true,false,false,true,false,"Playing",3,true));
        check(!ShouldFollowPlayer(true,false,false,true,true,"Playing",3,false)); // wake pause
        var reconnect=new MusicBridge("","COM7","",true);
        // Hold dispatch until the session has been invalidated. No simulated
        // status event below can launch a real media helper or touch the port.
        reconnect.commandGate.Wait();
        try {
            reconnect.boardConnected=reconnect.ready=reconnect.desired=true;
            reconnect.launching=true;reconnect.pendingCommand="next";reconnect.sequence=42;
            reconnect.coverTrack="old";reconnect.coverSession=reconnect.session;
            reconnect.knownTrack="old";reconnect.knownSongId="123";
            uint oldSession=reconnect.session;
            var pending=new TaskCompletionSource<Dictionary<string,object>>();reconnect.rpc["123"]=pending;
            reconnect.OnBoard("MUSIC_HOST_OK 0");reconnect.OnBoard("MUSIC_BAUD_OK_BAD");
            check(!reconnect.hostAck.WaitOne(0)&&!reconnect.baudAck.WaitOne(0));
            reconnect.OnBoard("MUSIC_HOST_OK 1");reconnect.OnBoard("MUSIC_BAUD_OK");
            check(reconnect.hostAck.WaitOne(0)&&reconnect.baudAck.WaitOne(0));
            reconnect.LinkLost("self_test_disconnect");
            check(!reconnect.boardConnected&&!reconnect.ready&&!reconnect.stop.IsCancellationRequested);
            check(reconnect.pauseRequested&&reconnect.followBlocked);
            reconnect.linkFailed=0;reconnect.LinkLost("self_test_disconnect");
            check(reconnect.skippedLinkReports==1);
            reconnect.ResetStreamState();
            check(reconnect.pauseRequested&&reconnect.followBlocked);
            check(!reconnect.desired&&!reconnect.launching&&reconnect.sequence==0&&reconnect.session>oldSession);
            check(reconnect.pendingCommand=="status"&&reconnect.coverTrack==""&&reconnect.coverSession==0);
            check(reconnect.knownSongId==""&&reconnect.board.Count==0);
            check(pending.Task.IsFaulted&&pending.Task.Exception.InnerException is IOException&&reconnect.rpc.Count==0);
            reconnect.OnBoard("MUSIC_READY "+oldSession);
            check(!reconnect.ready); // delayed old-port readiness cannot resume a session
            reconnect.boardConnected=true;reconnect.desired=true;reconnect.linkFailed=0;
            reconnect.OnBoard("MUSIC_STATUS {\"session\":0,\"state\":3}");
            check(reconnect.boardConnected); // in-flight old status before READY
            uint currentId=reconnect.session;
            reconnect.pendingUntil=-1;
            check(reconnect.PendingExpired());
            reconnect.BoardStatus(Obj("session",currentId,"state",3,"pending",true,"active",false));
            check(reconnect.desired&&!reconnect.ready);
            reconnect.BoardStatus(Obj("session",currentId,"state",3,"pending",false,"active",true));
            check(reconnect.ready&&reconnect.launching&&!reconnect.PendingExpired());
            reconnect.sequence=7;
            reconnect.OnBoard("MUSIC_READY "+currentId);
            check(reconnect.sequence==7);
            reconnect.OnBoard("MUSIC_EVENT wake_pause "+oldSession);
            check(reconnect.desired&&reconnect.ready);
            check(!reconnect.PlayerEnded("Paused"));
            reconnect.launching=false;
            check(!reconnect.PlayerEnded("Unavailable"));
            check(!reconnect.PlayerEnded("Playing"));
            check(!reconnect.PlayerEnded("Stopped"));
            check(reconnect.PlayerEnded("Unavailable"));
            check(reconnect.PlayerEnded("Paused"));
            var cover=reconnect.transfer=new CoverTransfer{Id=currentId,Key=TrackKey(reconnect.media)};
            check(reconnect.CoverCurrent(cover));
            reconnect.OnBoard("MUSIC_COVER_OK");
            check(!cover.Ack.Task.IsCompleted);
            reconnect.OnBoard("MUSIC_COVER_BEGIN_OK");
            cover.Ending=true;
            reconnect.OnBoard("MUSIC_COVER_OK");
            check(cover.Ack.Task.Result);
            cover=reconnect.transfer=new CoverTransfer{Id=currentId,Key="other"};
            check(!reconnect.CoverCurrent(cover));
            reconnect.OnBoard("MUSIC_COVER_ERROR incomplete");
            check(!cover.Ack.Task.Result);
            reconnect.BoardStatus(Obj("session",currentId,"state",3,"pending",false,"active",false));
            check(!reconnect.ready&&!reconnect.desired&&!reconnect.launching);
            reconnect.OnBoard("MUSIC_READY "+currentId);
            check(!reconnect.ready);
            reconnect.ready=reconnect.desired=true;
            reconnect.OnBoard("MUSIC_STATUS {\"session\":0,\"state\":1}");
            check(!reconnect.boardConnected&&reconnect.linkFailed==1&&!reconnect.stop.IsCancellationRequested);
            reconnect.ResetStreamState();reconnect.boardConnected=true;reconnect.linkFailed=0;
            reconnect.OnBoard("MUSIC_EVENT host_timeout "+reconnect.session);
            check(!reconnect.boardConnected&&!reconnect.stop.IsCancellationRequested);
        } finally {
            // A self-test owns no hardware/player; do not invoke production Dispose
            // (which intentionally pauses the user player on explicit shutdown).
            reconnect.stop.Cancel();reconnect.ClearStream();reconnect.commandGate.Release();reconnect.lyrics.Dispose();
            reconnect.baudAck.Dispose();reconnect.statusAck.Dispose();
        }
        Console.WriteLine("PASS "+n+" host protocol checks; "+LyricsTracker.RunSelfTests()+" lyrics/clock checks");
    }
    static int Main(string[] args) {
        try {
            if(args.Contains("--self-test")){SelfTest();return 0;}
            if(args.Length>=2&&args[0]=="--command") {using(var pipe=new NamedPipeClientStream(".","XiaozhiMusicBridge",PipeDirection.InOut)){pipe.Connect(3000);using(var writer=new StreamWriter(pipe,Utf8,4096,true){AutoFlush=true})using(var reader=new StreamReader(pipe,Utf8)){writer.WriteLine(args[1]);Console.OutputEncoding=Utf8;Console.WriteLine(reader.ReadLine());}}return 0;}
            string root=Directory.GetParent(AppDomain.CurrentDomain.BaseDirectory.TrimEnd(Path.DirectorySeparatorChar)).FullName;
            string port="COM7",endpoint=Path.Combine(root,"local","endpoint.dpapi");
            for(int i=0;i<args.Length;i++){if(args[i]=="--port"&&i+1<args.Length)port=args[++i];else if(args[i]=="--endpoint-file"&&i+1<args.Length)endpoint=args[++i];}
            using(var mutex=new Mutex(false,"Local\\XiaozhiMusicBridgeOwner")){if(!mutex.WaitOne(0))throw new InvalidOperationException("Bridge already running");try{using(var bridge=new MusicBridge(root,port,endpoint,args.Contains("--offline")))bridge.Run();}finally{mutex.ReleaseMutex();}}
            return 0;
        }catch(Exception e){Console.Error.WriteLine("FAILED: "+e.GetType().Name+" "+(e is IOException?"Check board/port and music firmware":"See local setup instructions"));return 1;}
    }
}
