using System;
using System.Collections.Generic;

internal static class LyricsTests {
    public static int Run() {
        int count=0;Action<bool> check=value=>{count++;if(!value)throw new Exception("Lyrics check "+count+" failed");};
        var lines=LyricsTracker.ParseLrc("[offset:100]\n[00:01.20][00:03.456]alpha\n[00:02]beta\n[00:04.000]\n[00:05]old\n[00:05]new\n[00:61]bad\n[ar:metadata]");
        check(lines.Count==5);
        check(lines[0].Ms==1100 && lines[2].Ms==3356);
        check(LyricsTracker.At(lines,1099,10000)=="");
        check(LyricsTracker.At(lines,1100,10000)=="alpha");
        check(LyricsTracker.At(lines,2200,10000)=="beta");
        check(LyricsTracker.At(lines,3400,10000)=="alpha");
        check(LyricsTracker.At(lines,4200,10000)=="");
        check(LyricsTracker.At(lines,5000,10000)=="new");
        check(LyricsTracker.At(lines,1200,10000)=="alpha"); // backwards seek
        check(LyricsTracker.At(lines,-1,10000)=="" && LyricsTracker.At(lines,10001,10000)=="");
        check(LyricsTracker.ParseLrc("[offset:-250]\n[00:01]late")[0].Ms==1250);
        check(LyricsTracker.ParseLrc("[offset:500]\n[00:00.100]early")[0].Ms==0);
        check(LyricsTracker.ParseLrc("[00:01]a\t\rb")[0].Text=="ab");
        check(LyricsTracker.ParseLrc("no timestamp").Count==0);
        check(LyricsTracker.Exact("迷星叫(Anime ver.)","MyGO!!!!!","迷星叫（Anime ver.）",new[]{"MyGO!!!!!"}));
        check(!LyricsTracker.Exact("Song","Artist","Song (Live)",new[]{"Artist"}));
        check(!LyricsTracker.Exact("Song","Artist","Song",new[]{"Other"}));
        check(LyricsTracker.Exact("Song","A / B","Song",new[]{"A","B"}));
        check(LyricsTracker.Exact("Song","A","Song",new[]{"A","B"}));
        check(!LyricsTracker.Exact("Song","","Song",new[]{"A"}));
        const string wellerman="The Wellerman (feat. Anthony Vincent, Jonathan Young, PelleK & NateWantsToBattle)";
        var collaborators=new[]{"Caleb Hyles","Anthony Vincent","Jonathan Young","PelleK","NateWantsToBattle"};
        check(LyricsTracker.Exact(wellerman,"Caleb Hyles",wellerman,collaborators));
        check(LyricsTracker.Exact(wellerman,String.Join(" / ",collaborators),wellerman,collaborators));
        check(!LyricsTracker.Exact(wellerman,"Anthony Vincent",wellerman,collaborators));
        check(!LyricsTracker.Exact(wellerman,"Caleb",wellerman,collaborators));
        check(!LyricsTracker.Exact(wellerman,"Caleb Hyles","The Wellerman (Live)",collaborators));
        check(!LyricsTracker.Exact(wellerman,"Caleb Hyles","The Wellerman",collaborators));
        check(!LyricsTracker.Exact(wellerman,"Caleb Hyles",wellerman,new[]{"Other","Caleb Hyles"}));
        check(!LyricsTracker.Exact("Song"," / ","Song",new[]{""}));
        check(!LyricsTracker.Exact("Song","A","Song",new string[0]));
        check(!LyricsTracker.Exact("Song","A","Song",null));
        check(LyricsTracker.KeyFor(1,"a","b")==LyricsTracker.KeyFor(1,"a","b"));
        check(LyricsTracker.KeyFor(1,"a","b")!=LyricsTracker.KeyFor(2,"a","b"));
        check(LyricsTracker.KeyFor(1,"a","b")!=LyricsTracker.KeyFor(1,"a","c"));
        check(LyricsTracker.SameGeneration(4,4) && !LyricsTracker.SameGeneration(4,3));
        List<int> accepted;
        check(PlaybackClock.Consensus(new[]{114720,114670,-1,0},220000,out accepted)==114720 && accepted.Count==2);
        check(PlaybackClock.Consensus(new[]{100,110,10000,10020},220000,out accepted)==-1);
        check(PlaybackClock.Consensus(new[]{33140,211340},220000,out accepted)==-1); // stale previous song alias
        check(PlaybackClock.Consensus(new[]{5000,5020,5050,0},220000,out accepted)==5020);
        check(PlaybackClock.Consensus(new[]{0,0},220000,out accepted)==0); // real seek to start
        check(PlaybackClock.Consensus(new[]{-1,230000},220000,out accepted)==-1);
        check(PlaybackClock.Consensus(new[]{-1,1000},220000,out accepted)==-1);
        check(PlaybackClock.Consensus(new[]{35000,35030},220000,out accepted)==35030); // forward/back seek does not extrapolate
        var health=new PlaybackClock.ReadHealth();
        check(health.Observe(true));
        check(health.Observe(PlaybackClock.Consensus(new[]{35000,80000},220000,out accepted)>=0)); // seek interrupted read
        check(health.Observe(PlaybackClock.Consensus(new[]{80000,80040},220000,out accepted)>=0)); // next read recovers
        check(health.Observe(false) && health.Observe(false) && health.Observe(false));
        check(!health.Observe(false)); // four persistent failures invalidate address set
        health.Reset();
        check(health.Observe(false) && health.Observe(true) && health.Observe(false) && health.Observe(false) && health.Observe(false));
        check(!health.Observe(false)); // good sample resets the failure run
        string diagnostic=LyricsTracker.FetchDiagnostic("lyrics",new System.Net.WebException("private URL secret",System.Net.WebExceptionStatus.SecureChannelFailure));
        check(diagnostic.Contains("fetch_stage=lyrics") && diagnostic.Contains("SecureChannelFailure") && !diagnostic.Contains("secret"));
        check(LyricsTracker.FetchDiagnostic("detail",new LyricsTracker.FetchFailure("identity_mismatch")).Contains("reason=identity_mismatch"));
        var chinese=LyricsTracker.PreferredLyrics("[00:01]original\n[00:02]\n[00:03]fallback","[00:01.100]中文\n[00:02]不要覆盖间奏\n[00:05]另一句");
        check(chinese.Count==3 && chinese[0].Text=="中文" && chinese[0].Ms==1000);
        check(chinese[1].Text=="" && chinese[2].Text=="fallback");
        check(LyricsTracker.PreferredLyrics("","[00:01]中文")[0].Text=="中文");
        var song=new LyricsTracker.Song{Id=123,Duration=211280,Lines=new List<LyricsTracker.TimedLine>()};
        bool reported=false;
        LyricsTracker.LoadLyricsResult(song,()=>{throw new System.Net.WebException("offline");},e=>reported=true);
        check(song.Duration==211280 && song.Id==123 && song.LyricsUnavailable && reported);
        check(song.RetryLyricsAt>DateTime.UtcNow && song.Lines.Count==0);
        LyricsTracker.LoadLyricsResult(song,()=>chinese,e=>{throw e;});
        check(!song.LyricsUnavailable && song.Duration==211280 && song.Lines==chinese);
        bool cancelled=false;
        try{LyricsTracker.LoadLyricsResult(song,()=>{throw new OperationCanceledException();},e=>{throw e;});}
        catch(OperationCanceledException){cancelled=true;}
        check(cancelled);
        var progress=new LyricsTracker.ProgressReadout();
        check(progress.Observe(35000,true,1000)==35000);
        check(progress.Observe(-1,true,1250)==35000); // no one-frame reset to zero
        check(progress.Observe(-1,true,1751)==-1); // no indefinite stale progress
        check(progress.Observe(5000,true,2000)==5000); // backward seek remains exact
        check(progress.Observe(-1,false,2100)==-1); // invalid clock never reused
        check(new LyricsTracker.ProgressReadout().Observe(-1,true,2200)==-1); // new track
        Func<long,string,string,object> entry=(id,album,artist)=>new {id=id.ToString(),track=new {id=id.ToString(),name="はいよろこんで",album=new {name=album},artists=new[]{new {name=artist}}}};
        Func<object[],string> queue=items=>new System.Web.Script.Serialization.JavaScriptSerializer().Serialize(new {list=items});
        var original=entry(2154219378,"はいよろこんで","こっちのけんと");
        var duplicate=entry(3361255717,"","こっちのけんと");
        var identity=LocalTrackCatalog.Parse(queue(new[]{original}),"はいよろこんで","こっちのけんと","");
        check(identity!=null && identity.Id==2154219378 && identity.Album=="はいよろこんで");
        check(LocalTrackCatalog.Parse(queue(new[]{original,duplicate}),"はいよろこんで","こっちのけんと","").Ambiguous);
        check(LocalTrackCatalog.Parse(queue(new[]{original,duplicate}),"はいよろこんで","こっちのけんと","はいよろこんで").Id==2154219378);
        check(LocalTrackCatalog.Parse(queue(new[]{original,original}),"はいよろこんで","こっちのけんと","").Id==2154219378);
        check(LocalTrackCatalog.Parse(queue(new[]{original}),"はいよろこんで","こっちのけんと","Other album")==null);
        check(LocalTrackCatalog.Parse(queue(new[]{original}),"はいよろこんで (Live)","こっちのけんと","")==null);
        check(LocalTrackCatalog.Parse(queue(new[]{original}),"はいよろこんで","Other artist","")==null);
        check(LocalTrackCatalog.Parse(queue(new[]{entry(0,"はいよろこんで","こっちのけんと")}),"はいよろこんで","こっちのけんと","")==null);
        check(LocalTrackCatalog.Parse(queue(new[]{new {id="2",track=new {id="1",name="Song",artists=new[]{new {name="Artist"}}}}}),"Song","Artist","")==null);
        check(LocalTrackCatalog.Parse("{\"list\":[]}","Song","Artist","")==null);
        check(!LocalTrackCatalog.AlbumMatches("Album",""));
        check(LocalTrackCatalog.AlbumMatches(" Album ","album"));
        check(LyricsTracker.KeyFor(1,"Song","Artist","Album A")!=LyricsTracker.KeyFor(1,"Song","Artist","Album B"));
        check(LyricsTracker.KeyFor(1,"Song","Artist","")==LyricsTracker.KeyFor(1,"Song","Artist"));
        check(LocalTrackCatalog.ValidSelectedId(123,"queue-a","queue-a")==123);
        check(LocalTrackCatalog.ValidSelectedId(123,"queue-a","queue-b")==0);
        check(LocalTrackCatalog.ValidSelectedId(0,"queue-a","queue-a")==0);
        return count;
    }
}
