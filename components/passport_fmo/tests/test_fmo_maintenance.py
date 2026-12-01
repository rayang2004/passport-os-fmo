"""Actual operation lease and auto-sync worker with deterministic local mocks."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
http = (root / "components/passport_fmo/src/fmo_http.cc").read_text()

def function(signature):
    start = http.index(signature)
    at = http.index("{", start) + 1
    depth = 1
    while depth:
        depth += (http[at] == "{") - (http[at] == "}")
        at += 1
    return http[start:at]

op = function("    explicit Operation(")
destructor = function("    ~Operation(")
production = "\n".join(function(s) for s in [
    "bool automatic_backup(", "void automatic_sync(",
    "void fmo_http_sync_changed(", "void fmo_http_poll_sync(",
])
source = r'''
#include "fmo_operation.h"
#include "fmo_sync_schedule.h"
#include <atomic>
#include <mutex>
#include <memory>
#include <string>
#include <cstring>
#include <cassert>
#include <cstdio>
#include <cstdint>
constexpr int MALLOC_CAP_8BIT=0,pdPASS=1;
int64_t mono=0;
int64_t esp_timer_get_time(){return mono;}
bool park_on_wait=false,valid_clock=true,task_ok=true,enabled=false,network=true,upload_ok=true,prefetch_ok=true;
size_t free_heap=100000,largest=40000;
unsigned starts=0,deletes=0,uploads=0,lists=0,pulls=0;
std::string selected_call="BG1ABC",content="snapshot";
std::string uploaded_url,uploaded_body;
fmo::OperationGate operation;
void vTaskDelay(int ms){mono+=ms*1000;if(park_on_wait)operation.parked(true);}
#define pdMS_TO_TICKS(ms) (ms)
#define ESP_LOGW(...) ((void)0)
bool fmo_clock_valid(){return valid_clock;}
size_t heap_caps_get_free_size(int){return free_heap;}
size_t heap_caps_get_largest_free_block(int){return largest;}
int xTaskCreate(void(*)(void *),const char *,int,void *,int,void *){++starts;return task_ok?pdPASS:0;}
void vTaskDelete(void *){++deletes;}
struct WifiManager {
 static WifiManager &GetInstance(){static WifiManager w;return w;}
 bool HasStationIp(){return network;}
};
std::atomic<bool> busy{false};
std::atomic<unsigned> maintenance_active{0};
struct Busy {bool acquired=!busy.exchange(true);~Busy(){if(acquired)busy=false;}};
struct Operation {bool owned=false,ready=true;
OP
DESTRUCTOR
};
namespace fmo {
struct Credential{};
struct CloudArchive{};
bool auto_sync_enabled(){return enabled;}
bool load_callsign(char *call){strcpy(call,selected_call.c_str());return true;}
bool cloud_call_valid(const char *){return true;}
void public_identity(std::string *pk,Credential *,std::string *){*pk="key";}
bool unbase64(const char *,uint8_t *key,size_t,size_t *n){memset(key,0xab,32);*n=32;return true;}
uint32_t crc32(const uint8_t *p,size_t n){uint32_t h=0;while(n--)h=h*31+*p++;return h;}
bool gallery_sync(const char *,std::string *){++lists;return true;}
bool gallery_prefetch(unsigned *cursor,bool *more,std::string *){
 ++pulls;if(!prefetch_ok)return false;++*cursor;*more=*cursor<2;return true;
}
bool local_pending=false,local_ok=true;
unsigned local_retries=0;
unsigned pending_contact_count(){return local_pending?1:0;}
bool cloud_contact_sync_pending(){return false;}
bool retry_contact_book(){++local_retries;if(local_ok)local_pending=false;return local_ok;}
bool sync_cloud_contact_book(){return true;}
}
struct CloudSnapshot {
 FILE *file=nullptr;size_t size=0;
 uint32_t fingerprint(const std::string &url)const{
  auto text=content+url;return fmo::crc32(reinterpret_cast<const uint8_t *>(text.data()),text.size());
 }
};
bool cloud_snapshot(CloudSnapshot *out){out->file=reinterpret_cast<FILE*>(1);out->size=content.size();return true;}
const char *cloud_request(const char *url,const char *body,std::string *,size_t,int *,void *,FILE *upload,size_t size){
 assert(!body&&upload==reinterpret_cast<FILE*>(1)&&size==content.size());
 ++uploads;uploaded_url=url;uploaded_body=content;return upload_ok?nullptr:"offline";
}
std::mutex sync_mutex;
fmo::SyncSchedule sync_schedule;
bool sync_task_active=false;
int64_t local_retry_next=0;
int64_t gallery_next=0;
unsigned gallery_cursor=0;
uint32_t backup_crc=0;
bool backup_known=false;
PRODUCTION
int main(){
 operation.active(true);
 {
  Operation request;assert(!request.ready&&!operation.requested()); // timeout
 }
 assert(!operation.request()); // no new lease until cancellation acknowledged
 operation.parked(true);assert(!operation.ready()); // late acknowledgement ignored
 operation.parked(false);park_on_wait=true;
 {
  Operation request;assert(request.ready&&operation.requested());
 }
 assert(!operation.requested()&&!operation.ready()&&!operation.request());
 operation.parked(false);operation.active(false);
 {Operation request;assert(request.ready);}
 assert(operation.request());operation.cancel();operation.parked(false);
 std::string error;
 assert(automatic_backup(&error));assert(uploads==1&&uploaded_body==content);
 std::string encoded;for(int i=0;i<32;++i)encoded+="ab";
 assert(uploaded_url=="https://fmo.simy.live/stamp/backup?call=BG1ABC&pk="+encoded);
 assert(automatic_backup(&error)&&uploads==1);
 selected_call="BG2ABC";assert(automatic_backup(&error)&&uploads==2);
 content="changed";upload_ok=false;assert(!automatic_backup(&error)&&uploads==3);
 upload_ok=true;assert(automatic_backup(&error)&&uploads==4);
 mono=60000000;fmo_http_poll_sync(true,true);assert(!starts);
 mono+=60000000;enabled=true;
 busy=true;fmo_http_poll_sync(true,true);assert(!starts);busy=false;
 fmo_http_poll_sync(false,true);fmo_http_poll_sync(true,false);assert(!starts);
 free_heap=1000;fmo_http_poll_sync(true,true);assert(!starts);
 mono+=60000000;free_heap=100000;valid_clock=false;fmo_http_poll_sync(true,true);assert(!starts);
 valid_clock=true;fmo_http_poll_sync(true,true);assert(starts==1&&sync_task_active);
 fmo_http_poll_sync(true,true);assert(starts==1);
 automatic_sync(nullptr);assert(deletes==1&&!busy&&!sync_task_active&&lists==1&&pulls==1);
 mono+=60000000;fmo_http_poll_sync(true,true);assert(starts==2);
 prefetch_ok=false;automatic_sync(nullptr);assert(!sync_task_active&&pulls==2);
 mono+=59999999;fmo_http_poll_sync(true,true);assert(starts==2);
 ++mono;prefetch_ok=true;fmo_http_poll_sync(true,true);assert(starts==3);
 automatic_sync(nullptr);assert(pulls==3&&lists==1);
 mono+=60000000;fmo_http_poll_sync(true,true);assert(starts==3); // hourly when done
 fmo_http_sync_changed();mono+=60000000;task_ok=false;fmo_http_poll_sync(true,true);
 assert(starts==4&&!sync_task_active);
 mono+=60000000;task_ok=true;operation.active(true);free_heap=40000;
 fmo_http_poll_sync(true,true);assert(starts==5);
 // Worker rechecks memory after parking; no TLS on inadequate heap.
 automatic_sync(nullptr);assert(uploads==4&&!operation.requested());
 operation.parked(false);operation.active(false);
 enabled=false;network=false;valid_clock=false;fmo::local_pending=true;fmo::local_ok=false;
 mono+=60000000;free_heap=100000;auto started=starts;fmo_http_poll_sync(false,true);assert(starts==started+1);
 automatic_sync(nullptr);assert(fmo::local_pending);
 fmo_http_poll_sync(false,true);assert(starts==started+1);
 mono+=60000000;fmo::local_ok=true;fmo_http_poll_sync(false,true);
 automatic_sync(nullptr);assert(!fmo::local_pending&&starts==started+2);

 fmo::SyncSchedule s;
 assert(!s.due(59999999)&&s.due(60000000));
 s.changed(0);for(int i=1;i<20;++i)s.changed(i*20000000LL);
 assert(s.due(380000000)); // continuous changes cannot starve the five-minute cap
 auto generation=s.generation();s.changed(400000000);s.finish(400000000,generation,true,false);
 assert(s.dirty()&&!s.due(459999999)&&s.due(460000000));
 generation=s.generation();s.finish(460000000,generation,true,false);assert(!s.dirty());
 s.finish(500000000,generation,false,false);s.changed(500000001);
 assert(!s.due(559999999)&&s.due(560000000)); // edits preserve retry backoff
 puts("FMO operation timeout/cancel/resume, sync identity/checksum/debounce/backoff/heap/serialization regression PASS");
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-maintenance-") as td:
    p = Path(td)
    (p / "test.cc").write_text(source.replace("DESTRUCTOR", destructor).replace("OP\n", op + "\n").replace("PRODUCTION", production))
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-misleading-indentation",
                    "-fsanitize=address,undefined", "-g", "-Icomponents/passport_fmo/src",
                    str(p / "test.cc"), "-o", str(p / "test")], cwd=root, check=True)
    subprocess.run([str(p / "test")], check=True)
