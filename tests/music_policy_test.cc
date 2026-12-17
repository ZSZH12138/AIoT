#include "music_policy.h"
#include <cassert>
#include <iostream>
int main(){
 using namespace music_detail;
 uint32_t value=0;
 assert(Uint("4294967295",value)&&value==UINT32_MAX);
 for(auto s:{"","-1","+1"," 1","1x","4294967296","00000000001"})assert(!Uint(s,value));
 assert(PcmBase64(std::string(1280,'A')));
 assert(!PcmBase64(std::string(1279,'A'))); assert(!PcmBase64(std::string(1280,'=')));
 Session s;assert(!s.Start(0));assert(s.Start(1));assert(s.pending&&!s.active);
 assert(!s.Accept(1,0));s.pending=false;s.active=true;
 assert(!s.Accept(2,0));assert(s.Accept(1,0));assert(!s.Accept(1,0));
 assert(s.Accept(1,3)); assert(!s.Accept(1,UINT32_MAX));
 s.Stop();assert(!s.active&&!s.pending);assert(!s.Accept(1,4));assert(!s.Start(1));
 assert(!s.AcceptView(1));assert(!s.AcceptView(0));
 assert(s.Start(2));s.active=true;s.Stop();assert(!s.Accept(2,0));
 assert(s.Start(3));assert(s.AcceptView(3));assert(!s.AcceptView(2));assert(!s.AcceptView(4));
 s.pending=false;s.active=true;assert(s.AcceptView(3));s.Stop();assert(!s.AcceptView(3));
 for(auto t:{"00:00","09:07","12:59","23:59"})assert(ClockTime(t));
 for(auto t:{"","0:00","24:00","12:60","12:99","99:00","ab:cd","12-30","12:30x"})assert(!ClockTime(t));
 assert(Timeline(-1,0));assert(Timeline(0,0));assert(Timeline(-1,86400000));assert(Timeline(86400000,86400000));
 assert(!Timeline(-2,0));assert(!Timeline(0,-1));assert(!Timeline(86400001,0));assert(!Timeline(0,86400001));assert(!Timeline(60001,60000));
 ReplyGate r;
 r.Begin(false,false); assert(!r.Ready(false,true,true)); assert(!r.Ready(true,false,true));
 r.Observe(false); assert(!r.Ready(false,true,true));
 r.Observe(true); assert(!r.Ready(false,false,true)); assert(!r.Ready(false,true,false));
 assert(r.Ready(false,true,true)); assert(r.Ready(true,false,true));
 r.Begin(false,true); assert(r.Ready(false,true,true));
 r.Begin(true,false); assert(r.Ready(true,false,true));
 assert(!r.Ready(false,true,true)); // A later wake-up owns the listening channel.
 r.Begin(false,false);
 r.WatchListening(10,true,false,true); assert(!r.CanFinishListening(4000));
 r.Observe(true); r.WatchListening(4100,true,false,false);
 assert(!r.CanFinishListening(6000)); // still draining TTS
 r.WatchListening(6100,true,false,true); assert(!r.CanFinishListening(7599));
 assert(r.CanFinishListening(7600));
 r.WatchListening(7600,true,true,true); r.WatchListening(7700,true,false,true);
 assert(!r.CanFinishListening(12000)); // waiting for a follow-up reply
 r.Observe(true); r.WatchListening(13000,true,false,true);
 assert(r.CanFinishListening(14500));
 r.Observe(true); assert(!r.CanFinishListening(14501)); // queued close is obsolete
 r.Begin(true,false); assert(!r.CanFinishListening(50000));
 Cover c;
 assert(!c.Begin(0,18432)); assert(!c.Begin(1,18431)); assert(c.Begin(1,18432));
 assert(!c.Chunk(2,0,768)); assert(!c.Chunk(1,1,768)); assert(!c.Chunk(1,0,769));
 assert(!c.End(1)); for(unsigned o=0;o<18432;o+=768)assert(c.Chunk(1,o,768));
 assert(!c.Chunk(1,18432,1)); assert(!c.End(2)); assert(c.End(1)); assert(!c.End(1));
 assert(c.Begin(2,18432)); c.Cancel(); assert(!c.Chunk(2,0,768)); assert(!c.End(2));
 std::cout<<"PASS: integer boundaries, base64 shape, session replay, sequence ordering, stop isolation, delayed-TTS gating, cover bounds/session/cancel, view session binding, clock format, timeline bounds\n";
}
