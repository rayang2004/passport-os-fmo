"""Actual MQTT callback routing and bounded fragment assembly; no broker needed."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[3]
s=(root/'components/passport_fmo/src/app_fmo.cc').read_text()
http_header=(root/'components/passport_fmo/src/fmo_http.h').read_text()
mute_result=next(line for line in http_header.splitlines() if line.startswith('enum class FmoMuteResult'))
def function(signature):
 start=s.index(signature);opening=s.index('{',start);depth=1;i=opening+1
 while depth:
  if s[i]=='{':depth+=1
  elif s[i]=='}':depth-=1
  i+=1
 return s[start:i]
source=r'''
#include "fmo_mqtt.h"
#include "fmo_active_stations.h"
#include "fmo_dm_wire.h"
#include "fmo_wire.h"
#include "fmo_crypto.h"
#include "fmo_aprs.h"
#include <ctime>
#include <cstdio>
#include <algorithm>
#include <cassert>
#include <string>
#include <vector>
#include <random>
#include <memory>
struct Raw {uint16_t size;bool direct;uint8_t data[fmo::kPacketMax];};
using esp_event_base_t=const char *;
enum {MQTT_ERROR_TYPE_CONNECTION_REFUSED=1};
struct MqttError {int error_type=0,connect_return_code=0;};
using esp_mqtt_client_handle_t=int;
struct Event {bool retain=false;MqttError *error_handle=nullptr;int client=1;const char *topic=nullptr,*data=nullptr;int topic_len=0,data_len=0,current_data_offset=0,total_data_len=0,msg_id=0;};
using esp_mqtt_event_handle_t=Event *;
enum {MQTT_EVENT_CONNECTED=1,MQTT_EVENT_DISCONNECTED,MQTT_EVENT_ERROR,MQTT_EVENT_DATA,MQTT_EVENT_SUBSCRIBED};
std::atomic<bool> connected{false},stop_requested{false},talk_requested{false},main_needs_refresh{false};
std::atomic<fmo::MqttConnection> mqtt_connection{fmo::MqttConnection::Connecting};
std::atomic<uint32_t> dm_local_uid{0},dm_peer_uid{0},dm_entitled_until{0},mqtt_relay_uid{0};std::atomic<bool> dm_hangup{false},dm_remote_bye{false},dm_initiated{false};constexpr int kDmSubscriptionReady=-1,kDmSubscriptionDenied=-2;std::atomic<int> dm_subscription{0};fmo::DmInvitation dm_invitation;
fmo::MqttInbox mqtt_inbox;fmo::NodeConnections mqtt_connections;auto mqtt_mutelist=std::make_unique<fmo::MuteList>();
std::unique_ptr<fmo::LinkQsoInbox> link_qso;
std::mutex mute_mqtt_lifetime;unsigned mute_relay_session=1;
uint8_t storage[fmo::kPacketMax];uint8_t *assembly=storage;int queue=1,mqtt=1,worker=1;
std::vector<Raw> received;std::vector<std::string> subscriptions;unsigned stopped=0,destroyed=0,worker_wakes=0;
std::string published_topic,queued_mutes;
int esp_mqtt_client_enqueue(int,const char *topic,const char *list,int length,int qos,int retain,bool store){
 assert(std::string_view(topic)==fmo::kMuteTopic&&qos==1&&!retain&&!store);
 queued_mutes.assign(list,length);
 return 7;
}
int esp_mqtt_client_publish(int,const char *topic,const char *,int,int,int){published_topic=topic;return 0;}
int esp_mqtt_client_subscribe(int,const char *topic,int){subscriptions.emplace_back(topic);return subscriptions.size();}
void esp_mqtt_client_stop(int){++stopped;}void esp_mqtt_client_destroy(int){++destroyed;}
void xQueueSend(int,const Raw *raw,int){received.push_back(*raw);}void xQueueReset(int){received.clear();}
void xTaskNotifyGive(int){++worker_wakes;}
int64_t mono=100000000;int64_t esp_timer_get_time(){return mono;}

struct esp_mqtt_client_config_t {
 struct {struct {const char *uri=nullptr;} address;} broker;
 struct {const char *client_id=nullptr,*username=nullptr;struct {const char *password=nullptr;} authentication;} credentials;
 struct {int keepalive=0,protocol_ver=0;} session;
 struct {bool disable_auto_reconnect=false;int timeout_ms=0;} network;
 struct {int stack_size=0;} task;
 struct {int size=0,out_size=0;} buffer;
};
constexpr int MQTT_PROTOCOL_V_3_1_1=4,ESP_EVENT_ANY_ID=-1,ESP_OK=0;
using esp_mqtt_event_id_t=int;
bool auth_ok=true,init_ok=true,register_ok=true,start_ok=true;
unsigned auth_calls=0,init_calls=0;
std::string captured_id,captured_user,captured_password,captured_uri;
uint32_t mock_entitled_until=0;
bool mock_qso_enabled=false;
namespace fmo {
bool link_qso_enabled(){return mock_qso_enabled;}
uint32_t load_direct_call_entitlement(const Credential &,uint32_t){return mock_entitled_until;}
bool auth_password(const Credential &,const uint8_t *,const Relay &,uint32_t,std::string *password){++auth_calls;if(!auth_ok)return false;*password="signed-proof-fixture";return true;}
bool guest_jwt_password(const Credential &,uint32_t,std::string *password){++auth_calls;if(!auth_ok)return false;*password="guest-jwt-fixture";return true;}
Relay builtin_relay(){Relay r{};strcpy(r.host,kBuiltinRelayHost);strcpy(r.callsign,kBuiltinRelayCallsign);strcpy(r.name,kBuiltinRelayName);r.uid=0;r.port=kBuiltinRelayPort;return r;}
bool is_builtin_relay(const Relay &r){return r.uid==0&&r.port==kBuiltinRelayPort&&!strcmp(r.host,kBuiltinRelayHost);}
void mqtt_username_for_relay(const Credential &c,const Relay &r,char out[20]){if(is_builtin_relay(r))snprintf(out,20,"P-%.12s",bare_callsign(c.callsign));else snprintf(out,20,"%.12s",c.callsign);}
}
int esp_mqtt_client_init(const esp_mqtt_client_config_t *c){
 ++init_calls;if(!init_ok)return 0;
 assert(c->credentials.client_id);captured_id=c->credentials.client_id;captured_user=c->credentials.username;captured_password=c->credentials.authentication.password;captured_uri=c->broker.address.uri;
 assert(c->session.keepalive==30&&c->session.protocol_ver==MQTT_PROTOCOL_V_3_1_1&&c->network.disable_auto_reconnect&&c->network.timeout_ms==1500&&c->task.stack_size==6144&&c->buffer.size==2048&&c->buffer.out_size==8192);return 1;
}
int esp_mqtt_client_register_event(int,int,void (*)(void *,esp_event_base_t,int32_t,void *),void *){return register_ok?0:-1;}
int esp_mqtt_client_start(int){return start_ok?0:-1;}
'''+function('int subscribe_dm(')+'\n'+function('void event(void *')+'\n'+function('void close_mqtt(')+'\n'+function('bool start_mqtt(')+'\n'+function('bool publish_fmo_voice(')+'\n'+mute_result+'\n'+function('bool fmo_app_get_mutes(')+'\n'+function('FmoMuteResult fmo_app_change_mute(')+r'''
int main(){
 Event e;
 using State=fmo::MqttConnection;
 MqttError error{MQTT_ERROR_TYPE_CONNECTION_REFUSED,5};e.error_handle=&error;
 event(nullptr,nullptr,MQTT_EVENT_ERROR,&e);assert(mqtt_connection==State::AuthenticationRejected);
 event(nullptr,nullptr,MQTT_EVENT_DISCONNECTED,&e);assert(mqtt_connection==State::AuthenticationRejected);
 error.connect_return_code=3;event(nullptr,nullptr,MQTT_EVENT_ERROR,&e);assert(mqtt_connection==State::BrokerRejected);
 e.error_handle=nullptr;event(nullptr,nullptr,MQTT_EVENT_ERROR,&e);assert(mqtt_connection==State::TransportFailed);
 event(nullptr,nullptr,MQTT_EVENT_CONNECTED,&e);assert(mqtt_connection==State::Online);assert(connected&&subscriptions.size()==4&&subscriptions[0]=="FMO/RAW"&&subscriptions[1]=="FMO/REGU/MUTELIST/#"&&subscriptions[2]=="$SYS/brokers/+/stats/connections/count"&&subscriptions[3]=="FMO/SERVER_INFO");
 // Match FMO Passport v0.6.24: stale/transient connect-refused while link is up must be ignored.
 error.connect_return_code=5;e.error_handle=&error;
 event(nullptr,nullptr,MQTT_EVENT_ERROR,&e);assert(connected&&mqtt_connection==State::Online);
 e.error_handle=nullptr;
 auto feed=[&](const char *topic,const char *data,int n,int offset,int total){e.topic=topic;e.topic_len=topic?strlen(topic):0;e.data=data;e.data_len=n;e.current_data_offset=offset;e.total_data_len=total;event(nullptr,nullptr,MQTT_EVENT_DATA,&e);};
 uint32_t count=777;assert(!mqtt_connections.read(mono,&count));
 const unsigned wakes_before=worker_wakes;
 feed("FMO/RAW","ab",2,0,4);assert(received.empty()&&worker_wakes==wakes_before);feed(nullptr,"cd",2,2,4);assert(received.size()==1&&worker_wakes==wakes_before+1&&received[0].size==4&&!memcmp(received[0].data,"abcd",4));
 const char *topic="$SYS/brokers/emqx@127.0.0.1/stats/connections/count";
 feed(topic,"1",1,0,3);assert(!mqtt_connections.read(mono,&count));feed(nullptr,"23",2,1,3);assert(mqtt_connections.read(mono,&count)&&count==123&&received.size()==1);
 for(const char *bad:{"-1","+1","1.0"," 1","1 ","{}","4294967296","12345678901"}){feed(topic,bad,strlen(bad),0,strlen(bad));assert(mqtt_connections.read(mono,&count)&&count==123&&received.size()==1);}
 feed(topic,"4294967295",10,0,10);assert(mqtt_connections.read(mono,&count)&&count==UINT32_MAX);
 feed(topic,"0",1,0,1);assert(mqtt_connections.read(mono,&count)&&count==0);
 assert(mqtt_connections.read(mono+120000000,&count)&&!mqtt_connections.read(mono+121000000,&count)&&!mqtt_connections.read(mono-1000000,&count));
 for(const char *bad:{"FMO/PROFILE","FMO/RAW/X","$SYS/brokers//stats/connections/count","$SYS/brokers/x/y/stats/connections/count","$SYS/brokers/+/stats/connections/count","$SYS/brokers/x/stats/connections/countX","$SYS/brokers/x/stats/sessions/count"}){feed(bad,"ABCD",4,0,4);assert(received.size()==1);}
 feed(topic,"1",1,0,2);feed("$SYS/brokers/other/stats/connections/count","2",1,1,2);assert(mqtt_connections.read(mono,&count)&&count==0);
 feed("FMO/RAW","ab",2,0,4);feed(topic,"8",1,0,1);feed(nullptr,"cd",2,2,4);assert(received.size()==1&&mqtt_connections.read(mono,&count)&&count==8);
 const unsigned before_card=worker_wakes;
 feed("FMO/QSO/UID/123","{}",2,0,2);
 feed("RFLINK/v1/qsl/123/meta","{}",2,0,2);
 feed("RFLINK/v1/qsl/123/image","AB",2,0,4);
 feed(nullptr,"CD",2,2,4);
 assert(received.size()==1&&worker_wakes==before_card);
 feed("FMO/RAW","1234",4,0,4);assert(received.size()==2);
 feed("FMO/RAW","x",1,0,1401);feed("FMO/RAW","x",1,-1,1);feed("FMO/RAW","xx",2,0,1);assert(received.size()==2);
 feed("FMO/RAW","x",1,0,2);feed(nullptr,"y",1,1,3);assert(received.size()==2);
 e.data=nullptr;e.data_len=1;e.topic="FMO/RAW";e.topic_len=7;e.total_data_len=1;e.current_data_offset=0;event(nullptr,nullptr,MQTT_EVENT_DATA,&e);assert(received.size()==2);
 stop_requested=true;feed("FMO/RAW","zz",2,0,2);assert(received.size()==2);stop_requested=false;
 feed("FMO/REGU/MUTELIST/BG1BAD","1",1,0,1);assert(mqtt_mutelist->is_muted("BG1BAD")&&mqtt_mutelist->is_muted("P-BG1BAD")&&!mqtt_mutelist->is_muted("BG1OK"));
 feed("FMO/REGU/MUTELIST/BG1BAD","",0,0,0);assert(!mqtt_mutelist->is_muted("BG1BAD"));
 feed("FMO/REGU/MUTELIST/P-BG2BAD","mute",4,0,4);assert(mqtt_mutelist->is_muted("BG2BAD"));
 assert(fmo_app_change_mute("BG1OK",true,1)==FmoMuteResult::NoSnapshot);
 feed(fmo::kMuteTopic,"BG1",3,0,13);
 feed(nullptr,"BAD,BG2BAD",10,3,13);
 char calls[32][13]{};
 unsigned muted_count=0,relay_session=0;
 bool known=false;
 assert(fmo_app_get_mutes(calls,&muted_count,&known,&relay_session)&&known&&muted_count==2&&relay_session==1);
 assert(fmo_app_change_mute("BG1OK",true,2)==FmoMuteResult::RelayChanged&&queued_mutes.empty());
 assert(fmo_app_change_mute("BG1OK",true,relay_session)==FmoMuteResult::Submitted&&queued_mutes=="BG1BAD,BG2BAD,BG1OK");
 assert(!mqtt_mutelist->is_muted("BG1OK"));
 assert(fmo_app_change_mute("BG2BAD",false,1)==FmoMuteResult::Pending);
 feed(fmo::kMuteTopic,"BG1BAD,BG2BAD,BG1OK",19,0,19);
 assert(mqtt_mutelist->is_muted("BG1OK"));
 assert(fmo_app_change_mute("BG1OK",true,1)==FmoMuteResult::Unchanged);
 assert(fmo_app_change_mute("BG2BAD",false,1)==FmoMuteResult::Submitted&&queued_mutes=="BG1BAD,BG1OK");
 feed(fmo::kMuteTopic,"BG1BAD,",7,0,7);
 assert(mqtt_mutelist->is_muted("BG2BAD"));
 feed(fmo::kMuteTopic,"",0,0,0);
 assert(mqtt_mutelist->size()==0&&mqtt_mutelist->snapshot().known);
 feed(fmo::kMuteTopic,"BG2BAD",6,0,6);
 puts("FMO roll mute: fragmented whole list, update/removal, relay binding and broadcast-only confirmation PASS");
 event(nullptr,nullptr,MQTT_EVENT_DISCONNECTED,&e);assert(!connected&&!mqtt_connections.read(mono,&count)&&!mqtt_mutelist->is_muted("BG2BAD"));
 event(nullptr,nullptr,MQTT_EVENT_CONNECTED,&e);assert(!mqtt_connections.read(mono,&count));feed(topic,"9",1,0,1);assert(mqtt_connections.read(mono,&count)&&count==9);
 mqtt=1;close_mqtt();assert(!connected&&!talk_requested&&stopped==1&&destroyed==1&&received.empty()&&!mqtt_connections.read(mono,&count)&&mqtt_inbox.kind==fmo::MqttKind::None);
 fmo::Credential identity;strcpy(identity.callsign,"BG0TEST");fmo::Relay relay;strcpy(relay.host,"relay.example.test");relay.port=1883;uint8_t secret[64]{};std::string uri,password;
 assert(start_mqtt(identity,secret,relay,&uri,&password));assert(captured_id=="PASSPORT-BG0TEST"&&captured_user=="BG0TEST"&&captured_password=="signed-proof-fixture"&&captured_uri=="mqtt://relay.example.test:1883");close_mqtt();
 strcpy(identity.callsign,"BG0TEST/P123");assert(start_mqtt(identity,secret,relay,&uri,&password)&&captured_id=="PASSPORT-BG0TEST/P123");close_mqtt();
 strcpy(identity.callsign,"P-BG0TEST");assert(start_mqtt(identity,secret,relay,&uri,&password)&&captured_id=="PASSPORT-BG0TEST"&&captured_user=="P-BG0TEST");close_mqtt();
 const auto builtin=fmo::builtin_relay();
 strcpy(identity.callsign,"BG0TEST");assert(start_mqtt(identity,secret,builtin,&uri,&password)&&captured_id=="PASSPORT-BG0TEST"&&captured_user=="P-BG0TEST"&&captured_password=="guest-jwt-fixture"&&captured_uri=="mqtt://fmo.simy.asia:1883");close_mqtt();
 strcpy(identity.callsign,"P-BG0TEST");assert(start_mqtt(identity,secret,builtin,&uri,&password)&&captured_id=="PASSPORT-BG0TEST"&&captured_user=="P-BG0TEST"&&captured_password=="guest-jwt-fixture");close_mqtt();
 const auto inits=init_calls;auth_ok=false;assert(!start_mqtt(identity,secret,relay,&uri,&password)&&init_calls==inits);auth_ok=true;
 init_ok=false;assert(!start_mqtt(identity,secret,relay,&uri,&password)&&!mqtt);init_ok=true;
 auto destructions=destroyed;register_ok=false;assert(!start_mqtt(identity,secret,relay,&uri,&password)&&!mqtt&&destroyed==destructions+1);register_ok=true;
 destructions=destroyed;start_ok=false;assert(!start_mqtt(identity,secret,relay,&uri,&password)&&!mqtt&&destroyed==destructions+1);start_ok=true;
 puts("FMO MQTT identity: actual startup config, PASSPORT-callsign ID, distinct username and signed credential, SDK-copied strings, longest callsign and init/register/start/auth failure cleanup PASS");
 // Fuzz fragment metadata, lengths and routes under ASan/UBSan. No allocations
 // or queueing are performed by the production assembler itself.
 fmo::MqttInbox inbox;uint8_t buffer[32];std::mt19937 rng(43);char data[32]{};
 for(unsigned i=0;i<20000;++i){const char *name=i%3==0?topic:i%3==1?"FMO/RAW":"OTHER";inbox.feed(name,strlen(name),data,int(rng()%35)-1,int(rng()%35)-1,int(rng()%35)-1,buffer,sizeof(buffer));}
 inbox.reset();assert(inbox.feed("FMO/RAW",7,"a",1,0,2,buffer,sizeof(buffer))==fmo::MqttKind::None);assert(inbox.feed(nullptr,0,"b",1,1,2,buffer,1)==fmo::MqttKind::None);
 mqtt_connections.update(1,-1);assert(!mqtt_connections.read(0,&count));
 fmo::ActiveStations stations;
 assert(!stations.heard(0,0,"NOUID",1));
 assert(!stations.heard(1,0,"",1));
 for(unsigned uid=1;uid<=33;++uid)assert(stations.heard(uid,222,"BG5ABC",uid));
 assert(stations.count==32&&stations.entries[0].uid==33&&stations.entries[31].uid==2);
 assert(!stations.heard(33,222,"BG5ABC",34));
 assert(stations.heard(10,223,"BG5ABC",35));
 assert(stations.entries[0].uid==10&&stations.entries[0].relay_uid==223);
 assert(stations.prune(fmo::ActiveStations::max_age_us+34)&&stations.count==1);
 assert(stations.prune(fmo::ActiveStations::max_age_us+35)&&stations.count==0);
 puts("FMO active stations: latest-first, UID deduplication, route refresh, eviction and monotonic expiry PASS");
 fmo::DmHello dm;
 char hello[32];
 assert(fmo::make_dm_hello(UINT32_MAX,"P-BG0TEST/12",hello));
 assert(fmo::parse_dm_hello(hello,&dm)&&dm.uid==UINT32_MAX&&!strcmp(dm.callsign,"P-BG0TEST/12"));
 for(const char *invalid:{"DMHELLO,4294967296,BG0TEST","DMHELLO,01,BG0TEST","DMHELLO,0,BG0TEST","DMHELLO,1,","DMHELLO,1,BG0TEST,EXTRA","DMBYE","DMHELLO,1,bg0test"}){
    assert(!fmo::parse_dm_hello(invalid,&dm)&&dm.uid==0&&!dm.callsign[0]);
 }
 assert(fmo::dm_topic_matches("FMO/DM/123",123));
 assert(!fmo::dm_topic_matches("FMO/DM/124",123));
 assert(!fmo::dm_topic_matches("FMO/DM/123/RAW",123));
 assert(!fmo::dm_topic_matches("FMO/DM/0123",123));
 assert(fmo::MqttInbox::route("FMO/DM/123",10)==fmo::MqttKind::None);
 identity.uid=123;relay.uid=456;mock_qso_enabled=true;
 assert(start_mqtt(identity,secret,relay,&uri,&password)&&dm_local_uid==123&&mqtt_relay_uid==456);
 const auto previous_subs=subscriptions.size();
 event(nullptr,nullptr,MQTT_EVENT_CONNECTED,&e);
 // Like FMO Passport v0.6.19/v0.6.24: always subscribe FMO/DM/<uid>, plus per-relay SRV/<uid> topics.
 assert(subscriptions.size()==previous_subs+8&&subscriptions[previous_subs+1]=="FMO/DM/123"&&subscriptions[previous_subs+4]=="FMO/SERVER_INFO"&&subscriptions[previous_subs+5]=="FMO/SERVER_INFO/SRV/456"&&subscriptions[previous_subs+6]=="FMO/REGU/MUTELIST/SRV/456"&&subscriptions.back()=="FMO/QSO/UID/123");
 {
  // Verify v0.6.24 SERVER_INFO/SRV/<uid> binary online/peak parsing and bounds.
  const uint8_t ok_si[8]={12,0,0,0,34,0,0,0};
  const uint8_t bad_si[8]={1,4,0,0,34,0,0,0}; // online=1025 > 1024
  feed("FMO/SERVER_INFO/SRV/456",reinterpret_cast<const char *>(ok_si),sizeof(ok_si),0,sizeof(ok_si));
  uint32_t srv_online=0;assert(mqtt_connections.read(mono,&srv_online)&&srv_online==12);
  feed("FMO/SERVER_INFO/SRV/456",reinterpret_cast<const char *>(bad_si),sizeof(bad_si),0,sizeof(bad_si));
  assert(mqtt_connections.read(mono,&srv_online)&&srv_online==12);
  // Verify v0.6.24 REGU/MUTELIST/SRV/<uid> CSV mute list parsing.
  feed("FMO/REGU/MUTELIST/SRV/456","BG5XYZ,BI4TES",13,0,13);
  assert(mqtt_mutelist->is_muted("BG5XYZ")&&mqtt_mutelist->is_muted("BI4TES")&&!mqtt_mutelist->is_muted("BG0OK"));
  feed("FMO/REGU/MUTELIST/SRV/456","",0,0,0);
  assert(!mqtt_mutelist->is_muted("BG5XYZ")&&mqtt_mutelist->size()==0);
 }
 const int pending=dm_subscription;
 assert(pending>0);
 const char invite[]="DMHELLO,456,BG5ABC";
 feed("FMO/DM/123",invite,strlen(invite),0,strlen(invite));
 assert(!dm_invitation.current(mono).uid);
 Event ack;
 ack.data="\x80";ack.data_len=1;ack.msg_id=pending+1;
 event(nullptr,nullptr,MQTT_EVENT_SUBSCRIBED,&ack);
 assert(dm_subscription==pending);
 ack.msg_id=pending;
 event(nullptr,nullptr,MQTT_EVENT_SUBSCRIBED,&ack);
 assert(dm_subscription==kDmSubscriptionDenied);
 feed("FMO/DM/123",invite,strlen(invite),0,strlen(invite));
 assert(!dm_invitation.current(mono).uid);
 event(nullptr,nullptr,MQTT_EVENT_DISCONNECTED,&e);
 event(nullptr,nullptr,MQTT_EVENT_CONNECTED,&e);
 assert(dm_subscription>0&&dm_subscription!=pending);
 ack.msg_id=dm_subscription;ack.data="\x00";
 event(nullptr,nullptr,MQTT_EVENT_SUBSCRIBED,&ack);
 assert(dm_subscription==kDmSubscriptionReady);
 fmo::LinkQsoFrame qso;
 qso.uid=456;qso.utc=time(nullptr);std::strcpy(qso.call,"BG5ABC");std::strcpy(qso.grid,"OL63AB");
 uint8_t frame[fmo::kLinkQsoBytes];
 assert(fmo::write_link_qso(frame,qso));
 assert(frame[0]==1&&frame[8]==0&&frame[12]==0xc8&&frame[13]==1&&!memcmp(frame+24,"BG5ABC",6)&&!memcmp(frame+40,"OL63AB",6));
 // Also verify FMO Passport v0.6.19 empty-grid QSO packet roundtrip and reject malformed non-empty grid.
 fmo::LinkQsoFrame v0619_qso{};
 v0619_qso.uid=456;v0619_qso.utc=qso.utc;std::strcpy(v0619_qso.call,"BG5ABC");
 uint8_t v0619_wire[fmo::kLinkQsoBytes];
 assert(fmo::write_link_qso(v0619_wire,v0619_qso));
 fmo::LinkQsoFrame parsed_v0619{};
 assert(fmo::read_link_qso(v0619_wire,sizeof(v0619_wire),parsed_v0619)&&parsed_v0619.uid==456&&parsed_v0619.grid[0]==0);
 std::memcpy(v0619_wire+40,"ZZ99",4);
 assert(!fmo::read_link_qso(v0619_wire,sizeof(v0619_wire),parsed_v0619));
 const char *wire=reinterpret_cast<const char *>(frame);
 feed("FMO/QSO/UID/123",wire,sizeof(frame),0,sizeof(frame));
 assert(!link_qso->take(fmo::LinkQsoKind::Request).uid);
 ack.msg_id=link_qso->subscription;ack.data="\x01";
 event(nullptr,nullptr,MQTT_EVENT_SUBSCRIBED,&ack);
 assert(link_qso->subscription==kDmSubscriptionReady);
 const auto before_qso=received.size();
 e.retain=true;feed("FMO/QSO/UID/123",wire,sizeof(frame),0,sizeof(frame));e.retain=false;
 feed("FMO/QSO/UID/124",wire,sizeof(frame),0,sizeof(frame));
 assert(!link_qso->take(fmo::LinkQsoKind::Request).uid&&received.size()==before_qso);
 feed("FMO/QSO/UID/123",wire,17,0,sizeof(frame));
 feed(nullptr,wire+17,sizeof(frame)-17,17,sizeof(frame));
 const auto request=link_qso->take(fmo::LinkQsoKind::Request);
 assert(request.uid==456&&request.utc==qso.utc&&!strcmp(request.call,"BG5ABC")&&received.size()==before_qso);
 fmo::LinkQsoTurns turns;
 for(unsigned turn=0;turn<4;++turn){
   const uint32_t uid=turn%2?456:123;
   for(int tick=0;tick<=6;++tick)
     turns.observe(uid,uid==123?"BG5DEF":"BG5ABC",turn+1,(turn*7'000'000LL)+tick*900'000LL);
 }
 assert(turns.eligible(123,27'000'000).uid==456);
 assert(!turns.eligible(123,60'000'000).uid);
 const auto public_frames=received.size();
 main_needs_refresh=false;
 feed("FMO/DM/124",invite,strlen(invite),0,strlen(invite));
 assert(!dm_invitation.current(mono).uid);
 e.retain=true;feed("FMO/DM/123",invite,6,0,strlen(invite));
 e.retain=false;feed(nullptr,invite+6,strlen(invite)-6,6,strlen(invite));
 assert(!dm_invitation.current(mono).uid);
 feed("FMO/DM/123",invite,6,0,strlen(invite));
 feed(nullptr,invite+6,strlen(invite)-6,6,strlen(invite));
 assert(dm_invitation.current(mono).uid==456&&main_needs_refresh&&received.size()==public_frames);
 assert(!dm_invitation.receive(invite,123,mono+1));
 assert(!dm_invitation.current(mono+fmo::kDmIdleUs).uid);
 dm_peer_uid=456;
 dm_initiated=false;
 const uint8_t sample[64]{};
 // Answering an incoming DM works without paid entitlement.
 dm_entitled_until=0;
 assert(publish_fmo_voice(456,sample,64)&&published_topic=="FMO/DM/456");
 assert(!publish_fmo_voice(0,sample,64)&&published_topic=="FMO/DM/456");
 // Outbound-initiated DM still requires valid entitlement.
 dm_initiated=true;
 assert(!publish_fmo_voice(456,sample,64));
 dm_entitled_until=UINT32_MAX;
 assert(publish_fmo_voice(456,sample,64)&&published_topic=="FMO/DM/456");
 feed("FMO/RAW",reinterpret_cast<const char *>(sample),64,0,64);
 assert(received.size()==public_frames);
 feed("FMO/DM/123",reinterpret_cast<const char *>(sample),64,0,64);
 assert(received.size()==public_frames+1&&received.back().direct);
 feed("FMO/DM/123","DMBYE",5,0,5);
 assert(dm_hangup&&dm_remote_bye&&!publish_fmo_voice(456,sample,64));
 event(nullptr,nullptr,MQTT_EVENT_DISCONNECTED,&e);
 assert(!dm_invitation.current(mono).uid&&!dm_peer_uid);
 puts("FMO Passport DM wire: addressed topics, bounded HELLO fields and isolation from public audio PASS");
 puts("FMO MQTT: actual callback subscriptions, topic/fragment isolation, strict node counters, no telemetry in voice queue, expiry/clock/connection reset and malformed/fuzz bounds PASS");
}
'''
# Host handles are integers; the SDK uses nullable pointer handles.
source=source.replace('mqtt=nullptr','mqtt=0')
with tempfile.TemporaryDirectory(prefix='passport-fmo-mqtt-') as td:
 p=Path(td);(p/'test.cc').write_text(source)
 subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g','-Imain','-Icomponents/passport_fmo/src',str(p/'test.cc'),'components/passport_fmo/src/fmo_aprs.cc','-o',str(p/'test')],cwd=root,check=True)
 subprocess.run([str(p/'test')],cwd=root,check=True)
