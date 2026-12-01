"""0.6.18 wire interop, guest NVS fault gates and actual sentinel callback."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
sentinel = (root / "components/passport_fmo/src/fmo_sentinel.cc").read_text()
start = sentinel.index("void on_mqtt_event(")
end = sentinel.index("\nbool stop_locked(", start)
callback = sentinel[start:end]
nvs = r'''
#pragma once
#include <cstddef>
using nvs_handle_t=int;
constexpr int ESP_OK=0,ESP_ERR_NVS_NOT_FOUND=1,NVS_READONLY=0,NVS_READWRITE=1;
int nvs_open(const char*,int,nvs_handle_t*);
int nvs_get_blob(nvs_handle_t,const char*,void*,size_t*);
int nvs_set_blob(nvs_handle_t,const char*,const void*,size_t);
int nvs_get_str(nvs_handle_t,const char*,char*,size_t*);
int nvs_erase_key(nvs_handle_t,const char*);
int nvs_commit(nvs_handle_t);
void nvs_close(nvs_handle_t);
'''
source = r'''
#include "fmo_store.h"
#include "fmo_aprs.h"
#include "fmo_mqtt.h"
#include "fmo_wire.h"
#include "fmo_revocation.h"
#include "fmo_dm.h"
#include "nvs.h"
#include <sodium.h>
#include <cassert>
#include <cstring>
#include <map>
#include <vector>
#include <cstdio>
#include <new>
extern const char fmo_root_start[] asm("_binary_passport_root_json_start");
const char fmo_root_start[] = "{}";
std::map<std::string,std::vector<uint8_t>> db,pending;
bool fail_read=false,fail_write=false,fail_commit=false,valid_cert=true;
int nvs_open(const char *ns,int,int *h){assert(!strcmp(ns,"fmo_os"));*h=1;return 0;}
int nvs_get_blob(int,const char *key,void *out,size_t *n){
 if(fail_read)return -1;
 auto it=db.find(key);if(it==db.end())return ESP_ERR_NVS_NOT_FOUND;
 if(!out){*n=it->second.size();return 0;}
 if(*n<it->second.size())return -1;
 *n=it->second.size();memcpy(out,it->second.data(),*n);return 0;
}
int nvs_set_blob(int,const char *key,const void *data,size_t n){
 if(fail_write)return -1;
 const auto *p=static_cast<const uint8_t*>(data);pending[key]={p,p+n};return 0;
}
int nvs_commit(int){if(fail_commit)return -1;for(auto &p:pending)db[p.first]=p.second;pending.clear();return 0;}
void nvs_close(int){}
void esp_fill_random(void *out,size_t n){memset(out,0x42,n);}
namespace fmo {
SessionRevocation gate=SessionRevocation::Allowed;
SessionRevocation revocation_bound_session_state(uint32_t,uint32_t){return gate;}
bool verify_bundle(const uint8_t*,size_t,const char*,const uint8_t*,uint32_t,Credential *out,std::string*){
 if(!valid_cert)return false;
 *out={};strcpy(out->callsign,"P-BG0TEST");out->uid=9610042;out->expires=UINT32_MAX;
 out->intermediate_json="{}";out->user_json="{}";return true;
}
}
using esp_event_base_t=const char*;
struct Event {int client=1;const char *topic=nullptr,*data=nullptr;int topic_len=0,data_len=0,current_data_offset=0,total_data_len=0;};
using esp_mqtt_event_handle_t=Event*;
enum {MQTT_EVENT_CONNECTED=1,MQTT_EVENT_DISCONNECTED,MQTT_EVENT_ERROR,MQTT_EVENT_DATA};
constexpr int pdTRUE=1,pdPASS=1,kMaxFrameBytes=640,kBreakinTaskStack=2048;
#define pdMS_TO_TICKS(n) (n)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
fmo::MqttInbox s_inbox;fmo::MuteList s_mutelist;
fmo::Relay s_relay;bool s_relay_builtin=true;
std::atomic<bool> s_mqtt_error{false},s_mqtt_connected{false},s_stop_requested{false},s_breakin_running{false};
uint32_t s_self_uid=42;uint8_t assembly[fmo::kPacketMax];uint8_t *s_assembly=assembly;
std::atomic<uint32_t> s_identity_expires{UINT32_MAX},s_revocation_epoch{1};
std::atomic<bool> s_dm_reset{false};
std::vector<std::string> subscriptions;
int esp_mqtt_client_subscribe(int,const char *s,int){subscriptions.emplace_back(s);return 0;}
int64_t esp_timer_get_time(){return 100000000;}
int s_ring_mutex=1;
struct FrameRing {unsigned count=0;bool direct=false;void push_frame(uint32_t,uint32_t,uint8_t,const char*,const uint8_t*,uint16_t,bool dm=false){++count;direct=dm;}};
FrameRing *s_ring=nullptr;
int xSemaphoreTake(int,int){return pdTRUE;}void xSemaphoreGive(int){}
void breakin_task(void*){}
int xTaskCreate(void (*)(void*),const char*,int,void*,int,void*){return pdPASS;}
void spawn_breakin(){s_breakin_running=true;}
void notify_breakin(){}
CALLBACK
int main(){
 assert(sodium_init()>=0);std::string error,pub;fmo::Credential identity;uint8_t sk[64]{};
 assert(fmo::sentinel_wake_enabled());assert(fmo::set_sentinel_wake_enabled(false)&&!fmo::sentinel_wake_enabled());
 fail_commit=true;assert(!fmo::set_sentinel_wake_enabled(true));fail_commit=false;pending.clear();
 assert(!fmo::sentinel_wake_enabled());assert(fmo::set_sentinel_wake_enabled(true)&&fmo::sentinel_wake_enabled());
 assert(!fmo::auto_sync_enabled());assert(fmo::set_auto_sync_enabled(true)&&fmo::auto_sync_enabled());
 fail_commit=true;assert(!fmo::set_auto_sync_enabled(false));fail_commit=false;pending.clear();
 assert(fmo::auto_sync_enabled());assert(fmo::set_auto_sync_enabled(false)&&!fmo::auto_sync_enabled());
 assert(fmo::create_identity(&error));auto seed=db["seed"];
 assert(!fmo::load_identity(&identity,sk,&error));
 assert(!fmo::save_callsign("P-BG0TEST",&error)&&!fmo::save_callsign("BG0TEST-1",&error));
 assert(fmo::save_callsign("bg0test",&error)&&fmo::guest_identity_available());
 assert(fmo::load_identity(&identity,sk,&error)&&identity.user_json.empty()&&identity.uid);
 assert(!strcmp(identity.callsign,"P-BG0TEST"));for(auto x:sk)assert(!x);
 assert(!fmo::public_identity(&pub,&identity,&error)&&!pub.empty());
 std::string ticket;assert(!fmo::make_roll_ticket(0,&ticket,&error));
 assert(fmo::make_roll_ticket(1800000000,&ticket,&error));uint8_t proof[104]{};size_t proof_n=0;
 assert(fmo::unbase64(ticket.c_str(),proof,sizeof(proof),&proof_n)&&proof_n==104);
 uint8_t pk[32]{};size_t pk_n=0;assert(fmo::unbase64(pub.c_str(),pk,sizeof(pk),&pk_n)&&pk_n==32&&!memcmp(proof,pk,32));
 uint64_t ticket_time=0;for(unsigned i=32;i<40;++i)ticket_time=(ticket_time<<8)|proof[i];assert(ticket_time==1800000000);
 assert(crypto_sign_verify_detached(proof+40,proof,40,pk)==0);proof[39]^=1;assert(crypto_sign_verify_detached(proof+40,proof,40,pk)!=0);
 char call[13]{};assert(fmo::load_callsign(call)&&!strcmp(call,"BG0TEST"));
 fail_write=true;assert(!fmo::save_callsign("BG0OTHER",&error));fail_write=false;
 assert(fmo::load_callsign(call)&&!strcmp(call,"BG0TEST"));
 fail_commit=true;assert(!fmo::save_callsign("BG0OTHER",&error));fail_commit=false;pending.clear();
 assert(fmo::load_callsign(call)&&!strcmp(call,"BG0TEST")&&db["seed"]==seed);
 db["cert"]={'x'};valid_cert=false;
 assert(!fmo::load_identity(&identity,sk,&error)&&!fmo::guest_identity_available());
 assert(!fmo::save_callsign("BG0OTHER",&error)); // Never fall back from bad/expired cert.
 valid_cert=true;assert(fmo::load_identity(&identity,sk,&error)&&!identity.user_json.empty());
 db.erase("call");assert(fmo::save_callsign("BG0TEST",&error)); // Upgrade old certified NVS.
 assert(!fmo::save_callsign("BG0OTHER",&error));
 db.erase("cert");assert(fmo::save_callsign("BG0OTHER",&error));
 assert(!fmo::import_certificate(reinterpret_cast<const uint8_t*>("[]"),2,&error)&&!db.count("cert"));
 assert(fmo::save_callsign("BG0TEST",&error)&&fmo::import_certificate(reinterpret_cast<const uint8_t*>("[]"),2,&error));
 fail_read=true;assert(!fmo::load_identity(&identity,sk,&error)&&!fmo::guest_identity_available());fail_read=false;
 uint8_t audio[]={1,2};fmo::Packet packet;packet.uid=100;packet.count=1;packet.frames[0]={1,audio,2,1};
 assert(fmo::voice_header_callsign("P-BG0TEST",true,packet.callsign)&&!strcmp(packet.callsign,"P.BG0TEST"));
 uint8_t wire[fmo::kPacketMax];const auto bytes=fmo::write_packet(wire,sizeof(wire),packet);assert(bytes);
 fmo::Packet decoded;assert(fmo::parse_packet(wire,bytes,&decoded)&&!strcmp(decoded.callsign,"P-BG0TEST"));
 wire[11]='.';wire[10]='B';assert(!fmo::parse_packet(wire,bytes,&decoded));
 assert(fmo::voice_header_callsign("BG0TEST",false,call)&&!strcmp(call,"P-BG0TEST"));
 assert(!fmo::voice_header_callsign("BG0<TEST",true,call));
 Event e;on_mqtt_event(nullptr,nullptr,MQTT_EVENT_CONNECTED,&e);
 assert(subscriptions.size()==3&&subscriptions[1]=="FMO/REGU/MUTELIST/#"&&subscriptions[2]=="FMO/DM/42");
 auto feed=[&](const char *topic,const uint8_t *data,size_t n){e.topic=topic;e.topic_len=strlen(topic);e.data=reinterpret_cast<const char*>(data);e.data_len=e.total_data_len=n;e.current_data_offset=0;on_mqtt_event(nullptr,nullptr,MQTT_EVENT_DATA,&e);};
 fmo::voice_header_callsign("BG0TEST",true,packet.callsign);fmo::write_packet(wire,sizeof(wire),packet);
 feed("FMO/REGU/MUTELIST/BG0TEST",audio,1);
 feed("FMO/RAW",wire,bytes);assert(!s_ring&&!s_breakin_running);
 feed("FMO/REGU/MUTELIST/BG0TEST",audio,0);
 feed("FMO/RAW",wire,bytes);assert(s_ring&&s_ring->count==1&&s_breakin_running);
 fmo::gate=fmo::SessionRevocation::Revoked;
 feed("FMO/RAW",wire,bytes);assert(s_ring->count==1&&s_mqtt_error&&s_stop_requested);
 fmo::gate=fmo::SessionRevocation::Allowed;s_mqtt_error=false;s_stop_requested=false;
 s_identity_expires=0;
 feed("FMO/RAW",wire,bytes);assert(s_ring->count==1&&s_mqtt_error&&s_stop_requested);
 s_identity_expires=UINT32_MAX;
 s_stop_requested=false;s_mqtt_error=false;
 const char *hello="DMHELLO,100,BG0TEST";
 feed("FMO/DM/43",reinterpret_cast<const uint8_t*>(hello),strlen(hello));assert(s_ring->count==1);
 feed("FMO/DM/42",reinterpret_cast<const uint8_t*>(hello),strlen(hello));assert(s_ring->count==2&&s_ring->direct);
 feed("FMO/DM/42",wire,bytes);assert(s_ring->count==3&&s_ring->direct);
 feed("FMO/REGU/MUTELIST/BG0TEST",audio,1);
 on_mqtt_event(nullptr,nullptr,MQTT_EVENT_DISCONNECTED,&e);assert(!s_mutelist.is_muted("BG0TEST"));
 delete s_ring;
 const std::string notice="#JWT: "+std::string(64,'a')+"\r\n";
 assert(fmo::guest_secret_from_notice(notice.data(),notice.size()));
 std::string jwt_before,jwt_after;strcpy(identity.callsign,"P-BG0TEST");
 assert(fmo::guest_jwt_password(identity,1800000000,&jwt_before));
 for(const std::string &bad:std::vector<std::string>{"JWT: "+std::string(64,'b'),"#JWT: short","#JWT: "+std::string(64,'z'),notice+notice}){
  assert(!fmo::guest_secret_from_notice(bad.data(),bad.size()));
  assert(fmo::guest_jwt_password(identity,1800000000,&jwt_after)&&jwt_after==jwt_before);
 }
 const std::string changed="#JWT: "+std::string(64,'b');
 assert(fmo::guest_secret_from_notice(changed.data(),changed.size()));
 assert(fmo::guest_jwt_password(identity,1800000000,&jwt_after)&&jwt_after!=jwt_before);
 puts("FMO 0.6.18: P. TX/RX, canonical QSO call, absent-only guest identity, locked/mismatched certificates, NVS faults, public JWT rotation and actual muted sentinel callback PASS");
}
'''.replace("CALLBACK", callback)
with tempfile.TemporaryDirectory(prefix="fmo-parity-") as td:
    p = Path(td)
    (p / "nvs.h").write_text(nvs)
    (p / "esp_random.h").write_text("#pragma once\n#include <cstddef>\nvoid esp_fill_random(void*,size_t);\n")
    (p / "test.cc").write_text(source)
    # Isolate storage fault tests from certificate parsing (the existing
    # test_fmo suite independently verifies real Ed25519 bundles).
    subprocess.run([
        "c++", "-std=c++17", "-fsanitize=address,undefined",
        "-ffunction-sections", "-fdata-sections", "-Dverify_bundle=actual_verify_bundle",
        "-Icomponents/passport_fmo/src", "-Itests/vendor/cjson",
        "-c", "components/passport_fmo/src/fmo_crypto.cc", "-o", str(p / "crypto.o"),
    ], cwd=root, check=True)
    subprocess.run([
        "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
        "-Wno-misleading-indentation", "-Wno-unused-variable",
        "-fsanitize=address,undefined", "-ffunction-sections", "-fdata-sections", "-g",
        "-I" + str(p), "-Imain", "-Icomponents/passport_fmo/src", "-Itests/vendor/cjson",
        str(p / "test.cc"), "components/passport_fmo/src/fmo_store.cc",
        "components/passport_fmo/src/fmo_wire.cc", str(p / "crypto.o"),
        "components/passport_fmo/src/fmo_aprs.cc", "tests/vendor/cjson/cJSON.c",
        "-Wl,--gc-sections", "-lsodium", "-o", str(p / "test"),
    ], cwd=root, check=True)
    subprocess.run([str(p / "test")], cwd=root, check=True)
