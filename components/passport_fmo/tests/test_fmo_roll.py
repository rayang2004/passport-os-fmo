"""Bounded, synchronized played-voice feed and resuming browser cursors."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[3]
source=r'''
#include "fmo_roll.h"
#include <cassert>
#include <cstring>
#include <cstdio>
#include <thread>
int main(){
 fmo::RollEvent out[24];uint32_t seq;bool lost;
 fmo::roll_heard(1,"BG0TEST",1,1800000000);
 assert(!fmo::roll_snapshot(0,out,24,&seq,&lost)&&!seq);
 fmo::roll_enable(true);
 fmo::roll_heard(1,"P-BG0TEST",1,1800000000,"438.500","Radio","Antenna");
 fmo::roll_heard(1,"BG0TEST",1,1800000001);
 assert(fmo::roll_snapshot(0,out,24,&seq,&lost)==1&&seq==1&&!lost);
 assert(!strcmp(out[0].callsign,"BG0TEST")&&!strcmp(out[0].frequency,"438.500"));
 assert(!fmo::roll_snapshot(seq,out,24,&seq,&lost));
 for(unsigned i=2;i<35;++i)fmo::roll_heard(1,"BG0TEST",i,1800000000+i);
 assert(fmo::roll_snapshot(1,out,24,&seq,&lost)==24&&seq==34&&lost&&out[0].sequence==11);
 assert(fmo::roll_snapshot(32,out,24,&seq,&lost)==2&&!lost);
 assert(fmo::roll_snapshot(100,out,24,&seq,&lost)==24&&lost);
 std::thread reader([]{for(unsigned i=0;i<1000;++i){fmo::RollEvent o[24];uint32_t s;bool l;fmo::roll_snapshot(0,o,24,&s,&l);}});
 for(unsigned i=35;i<1000;++i)fmo::roll_heard(1,"BG0TEST",i,1800000000+i);
 reader.join();fmo::roll_enable(false);
 assert(!fmo::roll_snapshot(0,out,24,&seq,&lost)&&!seq);
 puts("FMO roll-call: played-voice feed, bare calls, duplicate streams, bounded events, missed cursors, metadata and concurrent polling PASS");
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-roll-") as d:
 p=Path(d);(p/"test.cc").write_text(source)
 subprocess.run(["c++","-std=c++17","-pthread","-Wall","-Wextra","-Werror",
                 "-Wno-misleading-indentation","-fsanitize=address,undefined",
                 "-ffunction-sections","-fdata-sections","-Icomponents/passport_fmo/src",
                 str(p/"test.cc"),"components/passport_fmo/src/fmo_roll.cc",
                 "components/passport_fmo/src/fmo_aprs.cc","components/passport_fmo/src/fmo_wire.cc",
                 "-Wl,--gc-sections","-o",str(p/"test")],cwd=root,check=True)
 subprocess.run([str(p/"test")],check=True)
