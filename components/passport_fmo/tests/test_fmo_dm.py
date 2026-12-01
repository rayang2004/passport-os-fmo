"""Official DM control framing and unrestricted local state machine."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[3]
source=r'''
#include "fmo_dm.h"
#include "fmo_mqtt.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>
int main(){
 fmo::DmHello h;const auto parse=[&](const char *s){return fmo::dm_control(reinterpret_cast<const uint8_t*>(s),strlen(s),&h);};
 assert(parse("DMHELLO,9610003,BG0TEST")==fmo::DmControl::Hello&&h.uid==9610003&&!strcmp(h.call,"BG0TEST"));
 assert(parse("DMBYE")==fmo::DmControl::Bye);
 for(const char *s:{"DMBYE ","DMHELLO,0,BG0TEST","DMHELLO,-1,BG0TEST","DMHELLO,4294967296,BG0TEST","DMHELLO,1,BG0<TEST","DMHELLO,1,","DMHELLO,1,BG0TESTTOOLONG"})
  assert(parse(s)==fmo::DmControl::Invalid);
 fmo::DmSession a,b;a.bind(9610003);b.bind(9610004);bool reply;
 assert(!a.start(9610003,"BG0SELF",0));
 assert(a.start(9610004,"BG0TEST",0)&&a.state()==fmo::DmState::Calling);
 char topic[32];assert(a.topic(topic)&&!strcmp(topic,"FMO/DM/9610004"));
 assert(!a.voice(9610004,"BG0TEST",1));
 parse("DMHELLO,9610003,BG0SELF");assert(b.hello(h,100,&reply)&&reply);
 assert(b.hello(h,200,&reply)&&!reply);
 parse("DMHELLO,9610004,BG0TEST");assert(a.hello(h,300,&reply)&&!reply&&a.state()==fmo::DmState::Active);
 assert(!a.voice(9610005,"BG0TEST",400)&&!a.voice(9610004,"BG0OTHER",400));
 assert(a.voice(9610004,"BG0TEST",1000)&&!a.expired(60001000)&&a.expired(60001001));
 a.stop();assert(a.state()==fmo::DmState::Idle&&!a.topic(topic));
 assert(a.start(9610004,"BG0TEST",1000)&&!a.expired(30001000)&&a.expired(30001001));
 a.bind(9610003);assert(a.state()==fmo::DmState::Idle);
 // Fragmented private controls follow the same exact-offset reassembly.
 fmo::MqttInbox inbox;uint8_t buf[128];const char *p="DMHELLO,9610004,BG0TEST";
 assert(inbox.feed("FMO/DM/9610003",14,p,7,0,strlen(p),buf,sizeof(buf))==fmo::MqttKind::None);
 assert(inbox.feed(nullptr,0,p+7,strlen(p)-7,7,strlen(p),buf,sizeof(buf))==fmo::MqttKind::Direct);
 assert(!strcmp(inbox.last_topic,"FMO/DM/9610003"));
 assert(fmo::MqttInbox::route("FMO/DM/4294967296",17)==fmo::MqttKind::None);
 puts("FMO DM: official HELLO/BYE format, device topics, fragmented controls, outgoing/incoming handshake, no echo, peer voice binding, timeout, disconnect and no entitlement gate PASS");
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-dm-") as d:
 p=Path(d);(p/"test.cc").write_text(source)
 subprocess.run(["c++","-std=c++17","-pthread","-Wall","-Wextra","-Werror",
                 "-fsanitize=address,undefined","-Icomponents/passport_fmo/src",
                 str(p/"test.cc"),"-o",str(p/"test")],cwd=root,check=True)
 subprocess.run([str(p/"test")],check=True)
