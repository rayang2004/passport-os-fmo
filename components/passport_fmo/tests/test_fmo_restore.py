"""Execute the actual asynchronous restore worker and parser with local faults."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
http = (root / "components/passport_fmo/src/fmo_http.cc").read_text()
cloud = (root / "components/passport_fmo/src/fmo_cloud.cc").read_text()


def function(text, signature):
    start = text.index(signature)
    at = text.index("{", start) + 1
    depth = 1
    while depth:
        depth += (text[at] == "{") - (text[at] == "}")
        at += 1
    return text[start:at]


parser = "\n".join(function(cloud, s) for s in [
    "bool decimal(", "bool qvalid(", "bool valid(", "bool cloud_call_valid(",
    "bool parse_cloud_restore(", "bool merge_cloud_archive(",
])
stamp = (root / "components/passport_fmo/src/fmo_stamp.cc").read_text()
aprs = (root / "components/passport_fmo/src/fmo_aprs.cc").read_text()
source = r'''
#include "fmo_cloud.h"
#include "fmo_cloud_flash.h"
#include "fmo_keyed_flash.h"
#include "fmo_wire.h"
#include "fmo_aprs.h"
#include "cJSON.h"
#include <atomic>
#include <mutex>
#include <memory>
#include <vector>
#include <algorithm>
#include <cstring>
#include <cassert>
#include <cstdio>
#include <new>
using esp_err_t=int;
struct httpd_req_t {};
using Json=std::unique_ptr<cJSON,decltype(&cJSON_Delete)>;
Json reply(nullptr,cJSON_Delete);
int send(httpd_req_t *,cJSON *j){reply.reset(cJSON_Duplicate(j,true));return 0;}
int fail(httpd_req_t *,const char *){return -1;}
std::atomic<bool> busy{false};
std::atomic<unsigned> maintenance_active{0};
struct Busy {bool acquired=!busy.exchange(true);~Busy(){if(acquired)busy=false;}};
bool ready=true,op_active=false,network=true,task_ok=true,snapshot_ok=true,save_ok=true,identity_ok=true;
size_t free_heap=100000,largest=40000;
constexpr int MALLOC_CAP_8BIT=0,pdPASS=1;
struct Operation {bool ready=::ready;Operation(){op_active=true;}~Operation(){op_active=false;}};
size_t heap_caps_get_free_size(int){return free_heap;}
size_t heap_caps_get_largest_free_block(int){return largest;}
struct WifiManager {
 static WifiManager &GetInstance(){static WifiManager w;return w;}
 bool HasStationIp(){return network;}
};
void(*scheduled)(void *)=nullptr;unsigned deletes=0,saves=0,downloads=0;
int xTaskCreate(void(*f)(void *),const char *,int n,void *,int,void *){
 assert(n==6144);if(task_ok){scheduled=f;return pdPASS;}return 0;
}
void vTaskDelete(void *){assert(!busy&&!op_active&&!maintenance_active);++deletes;}
std::string download="BK 1 1\nQ BG0TEST 1800000000 1800000010 5\nS BG0TEST C001 123\n";
const char *download_error=nullptr;
std::string requested_url;
fmo::CloudArchive stored;
namespace fmo {
const char *PeerStamps::find(const char *call)const{
 for(unsigned i=0;i<count;++i)if(!strcmp(call,entries[i].callsign))return entries[i].style_id;return nullptr;
}
bool public_identity(std::string *pk,Credential *,std::string *error){
 *pk=identity_ok?"key":"";*error=identity_ok?"":"identity failed";return identity_ok;
}
bool load_callsign(char *call){strcpy(call,"BG1ABC");return true;}
bool unbase64(const char *,uint8_t *out,size_t,size_t *n){memset(out,0xab,32);*n=32;return true;}
PARSER
STAMP
BARE
}
namespace fmo {
struct CloudSpool::Impl {std::string text;CloudArchive archive;bool ready=snapshot_ok;};
CloudSpool::CloudSpool():impl_(new Impl){}
CloudSpool::~CloudSpool()=default;
bool CloudSpool::ready()const{return impl_->ready;}
bool CloudSpool::feed(const char *p,size_t n){impl_->text.append(p,n);return true;}
bool CloudSpool::finish_input(){std::string error;return parse_cloud_restore(impl_->text.data(),impl_->text.size(),&impl_->archive,&error);}
unsigned CloudSpool::qso_count()const{return impl_->archive.count;}
unsigned CloudSpool::style_count()const{return impl_->archive.styles.count;}
unsigned CloudSpool::retained_qso_count()const{return impl_->archive.count;}
unsigned CloudSpool::retained_style_count()const{return impl_->archive.styles.count;}
}
int download_status=200;
const char *cloud_request(const char *url,const char *body,std::string *response,size_t limit,int *http_status,fmo::CloudSpool *spool){
 assert(busy&&op_active&&maintenance_active==1&&!body&&limit==97u*(2u*fmo::kKeyedCapacity+1u));
 *http_status=download_status;
 ++downloads;requested_url=url;response->clear();
 if(!download_error)for(size_t at=0;at<download.size();at+=17)assert(spool->feed(download.data()+at,std::min<size_t>(17,download.size()-at)));
 return download_error;
}
PRODUCTION
namespace fmo {
bool CloudSpool::commit(bool){
 assert(busy&&op_active&&restore_state->active);
 assert(!restore_state->done_q&&!restore_state->done_s);
 assert(restore_state->total_q==1&&restore_state->total_s==1);
 ++saves;if(!save_ok)return false;
 auto merged=stored;unsigned skipped=0;
 if(!merge_cloud_archive(impl_->archive,&merged,&skipped)||skipped)return false;
 stored=merged;return true;
}
}
void launch(){
 httpd_req_t req;{Busy scope;assert(scope.acquired);assert(start_restore(&req,scope)==0&&!scope.acquired);}
 assert(busy&&maintenance_active==1&&restore_state->active);
 assert(cJSON_IsTrue(cJSON_GetObjectItem(reply.get(),"busy")));
 assert(!restore_state->done_q&&!restore_state->done_s);
 {Busy second;assert(!second.acquired);}
 scheduled(nullptr);assert(!busy&&!maintenance_active&&!restore_state->active&&!op_active);
}
int main(){
 httpd_req_t req;assert(restore_status(&req)==0);
 assert(!cJSON_IsTrue(cJSON_GetObjectItem(reply.get(),"busy")));
 assert(cJSON_IsNumber(cJSON_GetObjectItem(reply.get(),"status")));
 assert(cJSON_GetObjectItem(reply.get(),"status")->valueint==0);
 launch();assert(!restore_state->failed&&restore_state->message=="done"&&restore_state->status==200&&saves==1&&downloads==1);
 assert(restore_state->done_q==1&&restore_state->done_s==1&&!restore_state->skip);
 std::string encoded;for(unsigned i=0;i<32;++i)encoded+="ab";
 assert(requested_url=="https://fmo.simy.live/stamp/restore?call=BG1ABC&pk="+encoded);
 auto previous=stored;save_ok=false;launch();assert(restore_state->failed&&!restore_state->done_q&&!restore_state->done_s);
 assert(!memcmp(&stored,&previous,sizeof(stored)));save_ok=true;
 download+="Q MALFORMED\n";launch();assert(restore_state->failed&&!restore_state->total_q&&saves==2);
 download="BK 1 1\nQ BG0TEST 1800000000 1800000010 5\nS BG0TEST C001 123\n";
 download_error="offline";download_status=0;launch();assert(restore_state->failed&&restore_state->message=="offline"&&restore_state->status==0);
 download_status=503;launch();assert(restore_state->failed&&restore_state->status==503);
 assert(restore_status(&req)==0&&cJSON_IsNumber(cJSON_GetObjectItem(reply.get(),"status")));
 assert(cJSON_GetObjectItem(reply.get(),"status")->valueint==503);
 download_error=nullptr;download_status=200;
 const auto requests=downloads;
 ready=false;launch();assert(restore_state->failed&&downloads==requests);ready=true;
 network=false;launch();assert(restore_state->failed&&downloads==requests);network=true;
 free_heap=50000;launch();assert(restore_state->failed&&downloads==requests);free_heap=100000;
 identity_ok=false;launch();assert(restore_state->message=="identity failed"&&restore_state->status==0&&downloads==requests);identity_ok=true;
 snapshot_ok=false;launch();assert(restore_state->failed&&downloads==requests);snapshot_ok=true;
 stored={};stored.count=64;stored.styles.count=64;
 for(unsigned i=0;i<64;++i){
  auto &q=stored.qso[i];snprintf(q.callsign,sizeof(q.callsign),"BG%02uABC",i);q.first=q.last=1800000000;q.count=1;
  strcpy(stored.styles.entries[i].callsign,q.callsign);strcpy(stored.styles.entries[i].style_id,"G001");
 }
 launch();assert(restore_state->failed&&!restore_state->skip&&!restore_state->done_q&&!restore_state->done_s);
 assert(restore_state->total_q==1&&restore_state->total_s==1);
 task_ok=false;{Busy scope;assert(start_restore(&req,scope)==-1&&scope.acquired&&!maintenance_active);}
 assert(!busy&&!restore_state->active&&restore_state->failed);
 task_ok=true;free_heap=1000;{Busy scope;assert(start_restore(&req,scope)==-1&&scope.acquired&&!maintenance_active);}
 assert(!busy);
 puts("FMO async restore lease/progress/commit/fault/capacity regression PASS");
}
'''
production = http[http.index("struct RestoreState {"):http.index("esp_err_t cloud_action(")]
production = production.replace(function(http, "esp_err_t cloud_export("), "")
source = source.replace("PARSER", parser).replace("STAMP", function(stamp, "bool stamp_style_valid("))
source = source.replace("BARE", function(aprs, "const char *bare_callsign(")).replace("PRODUCTION", production)
with tempfile.TemporaryDirectory(prefix="fmo-restore-") as td:
    p = Path(td)
    (p / "test.cc").write_text(source)
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-misleading-indentation",
                    "-fsanitize=address,undefined", "-g", "-Icomponents/passport_fmo/src",
                    "-Itests/vendor/cjson", str(p / "test.cc"), "tests/vendor/cjson/cJSON.c",
                    "-o", str(p / "test")], cwd=root, check=True)
    subprocess.run([str(p / "test")], check=True)

page = (root / "components/passport_fmo/fmo_setup.html").read_text()
ui = page[page.index("async function waitCloudRestore("):page.index("for(const [id,action] of")]
ui_test = r'''
const assert=require('node:assert/strict');
let document={hidden:false},delays=[],messages=[],responses=[];
function say(target,text){assert.equal(target,'fmoCloudStatus');messages.push(text)}
function setTimeout(resolve,ms){delays.push(ms);resolve()}
async function api(path){assert.equal(path,'/api/restore/status');return responses.shift()}
UI
(async()=>{
 const zero={ok:true,busy:true,total_q:0,total_s:0,done_q:0,done_s:0,skip:0,status:0,message:'下载备份'};
 const done={...zero,busy:false,total_q:2,total_s:1,done_q:1,done_s:1,skip:1,status:200,message:'done'};
 responses=[{...zero,total_q:2,total_s:1,status:200,message:'合并并保存'},done];
 await waitCloudRestore(zero);assert.deepEqual(delays,[1000,1000]);
 assert.equal(responses.length,0);assert.match(messages.at(-1),/恢复完成.*1\/2.*1\/1.*未保留 1/);
 document.hidden=true;delays=[];responses=[done];await waitCloudRestore(zero);
 assert.deepEqual(delays,[10000]);
 const count=messages.length;
 await assert.rejects(waitCloudRestore({...zero,busy:false,ok:false,message:'保存失败'}),/保存失败/);
 await assert.rejects(waitCloudRestore({...zero,busy:false,message:'idle'}),/尚未开始/);
 await assert.rejects(waitCloudRestore({...done,status:'done'}),/无法识别/);
 await assert.rejects(waitCloudRestore({...done,status:503}),/done/);
 await assert.rejects(waitCloudRestore({...done,done_q:3}),/无法识别/);
 await assert.rejects(waitCloudRestore({...done,done_s:-1}),/无法识别/);
 assert.equal(messages.length,count); // Never display successful completion on errors.
 console.log('FMO restore UI polling/hidden cadence/terminal failure regression PASS');
})().catch(e=>{console.error(e);process.exitCode=1});
'''
subprocess.run(["node", "-e", ui_test.replace("UI\n", ui + "\n")], check=True)
