"""Retry deadline bounds and actual roll browser visibility scheduling."""
from pathlib import Path
import subprocess
import tempfile
root = Path(__file__).resolve().parents[3]
http = (root / "components/passport_fmo/src/fmo_http.cc").read_text()
start = http.index("let pollTimer=0")
end = http.index("\n$('clear')", start)
poll = http[start:end]
cpp = r'''
#include "fmo_retry.h"
#include <cassert>
#include <cstdio>
int main(){
 fmo::RetryBackoff retry;
 int64_t now=12345;
 for(unsigned i=0;i<9;++i){
  auto delay=retry.next(now,UINT32_MAX)-now;
  auto base=15000000LL<<(i<4?i:4);
  assert(delay>=base&&delay<=base+5000000);
 }
 retry.reset();assert(retry.next(now,0)==now+15000000);
 puts("FMO bounded retry/reset/jitter regression OK");
}
'''
js = r'''
const assert=require('assert');
let visibility,seq=0,fetches=0,painted=0,clock=0;
const pending=new Map,records=new Map,state={};
const document={hidden:false,addEventListener:(name,fn)=>{assert.equal(name,'visibilitychange');visibility=fn}};
const $=()=>state,paint=()=>++painted;
let events=[],fail=false,hold=null;
const fetch=async()=>{++fetches;if(hold)await hold;if(fail)throw Error('offline');return {ok:true,json:async()=>({now:1800000000,seq:seq+events.length,evt:events})}};
const setTimeout=(fn,delay)=>{const id=++clock;pending.set(id,{fn,delay});return id};
const clearTimeout=id=>pending.delete(id);
POLL
async function fire(){assert.equal(pending.size,1);const [id,t]=[...pending][0];pending.delete(id);await t.fn()}
(async()=>{
 await poll();assert.equal(fetches,1);assert.equal([...pending.values()][0].delay,2000);
 await fire();await fire();await fire();assert.equal([...pending.values()][0].delay,5000);
 document.hidden=true;visibility();assert.equal(pending.size,0);
 await poll();assert.equal(fetches,4);
 document.hidden=false;visibility();await new Promise(r=>process.nextTick(r));assert.equal(fetches,5);
 events=[{c:'BG0TEST',t:1800000000}];await fire();assert.equal(seq,1);assert.equal(records.get('BG0TEST').n,1);assert.equal([...pending.values()][0].delay,1000);
 document.hidden=true;visibility();document.hidden=false;
 let release;hold=new Promise(r=>release=r);visibility();assert(polling);
 document.hidden=true;visibility();document.hidden=false;visibility();assert.equal(fetches,7);
 hold=null;release();await new Promise(r=>process.nextTick(r));assert.equal(pending.size,1);
 document.hidden=true;visibility();assert.equal(pending.size,0);assert(painted);
 console.log('FMO roll browser hidden/resume/adaptive polling/no duplicate requests regression OK');
})().catch(e=>{console.error(e);process.exitCode=1});
'''.replace("POLL",poll)
with tempfile.TemporaryDirectory(prefix="fmo-power-") as td:
    p=Path(td)
    (p/"test.cc").write_text(cpp)
    (p/"test.js").write_text(js)
    subprocess.run(["c++","-std=c++17","-Wall","-Wextra","-Werror","-Icomponents/passport_fmo/src",str(p/"test.cc"),"-o",str(p/"test")],cwd=root,check=True)
    subprocess.run([str(p/"test")],check=True)
    subprocess.run(["node",str(p/"test.js")],check=True)
