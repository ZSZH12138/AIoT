using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Net;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using System.Web.Script.Serialization;

public sealed class LyricsSnapshot {
    public string TrackKey = "", Line = "", State = "idle", Diagnostic = "";
    public string IdentitySource = "", Album = "";
    public long SongId;
    public int PositionMs = -1, DurationMs;
    internal LyricsSnapshot Copy() { return (LyricsSnapshot)MemberwiseClone(); }
}

// Update/Snapshot never do network or process I/O. One worker owns every clock handle.
public sealed class LyricsTracker : IDisposable {
    sealed class Request {
        public int Pid, Generation, Duration;
        public long SongId;
        public string Key, Title, Artist, Album, SongIdQueueVersion;
        public bool Playing;
        public DateTime Updated;
        public Request Copy() { return (Request)MemberwiseClone(); }
    }
    internal sealed class TimedLine { public int Ms, Order; public string Text; }
    internal sealed class ProgressReadout {
        int last=-1;long observedAt;
        public int Observe(int position,bool clockReady,long nowMs) {
            if(position>=0){last=position;observedAt=nowMs;return position;}
            // Keep the last confirmed value through a brief inconsistent read.
            // Never extrapolate, or carry it across a lost clock/new song.
            if(clockReady && last>=0 && nowMs>=observedAt && nowMs-observedAt<=750)return last;
            last=-1;return -1;
        }
    }
    internal sealed class Song {
        public long Id; public int Duration;
        public string IdentitySource="", Album="";
        public List<TimedLine> Lines;
        public bool LyricsUnavailable;
        public DateTime RetryLyricsAt;
    }
    internal sealed class FetchFailure : Exception {
        public readonly string Reason;
        public FetchFailure(string reason) { Reason=reason; }
    }
    readonly object gate = new object();
    readonly AutoResetEvent changed = new AutoResetEvent(false);
    readonly Task worker;
    volatile bool disposed;
    int generation;
    Request request;
    LyricsSnapshot snapshot = new LyricsSnapshot();
    string clockDiagnostic="",fetchStage="none";
    readonly Dictionary<string,Song> cache = new Dictionary<string,Song>();
    readonly Queue<string> cacheOrder = new Queue<string>();
    static readonly Regex Stamp = new Regex(@"\[(\d{1,3}):(\d{1,2})(?:[.:](\d{1,3}))?\]",RegexOptions.Compiled);
    static readonly Regex Offset = new Regex(@"\[offset:([+-]?\d+)\]",RegexOptions.IgnoreCase|RegexOptions.Compiled);

    public LyricsTracker() {
        // This csc-built legacy-target application cannot use SystemDefault
        // reliably on the installed runtime. Require TLS 1.2; retain normal
        // certificate validation and never enable legacy SSL/TLS fallbacks.
        ServicePointManager.SecurityProtocol=SecurityProtocolType.Tls12;
        worker=Task.Run((Action)Loop);
    }
    public static string KeyFor(int pid,string title,string artist,string album="") {
        using(var hash=SHA256.Create()) {
            byte[] data=hash.ComputeHash(Encoding.UTF8.GetBytes((title??"")+"\n"+(artist??"")+(String.IsNullOrEmpty(album)?"":"\n"+album)));
            return pid.ToString(CultureInfo.InvariantCulture)+":"+BitConverter.ToString(data,0,12).Replace("-","");
        }
    }
    public void Update(int pid,string title,string artist,bool playing,long knownSongId=0,int knownDurationMs=0,string album="",string knownQueueVersion="") {
        if(disposed)return;
        title=title??"";artist=artist??"";album=album??"";
        if(title.Length>512 || artist.Length>512 || album.Length>512 || knownSongId<0 || knownSongId>999999999999999L) {pid=0;title="";artist="";album="";knownSongId=0;}
        knownDurationMs=knownDurationMs>=1000 && knownDurationMs<=86400000 ? knownDurationMs : 0;
        string key=pid>0 && title.Length>0 ? KeyFor(pid,title,artist,album) : "";
        lock(gate) {
            bool different=request==null || request.Key!=key || request.SongId!=knownSongId || request.SongIdQueueVersion!=knownQueueVersion;
            if(different) {
                generation++;
                request=new Request{Pid=pid,Key=key,Title=title,Artist=artist,Album=album,SongId=knownSongId,SongIdQueueVersion=knownQueueVersion,Duration=knownDurationMs,Generation=generation};
                snapshot=new LyricsSnapshot{TrackKey=key,SongId=knownSongId,DurationMs=knownDurationMs,State=key.Length==0?"idle":"loading",Line=key.Length==0?"":"正在获取歌词"};
            }
            request.Playing=playing;request.Updated=DateTime.UtcNow;
            if(knownDurationMs>0)request.Duration=knownDurationMs;
        }
        changed.Set();
    }
    public LyricsSnapshot Snapshot() {
        lock(gate) {
            var result=snapshot.Copy();
            if(request!=null && DateTime.UtcNow-request.Updated>TimeSpan.FromSeconds(5)) {
                result.PositionMs=-1;result.State="stale";result.Line="等待播放器状态";
            }
            return result;
        }
    }
    Request Current() {lock(gate)return request==null?null:request.Copy();}
    bool Cancelled(Request r,bool requirePlaying) {
        if(disposed)return true;
        lock(gate)return request==null || request.Generation!=r.Generation || (requirePlaying&&!request.Playing);
    }
    internal static bool SameGeneration(int active,int attempted) { return active==attempted; }
    void Publish(Request r,Song song,int position,string state) {
        string line;
        if(song==null)line=state=="unavailable"?"暂时无法获取歌词":"正在获取歌词";
        else if(song.LyricsUnavailable)line="暂时无法获取歌词";
        else if(song.Lines.Count==0)line="暂无歌词";
        else if(position<0)line="正在同步歌词";
        else {line=At(song.Lines,position,song.Duration);if(String.IsNullOrEmpty(line))line="音乐间奏";}
        lock(gate) {
            if(request!=null && SameGeneration(request.Generation,r.Generation))
                snapshot=new LyricsSnapshot{TrackKey=r.Key,SongId=song==null?r.SongId:song.Id,DurationMs=song==null?r.Duration:song.Duration,PositionMs=position,Line=line,State=state,Diagnostic=clockDiagnostic,IdentitySource=song==null?"":song.IdentitySource,Album=song==null?r.Album:song.Album};
        }
    }
    void Loop() {
        PlaybackClock clock=null;Song song=null;int current=-1;
        var readout=new ProgressReadout();var elapsed=Stopwatch.StartNew();
        DateTime nextNetwork=DateTime.MinValue,nextScan=DateTime.MinValue;
        DateTime nextQueueCheck=DateTime.MinValue;string queueVersion=LocalTrackCatalog.Version();
        try {
            while(!disposed) {
                // A rebuilt queue may replace a track with another version that
                // has identical SMTC title/artist. Invalidate all cached identity
                // and clock state before reusing it, even without a title change.
                if(DateTime.UtcNow>=nextQueueCheck) {
                    nextQueueCheck=DateTime.UtcNow.AddSeconds(1);
                    string version=LocalTrackCatalog.Version();
                    if(version!=queueVersion){queueVersion=version;cache.Clear();cacheOrder.Clear();current=-1;}
                }
                Request r=Current();
                if(r==null || r.Key.Length==0) {
                    if(clock!=null){clock.Dispose();clock=null;}song=null;current=-1;
                    changed.WaitOne(250);continue;
                }
                if(current!=r.Generation) {
                    if(clock!=null){clock.Dispose();clock=null;}song=null;current=r.Generation;
                    readout=new ProgressReadout();
                    nextNetwork=nextScan=DateTime.MinValue;clockDiagnostic="";
                    Publish(r,null,-1,"loading");
                }
                if(song==null && DateTime.UtcNow>=nextNetwork) {
                    nextNetwork=DateTime.UtcNow.AddSeconds(30);
                    try {
                        string cacheKey=r.Key+"\n"+r.SongId+"\n"+queueVersion;
                        if(!cache.TryGetValue(cacheKey,out song)) {
                            song=FetchSong(r);
                            if(Cancelled(r,false)){song=null;continue;}
                            if(LocalTrackCatalog.Version()!=queueVersion){song=null;nextQueueCheck=DateTime.MinValue;continue;}
                            if(cache.Count>=8){cache.Remove(cacheOrder.Dequeue());}
                            cache[cacheKey]=song;cacheOrder.Enqueue(cacheKey);
                        }
                    } catch(Exception e) { song=null;clockDiagnostic=FetchDiagnostic(fetchStage,e);Publish(r,null,-1,"unavailable"); }
                }
                if(Cancelled(r,false))continue;
                if(song==null){changed.WaitOne(250);continue;}
                // Retry network lyrics while paused so a slow request cannot
                // interrupt an already-running playback clock.
                if(song.LyricsUnavailable && !r.Playing && DateTime.UtcNow>=song.RetryLyricsAt) {
                    try {LoadLyrics(r,song);}
                    catch(OperationCanceledException) {continue;}
                    if(Cancelled(r,false))continue;
                }
                if(clock==null && r.Playing && song.Duration>0 && DateTime.UtcNow>=nextScan) {
                    nextScan=DateTime.UtcNow.AddSeconds(30);
                    Publish(r,song,-1,"syncing");
                    try {
                        clock=new PlaybackClock(r.Pid,song.Duration);
                        bool found=clock.Discover(()=>Cancelled(r,true));clockDiagnostic=clock.Diagnostic;
                        if(!found) {clock.Dispose();clock=null;}
                    } catch(Exception e) {clockDiagnostic="clock_error="+e.GetType().Name;if(clock!=null)clock.Dispose();clock=null;}
                }
                if(Cancelled(r,false))continue;
                int position=-1;
                try {if(clock!=null)position=clock.ReadPosition(r.Playing);}catch{position=-1;}
                if(clock!=null && !clock.Ready){clock.Dispose();clock=null;}
                position=readout.Observe(position,clock!=null && clock.Ready,elapsed.ElapsedMilliseconds);
                Publish(r,song,position,position>=0?(song.Lines.Count==0?"no_lyrics":"ready"):"syncing");
                changed.WaitOne(250);
            }
        } finally {if(clock!=null)clock.Dispose();}
    }
    Dictionary<string,object> Get(string path,Request r) {
        if(Cancelled(r,false))throw new OperationCanceledException();
        var http=(HttpWebRequest)WebRequest.Create("https://music.163.com"+path);
        http.Method="GET";http.Referer="https://music.163.com/";http.UserAgent="MusicBridge/1.2";
        http.Timeout=5000;http.ReadWriteTimeout=5000;http.AllowAutoRedirect=false;
        http.AutomaticDecompression=DecompressionMethods.GZip|DecompressionMethods.Deflate;
        using(var cancellation=new Timer(_=>{if(Cancelled(r,false))try{http.Abort();}catch{}},null,200,200))
        using(var response=(HttpWebResponse)http.GetResponse()) {
            if(response.StatusCode!=HttpStatusCode.OK)throw new FetchFailure("http_"+(int)response.StatusCode);
            if(response.ContentLength>1024*1024)throw new FetchFailure("response_too_large");
            using(var input=response.GetResponseStream())using(var bytes=new MemoryStream()) {
                byte[] buffer=new byte[8192];int n;
                while((n=input.Read(buffer,0,buffer.Length))>0) {
                    if(Cancelled(r,false))throw new OperationCanceledException();
                    if(bytes.Length+n>1024*1024)throw new FetchFailure("response_too_large");bytes.Write(buffer,0,n);
                }
                var result=new JavaScriptSerializer{MaxJsonLength=1024*1024}.Deserialize<Dictionary<string,object>>(Encoding.UTF8.GetString(bytes.ToArray()));
                if(Int(result,"code")!=200)throw new FetchFailure("service_code_"+Int(result,"code"));return result;
            }
        }
    }
    internal static string FetchDiagnostic(string stage,Exception error) {
        // Never include Exception.Message, URL, response body or song text.
        if(stage!="identity" && stage!="search" && stage!="detail" && stage!="lyrics")stage="none";
        string result="fetch_stage="+stage+";error="+error.GetType().Name;
        var data=error as FetchFailure;if(data!=null)result+=";reason="+data.Reason;
        var web=error as WebException;
        if(web!=null) {
            result+=";web_status="+web.Status;
            var response=web.Response as HttpWebResponse;
            if(response!=null)result+=";http_status="+(int)response.StatusCode;
        }
        if(error.InnerException!=null)result+=";inner="+error.InnerException.GetType().Name;
        return result;
    }
    static Dictionary<string,object> Map(Dictionary<string,object> d,string key) {object x;return d!=null&&d.TryGetValue(key,out x)?x as Dictionary<string,object>:null;}
    static IEnumerable Items(Dictionary<string,object> d,string key) {object x;return d!=null&&d.TryGetValue(key,out x)&&x is IEnumerable ? (IEnumerable)x : new object[0];}
    static string Text(Dictionary<string,object> d,string key) {object x;return d!=null&&d.TryGetValue(key,out x)&&x is string?(string)x:"";}
    static long Int(Dictionary<string,object> d,string key) {object x;long v;return d!=null&&d.TryGetValue(key,out x)&&x!=null&&Int64.TryParse(Convert.ToString(x,CultureInfo.InvariantCulture),NumberStyles.Integer,CultureInfo.InvariantCulture,out v)?v:0;}
    internal static string Normalize(string text) {
        var result=new StringBuilder();foreach(char c in (text??"").Normalize(NormalizationForm.FormKC))if(!Char.IsWhiteSpace(c)&&!Char.IsPunctuation(c))result.Append(Char.ToLowerInvariant(c));return result.ToString();
    }
    internal static bool Exact(string expectedTitle,string expectedArtist,string title,IList<string> artists) {
        if(Normalize(expectedTitle)!=Normalize(title) || artists==null || artists.Count==0)return false;
        string artist=Normalize(expectedArtist);
        if(artist.Length==0)return false;
        // NetEase SMTC may expose only the primary artist for a collaboration.
        // Accept that complete name, or the complete ordered artist list. Never
        // match a substring/secondary contributor or relax the song/version title.
        // FetchSong still requires one unique candidate and rechecks its details.
        return artist==Normalize(artists[0]) || artist==Normalize(String.Join(" / ",artists));
    }
    static List<string> Artists(Dictionary<string,object> song) {
        var list=new List<string>();string key=song.ContainsKey("ar")?"ar":"artists";
        foreach(object a in Items(song,key)){var item=a as Dictionary<string,object>;if(item!=null)list.Add(Text(item,"name"));}return list;
    }
    Song FetchSong(Request r) {
        long id=LocalTrackCatalog.ValidSelectedId(r.SongId,r.SongIdQueueVersion,LocalTrackCatalog.Version());
        string album=r.Album,identitySource=id>0?"selected_id":"search";
        if(id==0) {
            fetchStage="identity";
            var local=LocalTrackCatalog.Find(r.Title,r.Artist,album);
            if(local!=null && local.Ambiguous)throw new FetchFailure("local_queue_ambiguous");
            if(local!=null){id=local.Id;album=local.Album;identitySource="local_queue_id";}
        }
        if(id==0) {
            fetchStage="search";
            var response=Get("/api/search/get/web?s="+Uri.EscapeDataString(r.Title+" "+r.Artist)+"&type=1&limit=20&offset=0",r);
            var result=Map(response,"result");int matches=0;
            foreach(object item in Items(result,"songs")) {
                var candidate=item as Dictionary<string,object>;if(candidate==null)continue;
                if(Exact(r.Title,r.Artist,Text(candidate,"name"),Artists(candidate)) && LocalTrackCatalog.AlbumMatches(album,Text(Map(candidate,"album")??Map(candidate,"al"),"name"))) {id=Int(candidate,"id");matches++;}
            }
            if(matches!=1 || id<=0)throw new FetchFailure("exact_match_count_"+matches);
        }
        fetchStage="detail";
        var detail=Get("/api/song/detail?ids=%5B"+id.ToString(CultureInfo.InvariantCulture)+"%5D",r);
        Dictionary<string,object> selected=null;
        foreach(object item in Items(detail,"songs")) {
            var candidate=item as Dictionary<string,object>;
            if(candidate!=null && Int(candidate,"id")==id && Exact(r.Title,r.Artist,Text(candidate,"name"),Artists(candidate)) && LocalTrackCatalog.AlbumMatches(album,Text(Map(candidate,"album")??Map(candidate,"al"),"name")))selected=candidate;
        }
        if(selected==null)throw new FetchFailure("identity_mismatch");
        long duration=Int(selected,"duration");if(duration<=0)duration=Int(selected,"dt");
        if(duration<1000 || duration>86400000)duration=r.Duration;
        if(duration<1000 || duration>86400000)throw new FetchFailure("duration_unavailable");
        var song=new Song{Id=id,Duration=(int)duration,Lines=new List<TimedLine>(),IdentitySource=identitySource,Album=Text(Map(selected,"album")??Map(selected,"al"),"name")};
        LoadLyrics(r,song);
        return song;
    }
    void LoadLyrics(Request r,Song song) {
        fetchStage="lyrics";
        LoadLyricsResult(song,()=> {
            var lyrics=Get("/api/song/lyric?id="+song.Id.ToString(CultureInfo.InvariantCulture)+"&lv=-1&kv=-1&tv=-1",r);
            return PreferredLyrics(Text(Map(lyrics,"lrc"),"lyric"),Text(Map(lyrics,"tlyric"),"lyric"));
        },e=>clockDiagnostic=FetchDiagnostic("lyrics",e));
    }
    internal static void LoadLyricsResult(Song song,Func<List<TimedLine>> fetch,Action<Exception> report) {
        song.RetryLyricsAt=DateTime.UtcNow.AddSeconds(30);
        try {
            song.Lines=fetch();
            song.LyricsUnavailable=false;
        } catch(OperationCanceledException) {throw;}
        catch(Exception e) {
            // A failed lyrics request must not discard the verified song duration:
            // its playback clock and progress bar remain usable independently.
            song.LyricsUnavailable=true;
            report(e);
        }
    }
    internal static List<TimedLine> PreferredLyrics(string original,string translated) {
        var lines=ParseLrc(original);
        var translations=ParseLrc(translated);
        if(lines.Count==0)return translations;
        // Preserve instrumental markers and original timing; prefer Chinese
        // translations only when their timestamps match the current verse.
        foreach(var line in lines) {
            if(line.Text.Length==0)continue;
            TimedLine match=null;int distance=251;
            foreach(var translation in translations) {
                int delta=Math.Abs(translation.Ms-line.Ms);
                if(delta<distance && translation.Text.Length>0){distance=delta;match=translation;}
            }
            if(match!=null)line.Text=match.Text;
        }
        return lines;
    }
    internal static List<TimedLine> ParseLrc(string text) {
        var lines=new List<TimedLine>();if(String.IsNullOrEmpty(text)||text.Length>512000)return lines;
        long offset=0;Match offsetMatch=Offset.Match(text);if(offsetMatch.Success)Int64.TryParse(offsetMatch.Groups[1].Value,out offset);
        offset=Math.Max(-86400000,Math.Min(86400000,offset));int order=0;
        foreach(string raw in text.Split('\n')) {
            MatchCollection stamps=Stamp.Matches(raw);if(stamps.Count==0)continue;
            string value=Stamp.Replace(raw,"").Trim();
            var clean=new StringBuilder();foreach(char c in value)if(!Char.IsControl(c))clean.Append(c);value=clean.ToString();
            if(value.Length>1024)value=value.Substring(0,1024);
            foreach(Match stamp in stamps) {
                int minute=Int32.Parse(stamp.Groups[1].Value),second=Int32.Parse(stamp.Groups[2].Value);if(second>=60)continue;
                string fraction=stamp.Groups[3].Value;int ms=fraction.Length==0?0:Int32.Parse(fraction.PadRight(3,'0'));
                // LRC positive offset advances lyrics relative to the audio clock.
                long at=(minute*60L+second)*1000+ms-offset;if(at<0)at=0;if(at>86400000)continue;
                lines.Add(new TimedLine{Ms=(int)at,Text=value,Order=order++});if(lines.Count>=10000)break;
            }
            if(lines.Count>=10000)break;
        }
        lines.Sort((a,b)=>a.Ms==b.Ms?a.Order.CompareTo(b.Order):a.Ms.CompareTo(b.Ms));
        var unique=new List<TimedLine>();
        foreach(var line in lines) {
            if(unique.Count>0 && unique[unique.Count-1].Ms==line.Ms)unique[unique.Count-1]=line;else unique.Add(line);
        }
        return unique;
    }
    internal static string At(List<TimedLine> lines,int position,int duration) {
        if(position<0 || position>duration || lines.Count==0)return "";
        int low=0,high=lines.Count-1,chosen=-1;
        while(low<=high){int mid=low+(high-low)/2;if(lines[mid].Ms<=position){chosen=mid;low=mid+1;}else high=mid-1;}
        return chosen<0?"":lines[chosen].Text;
    }
    public static int RunSelfTests() { return LyricsTests.Run(); }
    public void Dispose() { if(disposed)return;disposed=true;changed.Set();try{worker.Wait(1500);}catch{} /* Worker owns its handles until cancellation has unwound. */ }
}
