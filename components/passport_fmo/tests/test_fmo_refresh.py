"""Automatic refresh scheduling and shared verified background revocation."""
from pathlib import Path
import subprocess
import tempfile
root=Path(__file__).resolve().parents[3]
source=r'''
#include "fmo_refresh_schedule.h"
#include "fmo_revocation.h"
#include <cassert>
#include <cstdio>
int main(){
 fmo::RefreshSchedule s;
 assert(s.due(0));s.defer(0);assert(!s.due(59999999)&&s.due(60000000));
 int64_t now=60000000;
 for(unsigned i=0;i<9;++i){
  s.finish(now,false);
  const int64_t wait=60000000LL<<(i<6?i:5);
  assert(!s.due(now+wait-1)&&s.due(now+wait));now+=wait;
 }
 s.finish(now,true);assert(!s.due(now+3599999999LL)&&s.due(now+3600000000LL));
 now+=3600000000LL;s.finish(now,false);assert(s.due(now+60000000));
 fmo::RevocationTracker t;fmo::Credential id;id.expires=2000000000;
 t.bind(id);assert(t.bound_state(1800000000)==fmo::RevocationState::Unknown);
 fmo::CrlStatus crl;crl.number=1;crl.this_update=1799999990;crl.next_update=1800000100;
 assert(t.accept(fmo::CrlLevel::Root,id,crl,1800000000));
 assert(t.accept(fmo::CrlLevel::User,id,crl,1800000000));
 assert(t.bound_state(1800000000)==fmo::RevocationState::Current);
 crl.number=2;crl.revoked=true;crl.revoked_at=1800000000;
 assert(t.accept(fmo::CrlLevel::User,id,crl,1800000000));
 assert(t.bound_state(1800000200)==fmo::RevocationState::Revoked);
 crl.number=1;assert(!t.accept(fmo::CrlLevel::User,id,crl,1800000000));
 assert(t.bound_state(1800000200)==fmo::RevocationState::Revoked);
 puts("FMO automatic CRL: monotonic hourly schedule, bounded retry, deferral, persistent revocation and rollback gate PASS");
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-refresh-") as d:
 p=Path(d);(p/"test.cc").write_text(source)
 subprocess.run(["c++","-std=c++17","-Wall","-Wextra","-Werror",
                 "-Icomponents/passport_fmo/src",str(p/"test.cc"),"-o",str(p/"test")],cwd=root,check=True)
 subprocess.run([str(p/"test")],check=True)

# Exercise the real heap/busy/task arbitration, and guard both call sites:
# the old implementation had a working timer but no foreground dispatch.
http=(root/'components/passport_fmo/src/fmo_http.cc').read_text()
start=http.index('void fmo_http_poll_crls(')
at=http.index('{',start)+1;depth=1
while depth:
 depth+=(http[at]=='{')-(http[at]=='}');at+=1
poll=http[start:at]
app=(root/'components/passport_fmo/src/app_fmo.cc').read_text()
loop=app[app.index('    while(!stop_requested){\n#ifdef ESP_PLATFORM'): ]
assert loop.index('fmo_http_poll_crls(WifiManager::GetInstance().HasStationIp());')<loop.index('process_mute_request();')
assert 'fmo_http_poll_crls(wifi_connected);' in (root/'components/passport_fmo/src/fmo_sentinel.cc').read_text()
dispatch=r'''
#include "fmo_refresh_schedule.h"
#include <mutex>
#include <atomic>
#include <cassert>
#include <cstdio>
constexpr int MALLOC_CAP_8BIT=0,pdPASS=1;
int64_t mono=0;int64_t esp_timer_get_time(){return mono;}
size_t free_heap=80000,largest=40000;
size_t heap_caps_get_free_size(int){return free_heap;}
size_t heap_caps_get_largest_free_block(int){return largest;}
bool valid_clock=true,task_ok=true;bool fmo_clock_valid(){return valid_clock;}
std::atomic<bool> busy{false};std::mutex crl_schedule_mutex;
std::atomic<unsigned> maintenance_active{0};
fmo::RefreshSchedule crl_schedule;bool crl_task_active=false;unsigned starts=0;
void automatic_crls(void *){}
int xTaskCreate(void(*)(void *),const char *,int,void *,int,void *){++starts;return task_ok?pdPASS:0;}
PRODUCTION
int main(){
 valid_clock=false;fmo_http_poll_crls(true);assert(!starts);
 valid_clock=true;fmo_http_poll_crls(false);assert(!starts);
 busy=true;fmo_http_poll_crls(true);assert(!starts);busy=false;
 free_heap=1000;fmo_http_poll_crls(true);assert(!starts);
 free_heap=80000;mono=59999999;fmo_http_poll_crls(true);assert(!starts);
 mono=60000000;fmo_http_poll_crls(true);assert(starts==1&&crl_task_active);
 for(unsigned i=0;i<1000;++i)fmo_http_poll_crls(true);assert(starts==1);
 crl_task_active=false;crl_schedule.finish(mono,true);
 mono+=3599999999LL;fmo_http_poll_crls(true);assert(starts==1);
 ++mono;fmo_http_poll_crls(true);assert(starts==2);
 crl_task_active=false;crl_schedule.finish(mono,false);
 mono+=60000000;task_ok=false;fmo_http_poll_crls(true);assert(starts==3&&!crl_task_active);
 task_ok=true;mono+=60000000;fmo_http_poll_crls(true);assert(starts==4&&crl_task_active);
 puts("FMO maintenance: foreground/background dispatch, clock/network/heap/busy guards, hourly continuation and task-failure retry PASS");
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-maintenance-") as d:
 p=Path(d);(p/"test.cc").write_text(dispatch.replace('PRODUCTION',poll))
 subprocess.run(["c++","-std=c++17","-Wall","-Wextra","-Werror","-Wno-misleading-indentation",
                 "-Icomponents/passport_fmo/src",str(p/"test.cc"),"-o",str(p/"test")],cwd=root,check=True)
 subprocess.run([str(p/"test")],check=True)
