"""Exercise the real file JSON exporter and HTTP chunk loops without networking."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
http = (root / "components/passport_fmo/src/fmo_http.cc").read_text()
production = http[http.index("const char *cloud_request("):http.index("struct RestoreState {")]
start = http.index("esp_err_t cloud_export(")
end = http.index("const char *cloud_restore_run(", start)
production += http[start:end]
source = r'''
#include "fmo_cloud.h"
#include "fmo_keyed_flash.h"
#include "fmo_wire.h"
#include "cJSON.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <unistd.h>
using esp_err_t=int;
constexpr int ESP_OK=0,HTTP_METHOD_GET=0,HTTP_METHOD_POST=1;
constexpr int ESP_FAIL=-1;
struct httpd_req_t {};
std::string sent,content_type,cache_policy,last_error;
bool ended=false,send_ok=true;
int httpd_resp_set_type(httpd_req_t *,const char *value){content_type=value;return 0;}
int httpd_resp_set_hdr(httpd_req_t *,const char *key,const char *value){assert(!strcmp(key,"Cache-Control"));cache_policy=value;return 0;}
int httpd_resp_send_chunk(httpd_req_t *,const char *p,size_t n){
 if(!send_ok)return -1;if(p)sent.append(p,n);else ended=true;return 0;
}
int fail(httpd_req_t *,const char *message){last_error=message;return -2;}
const char *cloud_restore_url(std::string *url,std::string *){*url="https://example.invalid/restore";return nullptr;}
int64_t clock_us=0;
int64_t esp_timer_get_time(){return clock_us;}
void esp_crt_bundle_attach(){}
struct esp_http_client_config_t {
 const char *url;int method;void(*crt_bundle_attach)();bool disable_auto_redirect;
 int timeout_ms,buffer_size,buffer_size_tx;
};
struct Client{};
using esp_http_client_handle_t=Client*;
Client client;
std::string uploaded,response_text;
size_t download_at=0;
int status=200;
bool complete=true,init_ok=true,open_ok=true,read_ok=true,write_ok=true,timeout=false;
unsigned cleanups=0;
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg){
 assert(cfg->disable_auto_redirect&&cfg->crt_bundle_attach==esp_crt_bundle_attach);
 assert(cfg->buffer_size==512&&cfg->buffer_size_tx==512&&cfg->timeout_ms==5000);
 download_at=0;uploaded.clear();return init_ok?&client:nullptr;
}
void esp_http_client_cleanup(Client *){++cleanups;}
int esp_http_client_set_header(Client *,const char *key,const char *value){assert(!strcmp(key,"Content-Type")&&!strcmp(value,"application/json"));return 0;}
int esp_http_client_open(Client *,size_t){return open_ok?0:-1;}
int esp_http_client_write(Client *,const char *p,int n){
 if(timeout)clock_us+=21000000;
 if(!write_ok)return -1;n=std::min(n,7);uploaded.append(p,n);return n;
}
int esp_http_client_fetch_headers(Client *){return response_text.size();}
int esp_http_client_get_status_code(Client *){return status;}
int esp_http_client_read(Client *,char *p,int n){
 if(timeout)clock_us+=21000000;
 if(!read_ok)return -1;
 n=std::min<size_t>(std::min(n,11),response_text.size()-download_at);
 memcpy(p,response_text.data()+download_at,n);download_at+=n;return n;
}
bool esp_http_client_is_complete_data_received(Client *){return complete;}
unsigned mounts=0;
bool mount_ok=true,stage_ok=true,pages_ok=true;
int fmo_storage_acquire(bool){if(!mount_ok)return -1;++mounts;return 0;}
void fmo_storage_release(){assert(mounts);--mounts;}
std::vector<fmo::CloudQso> qso;
std::vector<fmo::PeerStampEntry> styles;
namespace fmo {
struct CloudSpool {
 std::string input;bool accept=true;
 bool ready()const{return stage_ok;}
 bool commit(){return stage_ok;}
 bool feed(const char *p,size_t n){input.append(p,n);return accept;}
};
bool cloud_call_valid(const char *call){return strnlen(call,13)<=12;}
CloudLoad cloud_qso_page(unsigned offset,CloudQso *out,unsigned limit,unsigned *total){
 if(!pages_ok)return CloudLoad::Unavailable;*total=qso.size();
 if(offset<*total)for(unsigned i=0;i<std::min(limit,*total-offset);++i)out[i]=qso[offset+i];return CloudLoad::Ready;
}
CloudLoad cloud_style_page(unsigned offset,PeerStampEntry *out,unsigned limit,unsigned *total){
 if(!pages_ok)return CloudLoad::Unavailable;*total=styles.size();
 if(offset<*total)for(unsigned i=0;i<std::min(limit,*total-offset);++i)out[i]=styles[offset+i];return CloudLoad::Ready;
}
CloudLoad cloud_qso_visit(void *ctx,bool (*visit)(void *,const CloudQso &),unsigned *total){
 if(!pages_ok)return CloudLoad::Unavailable;
 for(const auto &q:qso)if(!visit(ctx,q))return CloudLoad::Unavailable;
 *total=qso.size();return CloudLoad::Ready;
}
CloudLoad cloud_style_visit(void *ctx,bool (*visit)(void *,const PeerStampEntry &),unsigned *total){
 if(!pages_ok)return CloudLoad::Unavailable;
 for(const auto &s:styles)if(!visit(ctx,s))return CloudLoad::Unavailable;
 *total=styles.size();return CloudLoad::Ready;
}
}
PRODUCTION
std::string file_text(FILE *f){
 assert(!fseek(f,0,SEEK_SET));std::string s;char chunk[512];size_t n;
 while((n=fread(chunk,1,sizeof(chunk),f)))s.append(chunk,n);assert(!ferror(f));return s;
}
int main(){
 for(unsigned i=0;i<1000;++i){
  fmo::CloudQso q;snprintf(q.callsign,sizeof(q.callsign),"BG8Q%u",i);q.first=1800000000;q.last=1800000020;q.count=9;qso.push_back(q);
  fmo::PeerStampEntry s{};snprintf(s.callsign,sizeof(s.callsign),"BG8S%u",i);strcpy(s.style_id,"G012");styles.push_back(s);
 }
 std::string reply;
 {
  CloudSnapshot snapshot;assert(cloud_snapshot(&snapshot));assert(snapshot.qso==1000&&snapshot.styles==1000&&snapshot.size>16384);
  const auto body=file_text(snapshot.file);assert(body.size()==snapshot.size);
  auto json=cJSON_Parse(body.c_str());assert(json);
  assert(cJSON_GetArraySize(cJSON_GetObjectItem(json,"qso"))==1000);
  assert(cJSON_GetArraySize(cJSON_GetObjectItem(json,"style"))==1000);cJSON_Delete(json);
  std::string destination="https://example.invalid/backup?call=BG1ABC&pk=abc";
  auto fingerprint=body+destination;
  assert(snapshot.fingerprint(destination)==fmo::crc32(reinterpret_cast<const uint8_t*>(fingerprint.data()),fingerprint.size()));
  assert(snapshot.fingerprint(destination)!=snapshot.fingerprint(destination+"d"));
  response_text="{\"ok\":true}";
  int code=0;
  assert(!cloud_request(destination.c_str(),nullptr,&reply,4096,&code,nullptr,snapshot.file,snapshot.size));
  assert(code==200&&reply==response_text&&uploaded==body);
  assert(snapshot.verify());
  // Read-back CRC catches valid-looking changes, not just truncated files.
  assert(!fseek(snapshot.file,20,SEEK_SET));char changed='X';assert(fwrite(&changed,1,1,snapshot.file)==1&&!fflush(snapshot.file));
  assert(!snapshot.verify());
 }
 assert(!mounts&&access("./fmo-cloud-json.tmp",F_OK)!=0);
 {
  CloudSnapshot snapshot;assert(cloud_snapshot(&snapshot,"style","BG1ABC","abcdef"));
  const auto body=file_text(snapshot.file);auto json=cJSON_Parse(body.c_str());assert(json);
  assert(!strcmp(cJSON_GetObjectItem(json,"call")->valuestring,"BG1ABC"));
  assert(!strcmp(cJSON_GetObjectItem(json,"pk")->valuestring,"abcdef"));
  assert(cJSON_GetArraySize(cJSON_GetObjectItem(json,"style"))==1000&&!cJSON_GetObjectItem(json,"qso"));
  cJSON_Delete(json);
 }
 qso.clear();styles.clear();
 {CloudSnapshot snapshot;assert(cloud_snapshot(&snapshot));assert(file_text(snapshot.file)=="{\"v\":1,\"qso\":[],\"style\":[]}");}
 pages_ok=false;{CloudSnapshot snapshot;assert(!cloud_snapshot(&snapshot));}pages_ok=true;
 stage_ok=false;{CloudSnapshot snapshot;assert(!cloud_snapshot(&snapshot));}stage_ok=true;
 mount_ok=false;{CloudSnapshot snapshot;assert(!cloud_snapshot(&snapshot));}mount_ok=true;
 fmo::CloudSpool spool;response_text="BK 1 0\nQ BG1ABC 1800000000 1800000001 1\n";
 assert(!cloud_request("https://example.invalid/restore",nullptr,&reply,4096,nullptr,&spool));
 assert(reply.empty()&&spool.input==response_text);
 spool.accept=false;assert(cloud_request("https://example.invalid",nullptr,&reply,4096,nullptr,&spool));spool.accept=true;
 int code=0;status=503;assert(cloud_request("https://example.invalid",nullptr,&reply,4096,&code)&&code==503);status=200;
 complete=false;assert(cloud_request("https://example.invalid",nullptr,&reply,4096));complete=true;
 assert(cloud_request("https://example.invalid",nullptr,&reply,1));
 read_ok=false;assert(cloud_request("https://example.invalid",nullptr,&reply,4096));read_ok=true;
 write_ok=false;assert(cloud_request("https://example.invalid","{}", &reply,4096));write_ok=true;
 timeout=true;assert(cloud_request("https://example.invalid","{}", &reply,4096));timeout=false;
 open_ok=false;assert(cloud_request("https://example.invalid",nullptr,&reply,4096));open_ok=true;
 auto closed=cleanups;init_ok=false;assert(cloud_request("https://example.invalid",nullptr,&reply,4096)&&cleanups==closed);init_ok=true;
 // Full cloud export streams >1000 records to the phone without staging or
 // changing the device/cloud snapshot; incomplete responses are aborted.
 response_text="BK 1500 0\n";
 for(unsigned i=0;i<1500;++i)response_text+="Q BG9X"+std::to_string(i)+" 1800000000 1800000001 1\n";
 httpd_req_t req;assert(cloud_export(&req)==0&&ended&&sent==response_text&&mounts==0);
 assert(cache_policy=="no-store"&&content_type=="text/plain; charset=utf-8");
 sent.clear();ended=false;complete=false;
 assert(cloud_export(&req)==ESP_FAIL&&!ended);complete=true;
 sent.clear();status=503;assert(cloud_export(&req)==-2&&sent.empty());status=200;
 send_ok=false;assert(cloud_export(&req)==ESP_FAIL&&!ended);send_ok=true;
 assert(!mounts&&access("./fmo-cloud-json.tmp",F_OK)!=0);
 puts("FMO full JSON/file upload/partial chunks/CRC destination/download faults PASS");
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-cloud-transfer-") as td:
    p = Path(td)
    (p / "test.cc").write_text(source.replace("PRODUCTION", production))
    subprocess.run([
        "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-misleading-indentation",
        "-fsanitize=address,undefined", "-g", '-DFMO_CLOUD_JSON_BASE="."',
        "-Icomponents/passport_fmo/src", "-Itests/vendor/cjson", str(p / "test.cc"),
        "components/passport_fmo/src/fmo_wire.cc", "tests/vendor/cjson/cJSON.c",
        "-o", str(p / "test"),
    ], cwd=root, check=True)
    subprocess.run([str(p / "test")], cwd=p, check=True)
