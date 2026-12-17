using System;
using System.Collections;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Text;
using System.Web.Script.Serialization;

// Read only the player's music queue. No account files, cookies or client writes.
internal static class LocalTrackCatalog {
    const int MaxBytes=8*1024*1024;
    internal sealed class Identity { public long Id; public string Album=""; public bool Ambiguous; }
    static string QueuePath { get { return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),@"NetEase\CloudMusic\webdata\file\playingList"); } }
    public static string Version() {
        try {
            var file=new FileInfo(QueuePath);
            return file.Exists?file.LastWriteTimeUtc.Ticks.ToString(CultureInfo.InvariantCulture)+":"+file.Length.ToString(CultureInfo.InvariantCulture):"";
        } catch(IOException) {return "";}
        catch(UnauthorizedAccessException) {return "";}
    }
    internal static bool AlbumMatches(string expected,string actual) {
        string album=LyricsTracker.Normalize(expected);
        return album.Length==0 || album==LyricsTracker.Normalize(actual);
    }
    internal static long ValidSelectedId(long id,string selectedVersion,string currentVersion) {
        return id>0 && selectedVersion==currentVersion?id:0;
    }
    public static Identity Find(string title,string artist,string album) {
        try {
            string path=QueuePath;
            DateTime modified=File.GetLastWriteTimeUtc(path);
            string json;
            using(var input=new FileStream(path,FileMode.Open,FileAccess.Read,FileShare.ReadWrite|FileShare.Delete)) {
                long length=input.Length;
                if(length<=0 || length>MaxBytes)return null;
                byte[] bytes=new byte[(int)length];int offset=0;
                while(offset<bytes.Length) {
                    int read=input.Read(bytes,offset,bytes.Length-offset);if(read==0)return null;
                    offset+=read;
                }
                if(input.Length!=length || File.GetLastWriteTimeUtc(path)!=modified)return null;
                json=new UTF8Encoding(false,true).GetString(bytes).TrimStart('\ufeff');
            }
            return Parse(json,title,artist,album);
        } catch(IOException) {return null;}
        catch(UnauthorizedAccessException) {return null;}
        catch(ArgumentException) {return null;}
        catch(InvalidOperationException) {return null;}
    }
    internal static Identity Parse(string json,string title,string artist,string album) {
        if(String.IsNullOrEmpty(json) || json.Length>MaxBytes)return null;
        var root=new JavaScriptSerializer{MaxJsonLength=MaxBytes,RecursionLimit=64}.Deserialize<Dictionary<string,object>>(json);
        object value;if(root==null || !root.TryGetValue("list",out value))return null;
        var list=value as IList;if(list==null || list.Count>20000)return null;
        Identity selected=null;
        foreach(object entryValue in list) {
            var entry=entryValue as Dictionary<string,object>;
            var track=Map(entry,"track");if(track==null)continue;
            long id=Id(track,"id");
            if(id<=0 || id>999999999999999L || Id(entry,"id")!=id)continue;
            string name=Text(track,"name");if(name.Length>512)continue;
            object artistValue;
            if(!track.TryGetValue("artists",out artistValue))track.TryGetValue("ar",out artistValue);
            var names=artistValue as IList;if(names==null || names.Count>32)continue;
            var artists=new List<string>();
            foreach(object item in names)artists.Add(Text(item as Dictionary<string,object>,"name"));
            if(!LyricsTracker.Exact(title,artist,name,artists))continue;
            string candidateAlbum=Text(Map(track,"album")??Map(track,"al"),"name");
            if(candidateAlbum.Length>512 || !AlbumMatches(album,candidateAlbum))continue;
            if(selected!=null && selected.Id!=id)return new Identity{Ambiguous=true};
            selected=new Identity{Id=id,Album=candidateAlbum};
        }
        return selected;
    }
    static Dictionary<string,object> Map(Dictionary<string,object> value,string key) {
        object item;return value!=null && value.TryGetValue(key,out item)?item as Dictionary<string,object>:null;
    }
    static string Text(Dictionary<string,object> value,string key) {
        object item;return value!=null && value.TryGetValue(key,out item)?item as string??"":"";
    }
    static long Id(Dictionary<string,object> value,string key) {
        object item;long id;
        return value!=null && value.TryGetValue(key,out item) && Int64.TryParse(Convert.ToString(item,CultureInfo.InvariantCulture),NumberStyles.None,CultureInfo.InvariantCulture,out id)?id:0;
    }
}
