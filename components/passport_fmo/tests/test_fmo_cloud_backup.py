#!/usr/bin/env python3
"""Exercise the automatic backup task with a scripted HTTP service."""
from pathlib import Path
from tempfile import TemporaryDirectory
import subprocess

root = Path(__file__).resolve().parents[3]
src = root / "components/passport_fmo/src"
transport = (src / "fmo_cloud_backup.cc").read_text()
transport = transport[transport.index("namespace {"):]
driver = r'''
#include "fmo_cloud_book.h"
#include "cJSON.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

namespace fmo {
bool enabled=false;
struct Credential { char callsign[13]="P-BI4TES"; };
enum class RevocationState { Revoked, Allowed };
bool cloud_backup_enabled(){return enabled;}
bool public_identity(std::string *key,Credential *,std::string *){key->assign(43,'A');return true;}
const char *bare_callsign(const char *call){return call+2;}
RevocationState revocation_state(const Credential &,long){return RevocationState::Allowed;}
BookLoad load_contact_book(ContactBook *out){
    out->count=1;
    std::strcpy(out->contacts[0].callsign,"BG5ABC");
    out->contacts[0].first_seen=1800000001;
    out->contacts[0].last_seen=1800000005;
    out->contacts[0].receptions=6;
    return BookLoad::Ready;
}
StampLoad load_peer_stamps(PeerStamps *){return StampLoad::Missing;}
bool stamp_style_valid(const char *s){return !std::strcmp(s,"G001");}
}
struct WifiManager {
    static WifiManager GetInstance(){return {};}
    bool HasStationIp() const{return true;}
};
bool fmo_http_busy(){return false;}
bool fmo_clock_valid(){return true;}
int64_t now_us=0;
int64_t esp_timer_get_time(){return now_us;}
enum {MALLOC_CAP_8BIT,ESP_OK=0,pdPASS=1};
unsigned free_bytes=80000;
unsigned heap_caps_get_free_size(int){return free_bytes;}
unsigned heap_caps_get_largest_free_block(int){return free_bytes/2;}
void (*pending)(void *)=nullptr;
int xTaskCreate(void(*task)(void *),const char *,int,void *,int,void *){
    assert(!pending);
    pending=task;return pdPASS;
}
void vTaskDelete(void *){}
#define ESP_LOGI(...) ((void)0)

enum esp_http_client_method_t {HTTP_METHOD_GET,HTTP_METHOD_POST};
struct esp_http_client_config_t {
    const char *url;
    esp_http_client_method_t method;
    void *crt_bundle_attach;
    bool disable_auto_redirect;
    int timeout_ms,buffer_size,buffer_size_tx;
};
void *esp_crt_bundle_attach=nullptr;
struct Reply {int code;std::string body;};
std::vector<Reply> replies;
std::vector<std::string> requests,uploads;
struct Client {
    bool post;
    Reply reply;
    size_t position=0,length=0;
    std::string sent;
};
using esp_http_client_handle_t=Client *;
Client *esp_http_client_init(const esp_http_client_config_t *cfg){
    assert(std::string_view(cfg->url).find("https://fmo.simy.live/stamp/")==0);
    assert(cfg->disable_auto_redirect&&!replies.empty());
    requests.emplace_back(cfg->url);
    Reply reply=replies.front();
    replies.erase(replies.begin());
    return new Client{cfg->method==HTTP_METHOD_POST,reply,0,0,{}};
}
int esp_http_client_set_header(Client *,const char *key,const char *value){
    assert(!std::strcmp(key,"Content-Type")&&!std::strcmp(value,"application/json"));
    return ESP_OK;
}
int esp_http_client_open(Client *c,size_t size){c->length=size;return ESP_OK;}
int esp_http_client_get_status_code(Client *c){return c->reply.code;}
int esp_http_client_fetch_headers(Client *c){
    if(c->post){assert(c->sent.size()==c->length);uploads.push_back(c->sent);}
    return c->reply.body.size();
}
int esp_http_client_write(Client *c,const char *s,size_t size){
    const size_t partial=std::min<size_t>(size,7);
    c->sent.append(s,partial);return partial;
}
int esp_http_client_read(Client *c,char *out,size_t size){
    const size_t n=std::min({size,size_t(13),c->reply.body.size()-c->position});
    std::memcpy(out,c->reply.body.data()+c->position,n);
    c->position+=n;return n;
}
bool esp_http_client_is_complete_data_received(Client *c){return c->position==c->reply.body.size();}
void esp_http_client_cleanup(Client *c){delete c;}
TRANSPORT

int main(){
    auto advance=[](int64_t seconds){now_us+=seconds*1000000;};
    auto run=[](){assert(pending);auto task=pending;pending=nullptr;task(nullptr);assert(!pending);};
    advance(20);
    fmo_cloud_backup_poll(true);
    assert(!pending);
    fmo::enabled=true;
    advance(60);
    fmo_cloud_backup_poll(false);
    assert(!pending);
    free_bytes=32000;
    fmo_cloud_backup_poll(true);
    assert(!pending);
    advance(60);
    free_bytes=80000;
    fmo_cloud_backup_poll(true);
    fmo_cloud_backup_poll(false);
    run();
    assert(requests.empty());
    advance(60);
    replies={{200,"BK 1 0\n"}};
    fmo_cloud_backup_poll(true);
    run();
    assert(uploads.empty()&&replies.empty());
    advance(300);
    replies={{200,"BK 1 1\nQ BG5XYZ 1800000000 1800000001 3\nS BG5XYZ G001 1800000001\n"},{204,""},
             {200,"BK 2 1\nQ BG5XYZ 1800000000 1800000001 3\nQ BG5ABC 1800000001 1800000005 6\nS BG5XYZ G001 1800000001\n"}};
    fmo_cloud_backup_poll(true);
    run();
    assert(replies.empty()&&requests.size()==4&&uploads.size()==1);
    assert(uploads.back().find("BG5XYZ")!=std::string::npos&&uploads.back().find("BG5ABC")!=std::string::npos);
    fmo_cloud_backup_changed();
    fmo_cloud_backup_poll(true);
    assert(!pending);
    advance(300);
    replies={{200,"BK 1 0\nQ BG5ABC 1800000001 1800000005 6\n"}};
    fmo_cloud_backup_poll(true);
    run();
    assert(replies.empty()&&uploads.size()==1);
}
'''
with TemporaryDirectory(prefix="passport-fmo-cloud-") as tmp:
    code = Path(tmp) / "test.cc"
    executable = Path(tmp) / "test"
    code.write_text(driver.replace("TRANSPORT", transport))
    subprocess.run([
        "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
        "-I"+str(src), "-Itests/vendor/cjson", str(code), str(src/"fmo_cloud_book.cc"),
        "tests/vendor/cjson/cJSON.c", "-o", str(executable)
    ], cwd=root, check=True)
    subprocess.run([executable], check=True)
print("FMO automatic cloud backup: idle and heap gates, cancellation, truncated GET, partial POST, merge, readback and change scheduling PASS")
