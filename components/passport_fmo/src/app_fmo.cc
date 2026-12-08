#include "fmo_rx_loudness.h"
#include "fmo_active_stations.h"
#ifdef ESP_PLATFORM
#include "passport_fmo.h"
#else
#include "app_fmo.h"
#endif
#include "fmo_host_bridge.h"
#include "fmo_http.h"
#include "fmo_sentinel.h"
#include "fmo_crypto.h"
#include "fmo_revocation.h"
#include "fmo_store.h"
#include "fmo_wire.h"
#include "fmo_mqtt.h"
#include "fmo_book.h"
#include "fmo_cloud_backup.h"
#include "fmo_favorites.h"
#include "fmo_stamp.h"
#include "fmo_beep.h"
#include "fmo_navigation.h"
#include "fmo_peers.h"
#include "fmo_announcements.h"
#include "fmo_announcement_pages.h"
#include "fmo_aprs.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "bsp_audio.h"
#include "bsp_audio_workspace.h"
#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "wifi_manager.h"
#include "mqtt_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/tcp.h"
#include <sodium.h>
#include <atomic>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <ctime>
#include <memory>
#include <new>
#include <sys/time.h>
#include <fcntl.h>
#include <errno.h>

extern "C" int opus_encode(OpusEncoder *,const int16_t *,int,unsigned char *,int32_t);
extern "C" int opus_encoder_ctl(OpusEncoder *,int,...);
extern const char fmo_root_start[] asm("_binary_passport_root_json_start");
#ifdef PASSPORT_FMO_EXTRA_DISCOVERY_CHAIN
extern const char fmo_discovery_root[] asm("_binary_fmo_discovery_root_json_start");
extern const char fmo_discovery_intermediate[] asm("_binary_fmo_discovery_intermediate_json_start");
#endif
namespace {
#ifdef PASSPORT_FMO_EXTRA_DISCOVERY_CHAIN
constexpr fmo::DiscoveryChain extra_discovery_chain{fmo_discovery_root,fmo_discovery_intermediate};
constexpr auto *discovery_chain=&extra_discovery_chain;
#else
constexpr const fmo::DiscoveryChain *discovery_chain=nullptr;
#endif
// Opus SILK encoding (silk_NSQ_c) needs ~19 KiB of stack on ESP32-C3 (matching
// xiaozhi_audio's 22 KiB worker stack). Give the FMO task the full realtime
// audio workspace and place the small RX queue/assembly storage on the heap.
constexpr size_t kStackBytes=audio_workspace::kRealtimeBytes;
struct Raw {uint16_t size;bool direct;uint8_t data[fmo::kPacketMax];};
constexpr unsigned kQueueCount=6;
static_assert(kStackBytes<=audio_workspace::kRealtimeBytes);
StaticTask_t task_buffer;
StaticQueue_t queue_buffer;
TaskHandle_t worker;
QueueHandle_t queue;
uint8_t *rx_storage;
std::atomic<bool> stop_requested{false},running{false},talk_requested{false},connected{false},switch_requested{false};
std::atomic<uint32_t> dm_local_uid{0},dm_peer_uid{0},dm_entitled_until{0},mqtt_relay_uid{0};
std::atomic<bool> dm_hangup{false},dm_remote_bye{false},dm_initiated{false};
// Positive values are the message ID of the outstanding MQTT subscription.
constexpr int kDmSubscriptionReady=-1,kDmSubscriptionDenied=-2;
std::atomic<int> dm_subscription{0};
fmo::DmInvitation dm_invitation;
std::unique_ptr<fmo::LinkQsoInbox> link_qso;
std::atomic<bool> ptt_released{false};
std::atomic<unsigned> next_requested{0},previous_requested{0};
std::atomic<fmo::Page> page{fmo::Page::Main};
std::atomic<uint32_t> discovery_unknown_issuer{0};
std::atomic<fmo::StationRejection> discovery_rejection{fmo::StationRejection::NotStation};
std::atomic<bool> menu_requested{false},back_requested{false},favorite_requested{false},main_needs_refresh{false};
std::atomic<unsigned> volume_percent{80};
std::atomic<bool> volume_saved{true};
std::atomic<unsigned> observed_fmo_count{0};
lv_obj_t *screen,*state_label,*state_sub_label,*relay_label,*call_label,*hint_label,*stamp_image;
lv_obj_t *top_clock,*hero_card,*hero_dot,*hero_rule,*hero_foot_l,*hero_foot_r;
lv_obj_t *sub_header,*sub_title,*panel_card,*panel_rule,*panel_meta;
#ifdef ESP_PLATFORM
lv_obj_t *qr_code=nullptr;
#endif
lv_image_dsc_t stamp_dsc{};
uint8_t *stamp_image_buf;
lv_image_dsc_t cloud_stamp_dsc{};
uint8_t *cloud_stamp_image_buf;
esp_mqtt_client_handle_t mqtt;
uint8_t *assembly;
fmo::MqttInbox mqtt_inbox;
std::atomic<fmo::MqttConnection> mqtt_connection{fmo::MqttConnection::Connecting};
fmo::NodeConnections mqtt_connections;
std::unique_ptr<fmo::MuteList> mqtt_mutelist;
std::mutex mute_mqtt_lifetime;
unsigned mute_relay_session=0;
char current_speaker[13]{};

#ifdef ESP_PLATFORM
void load_peer_meta_flash(fmo::PeerMetaCache *cache){
    if(!cache)return;
    if(fmo_storage_acquire(false)!=ESP_OK)return;
    FILE *f=std::fopen("/storage/fmo-peers.bin","rb");
    if(f){
        uint8_t hdr[12]{};
        if(std::fread(hdr,1,sizeof(hdr),f)==sizeof(hdr)&&std::memcmp(hdr,"FPM1",4)==0){
            const uint16_t n=uint16_t(hdr[4])|(uint16_t(hdr[5])<<8);
            const uint16_t esz=uint16_t(hdr[6])|(uint16_t(hdr[7])<<8);
            const uint32_t hdr_crc=uint32_t(hdr[8])|(uint32_t(hdr[9])<<8)|(uint32_t(hdr[10])<<16)|(uint32_t(hdr[11])<<24);
            if(n<=fmo::PeerMetaCache::capacity&&esz==sizeof(fmo::PeerMeta)){
                const size_t payload=size_t(n)*sizeof(fmo::PeerMeta);
                if(std::fread(cache->entries,1,payload,f)==payload&&
                   fmo::crc32(reinterpret_cast<const uint8_t *>(cache->entries),payload)==hdr_crc){
                    cache->count=n;
                    for(unsigned i=0;i<n;++i){
                        auto &e=cache->entries[i];
                        e.callsign[sizeof(e.callsign)-1]=0;e.latitude[sizeof(e.latitude)-1]=0;
                        e.longitude[sizeof(e.longitude)-1]=0;e.frequency[sizeof(e.frequency)-1]=0;
                        e.rig[sizeof(e.rig)-1]=0;e.antenna[sizeof(e.antenna)-1]=0;
                        e.qth[sizeof(e.qth)-1]=0;e.relay_name[sizeof(e.relay_name)-1]=0;
                    }
                    ESP_LOGI("fmo","Restored %u cached APRS peers from flash",cache->count);
                }else{
                    cache->count=0;
                }
            }
        }
        std::fclose(f);
    }
    fmo_storage_release();
}
void save_peer_meta_flash(const fmo::PeerMetaCache &cache){
    if(!cache.count)return;
    const unsigned n=cache.count>fmo::PeerMetaCache::capacity?fmo::PeerMetaCache::capacity:cache.count;
    const size_t payload=size_t(n)*sizeof(fmo::PeerMeta);
    uint8_t hdr[12]{};
    std::memcpy(hdr,"FPM1",4);
    hdr[4]=static_cast<uint8_t>(n&0xffu);hdr[5]=static_cast<uint8_t>((n>>8)&0xffu);
    const uint16_t esz=static_cast<uint16_t>(sizeof(fmo::PeerMeta));
    hdr[6]=static_cast<uint8_t>(esz&0xffu);hdr[7]=static_cast<uint8_t>((esz>>8)&0xffu);
    const uint32_t crc=fmo::crc32(reinterpret_cast<const uint8_t *>(cache.entries),payload);
    hdr[8]=static_cast<uint8_t>(crc&0xffu);hdr[9]=static_cast<uint8_t>((crc>>8)&0xffu);
    hdr[10]=static_cast<uint8_t>((crc>>16)&0xffu);hdr[11]=static_cast<uint8_t>((crc>>24)&0xffu);
    if(fmo_storage_acquire(false)==ESP_OK){
        FILE *f=std::fopen("/storage/fmo-peers.tmp","wb");
        if(f){
            const bool ok=(std::fwrite(hdr,1,sizeof(hdr),f)==sizeof(hdr))&&
                          (std::fwrite(cache.entries,1,payload,f)==payload)&&
                          (std::fflush(f)==0);
            std::fclose(f);
            if(ok){
                std::remove("/storage/fmo-peers.bin");
                std::rename("/storage/fmo-peers.tmp","/storage/fmo-peers.bin");
            }else{
                std::remove("/storage/fmo-peers.tmp");
            }
        }
        fmo_storage_release();
    }
}
#endif

void ui_refresh_topbar(){
    if(!top_clock)return;
    char clock_buf[16]{};fmo_clock_format_time(clock_buf,sizeof(clock_buf));
    const int soc=bsp_battery_soc();
    char text[32]{};
    if(soc>=0)std::snprintf(text,sizeof(text),"%s  %d%%",clock_buf,soc);
    else std::snprintf(text,sizeof(text),"%s",clock_buf);
    fmo_pixel_label_set_text(top_clock,text);
}
void ui_apply_hero_state(bool is_online,bool is_tx,bool is_rx,bool is_error){
    if(!screen||!hero_card||page!=fmo::Page::Main)return;
    uint32_t bg=0x1b232cu,border=0x2e3b47u,ink=0xe7ecf1u,sub_ink=0xb7c4d0u,rule=0x33414fu,dot=0xffb37au;
    if(is_tx){bg=0xd93829u;border=0xf06558u;ink=0xffffffu;sub_ink=0xffe5e2u;rule=0xf08074u;dot=0xffe066u;}
    else if(is_rx){bg=0x197a54u;border=0x2ea073u;ink=0xffffffu;sub_ink=0xd9f7eau;rule=0x4da885u;dot=0x7ef0c2u;}
    else if(is_online){bg=0xff7a1au;border=0xff9647u;ink=0x14181cu;sub_ink=0x2c1b0cu;rule=0x8a5520u;dot=0x168f63u;}
    else if(is_error){dot=0xff6b60u;}
    lv_obj_set_style_bg_color(hero_card,lv_color_hex(bg),0);
    lv_obj_set_style_border_color(hero_card,lv_color_hex(border),0);
    if(hero_dot)lv_obj_set_style_bg_color(hero_dot,lv_color_hex(dot),0);
    if(hero_rule)lv_obj_set_style_bg_color(hero_rule,lv_color_hex(rule),0);
    if(relay_label)lv_obj_set_style_text_color(relay_label,lv_color_hex(ink),0);
    if(call_label)lv_obj_set_style_text_color(call_label,lv_color_hex(ink),0);
    if(hero_foot_l)lv_obj_set_style_text_color(hero_foot_l,lv_color_hex(sub_ink),0);
    if(hero_foot_r)lv_obj_set_style_text_color(hero_foot_r,lv_color_hex(sub_ink),0);
}
void ui_apply_mode(fmo::Page p,const char *heading=nullptr){
    if(!screen||!hero_card||!panel_card)return;
    ui_refresh_topbar();
    const bool is_main=(p==fmo::Page::Main);
    auto set_vis=[](lv_obj_t *o,bool show){
        if(!o)return;
        if(show)lv_obj_remove_flag(o,LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(o,LV_OBJ_FLAG_HIDDEN);
    };
    set_vis(hero_card,is_main);
    set_vis(hero_dot,is_main);
    set_vis(hero_rule,is_main);
    set_vis(hero_foot_l,is_main);
    set_vis(hero_foot_r,is_main);
    set_vis(sub_header,!is_main);
    if(!is_main&&sub_title&&heading)fmo_pixel_label_set_text(sub_title,heading);
    if(is_main){
        lv_obj_set_pos(panel_card,12,170);lv_obj_set_size(panel_card,216,94);
        set_vis(panel_rule,true);lv_obj_set_pos(panel_rule,20,224);lv_obj_set_size(panel_rule,200,1);
        set_vis(panel_meta,true);lv_obj_set_pos(panel_meta,16,232);lv_obj_set_size(panel_meta,208,22);
        lv_obj_set_pos(relay_label,34,36);lv_obj_set_width(relay_label,182);lv_obj_set_style_text_align(relay_label,LV_TEXT_ALIGN_LEFT,0);
        lv_obj_set_pos(call_label,16,84);lv_obj_set_width(call_label,208);lv_obj_set_style_text_align(call_label,LV_TEXT_ALIGN_CENTER,0);
        lv_obj_set_pos(state_label,16,174);lv_obj_set_width(state_label,208);lv_obj_set_height(state_label,22);lv_obj_set_style_text_color(state_label,lv_color_hex(0xe7ecf1),0);
        if(state_sub_label){set_vis(state_sub_label,true);lv_obj_set_pos(state_sub_label,16,198);lv_obj_set_width(state_sub_label,208);lv_obj_set_height(state_sub_label,22);lv_obj_set_style_text_color(state_sub_label,lv_color_hex(0xcad6e2),0);}
#ifdef ESP_PLATFORM
        lv_label_set_long_mode(state_label,LV_LABEL_LONG_SCROLL_CIRCULAR);
        if(state_sub_label)lv_label_set_long_mode(state_sub_label,LV_LABEL_LONG_SCROLL_CIRCULAR);
        if(panel_meta)lv_label_set_long_mode(panel_meta,LV_LABEL_LONG_SCROLL_CIRCULAR);
#endif
        lv_obj_set_pos(hint_label,10,272);lv_obj_set_width(hint_label,220);lv_obj_set_height(hint_label,44);
        ui_apply_hero_state(connected.load(),talk_requested.load(),false,mqtt_connection.load()==fmo::MqttConnection::AuthenticationRejected||mqtt_connection.load()==fmo::MqttConnection::BrokerRejected||mqtt_connection.load()==fmo::MqttConnection::TransportFailed);
        return;
    }
    set_vis(state_sub_label,false);
#ifdef ESP_PLATFORM
    lv_label_set_long_mode(state_label,LV_LABEL_LONG_DOT);
    if(panel_meta)lv_label_set_long_mode(panel_meta,LV_LABEL_LONG_DOT);
#endif
    lv_obj_set_pos(panel_card,12,68);lv_obj_set_size(panel_card,216,196);
    const bool list_page=(p==fmo::Page::Servers||p==fmo::Page::Menu||p==fmo::Page::Favorites||p==fmo::Page::Beep||p==fmo::Page::Announcements||p==fmo::Page::Messages||p==fmo::Page::ActiveStations||p==fmo::Page::DirectCall);
    if(list_page){
        set_vis(panel_rule,true);lv_obj_set_pos(panel_rule,22,180);lv_obj_set_size(panel_rule,196,1);
        set_vis(panel_meta,p==fmo::Page::Servers);lv_obj_set_pos(panel_meta,20,238);lv_obj_set_size(panel_meta,200,20);
        lv_obj_set_pos(relay_label,22,78);lv_obj_set_width(relay_label,196);lv_obj_set_style_text_align(relay_label,LV_TEXT_ALIGN_LEFT,0);lv_obj_set_style_text_color(relay_label,lv_color_hex(0xe7ecf1),0);
        lv_obj_set_pos(state_label,20,188);lv_obj_set_width(state_label,200);lv_obj_set_height(state_label,46);lv_obj_set_style_text_color(state_label,lv_color_hex(0xffb37a),0);
        if(p==fmo::Page::Servers&&panel_meta){
            char m[48]{};const unsigned obs=observed_fmo_count.load();
            if(obs)std::snprintf(m,sizeof(m),"另发现只读 FMO 中继 %u 台",obs);
            else std::snprintf(m,sizeof(m),"含官方互通与 PASS 中继");
            fmo_pixel_label_set_text(panel_meta,m);
        }
    }else{
        set_vis(panel_rule,false);set_vis(panel_meta,false);
        lv_obj_set_pos(relay_label,20,82);lv_obj_set_width(relay_label,200);lv_obj_set_style_text_align(relay_label,LV_TEXT_ALIGN_CENTER,0);lv_obj_set_style_text_color(relay_label,lv_color_hex(0xffb37a),0);
        lv_obj_set_pos(call_label,20,132);lv_obj_set_width(call_label,200);lv_obj_set_style_text_align(call_label,LV_TEXT_ALIGN_CENTER,0);lv_obj_set_style_text_color(call_label,lv_color_hex(0xffffff),0);
        lv_obj_set_pos(state_label,20,182);lv_obj_set_width(state_label,200);lv_obj_set_height(state_label,52);lv_obj_set_style_text_color(state_label,lv_color_hex(0xd6dfe8),0);
    }
    lv_obj_set_pos(hint_label,10,272);lv_obj_set_width(hint_label,220);lv_obj_set_height(hint_label,44);
}
void ui_apply_hero_meta(const char *foot_left,const char *foot_right,const char *meta_line){
    if(!screen||page!=fmo::Page::Main)return;
    if(!bsp_lvgl_lock(100))return;
    ui_refresh_topbar();
    if(hero_foot_l&&foot_left)fmo_pixel_label_set_text(hero_foot_l,foot_left);
    if(hero_foot_r&&foot_right)fmo_pixel_label_set_text(hero_foot_r,foot_right);
    if(panel_meta&&meta_line)fmo_pixel_label_set_text(panel_meta,meta_line);
    bsp_lvgl_unlock();
}

void release_cloud_stamp_widget(){
    if(!cloud_stamp_image_buf)return;
    if(stamp_image)lv_image_set_src(stamp_image,nullptr);
    lv_image_cache_drop(&cloud_stamp_dsc);
    delete[] cloud_stamp_image_buf;cloud_stamp_image_buf=nullptr;cloud_stamp_dsc={};
}
void stamp_widget_hide(){
    if(!screen)return;
    if(stamp_image)lv_obj_add_flag(stamp_image,LV_OBJ_FLAG_HIDDEN);
    release_cloud_stamp_widget();
}
void qr_widget_hide(){
#ifdef ESP_PLATFORM
    if(qr_code){lv_obj_delete(qr_code);qr_code=nullptr;}
#endif
}
void stamp_widget_layout(unsigned side){
    lv_obj_set_pos(stamp_image,(240-side)/2,74);
    lv_obj_remove_flag(stamp_image,LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(stamp_image);
    lv_obj_set_pos(call_label,20,174);lv_obj_set_width(call_label,200);lv_obj_set_style_text_align(call_label,LV_TEXT_ALIGN_CENTER,0);lv_obj_set_style_text_color(call_label,lv_color_hex(0xff7a1a),0);
    lv_obj_set_pos(relay_label,20,198);lv_obj_set_width(relay_label,200);lv_obj_set_style_text_align(relay_label,LV_TEXT_ALIGN_CENTER,0);lv_obj_set_style_text_color(relay_label,lv_color_hex(0xd6dfe8),0);
    lv_obj_set_pos(state_label,20,238);lv_obj_set_width(state_label,200);lv_obj_set_height(state_label,24);lv_obj_set_style_text_color(state_label,lv_color_hex(0x8b98a5),0);
    lv_obj_set_pos(hint_label,10,272);
}
void stamp_widget_show_builtin(unsigned style_index,uint32_t color_rgb){
    if(!screen||!stamp_image||!stamp_image_buf)return;
    release_cloud_stamp_widget();
    fmo::stamp_build_palette(color_rgb,stamp_image_buf);
    fmo::stamp_render_builtin(style_index,stamp_image_buf+fmo::kStampPaletteBytes);
    lv_image_cache_drop(&stamp_dsc);
    lv_image_set_src(stamp_image,&stamp_dsc);
    lv_obj_set_style_image_recolor_opa(stamp_image,LV_OPA_TRANSP,0);
    stamp_widget_layout(fmo::kStampWidth);
}
void stamp_widget_show(const uint8_t *pixels,uint32_t color_rgb){
    if(!screen||!stamp_image||!stamp_image_buf||!pixels)return;
    release_cloud_stamp_widget();
    fmo::stamp_build_palette(color_rgb,stamp_image_buf);
    std::memcpy(stamp_image_buf+fmo::kStampPaletteBytes,pixels,fmo::kStampPixelBytes);
    lv_image_cache_drop(&stamp_dsc);
    lv_image_set_src(stamp_image,&stamp_dsc);
    lv_obj_set_style_image_recolor_opa(stamp_image,LV_OPA_TRANSP,0);
    stamp_widget_layout(fmo::kStampWidth);
}
bool stamp_widget_show_cloud(const char *id,uint32_t color_rgb){
    if(!screen||!stamp_image||!fmo::cloud_stamp_id(id))return false;
    if(!cloud_stamp_image_buf)cloud_stamp_image_buf=new(std::nothrow) uint8_t[fmo::kCloudStampColorBytes];
    if(!cloud_stamp_image_buf)return false;
    lv_image_cache_drop(&cloud_stamp_dsc);
    const size_t bytes=fmo::load_cloud_stamp(id,cloud_stamp_image_buf);
    if(!bytes){release_cloud_stamp_widget();return false;}
    const bool mask=bytes==fmo::kCloudStampMaskBytes;
    cloud_stamp_dsc.header.magic=LV_IMAGE_HEADER_MAGIC;
    cloud_stamp_dsc.header.cf=mask?LV_COLOR_FORMAT_A8:LV_COLOR_FORMAT_RGB565A8;
    cloud_stamp_dsc.header.w=fmo::kCloudStampSide;
    cloud_stamp_dsc.header.h=fmo::kCloudStampSide;
    cloud_stamp_dsc.header.stride=fmo::kCloudStampSide*(mask?1:2);
    cloud_stamp_dsc.data_size=bytes;
    cloud_stamp_dsc.data=cloud_stamp_image_buf;
    lv_obj_set_style_image_recolor(stamp_image,lv_color_hex(color_rgb),0);
    lv_obj_set_style_image_recolor_opa(stamp_image,mask?LV_OPA_COVER:LV_OPA_TRANSP,0);
    lv_image_set_src(stamp_image,&cloud_stamp_dsc);
    stamp_widget_layout(fmo::kCloudStampSide);
    return true;
}

void show(const char *state,const char *relay=nullptr,const char *call=nullptr){
    if(page!=fmo::Page::Main)return;
    if(!bsp_lvgl_lock(100))return;
    if(screen){
#ifdef ESP_PLATFORM
        if(state_sub_label){
            const char *nl=state?std::strchr(state,'\n'):nullptr;
            if(nl){
                char l1[96]{};
                const size_t n1=std::min<size_t>(static_cast<size_t>(nl-state),sizeof(l1)-1);
                std::memcpy(l1,state,n1);l1[n1]=0;
                lv_obj_set_pos(state_label,16,174);
                fmo_pixel_label_set_text(state_label,l1);
                lv_obj_remove_flag(state_sub_label,LV_OBJ_FLAG_HIDDEN);
                fmo_pixel_label_set_text(state_sub_label,nl+1);
            }else{
                lv_obj_set_pos(state_label,16,186);
                fmo_pixel_label_set_text(state_label,state?state:"");
                fmo_pixel_label_set_text(state_sub_label,"");
                lv_obj_add_flag(state_sub_label,LV_OBJ_FLAG_HIDDEN);
            }
        }else{
            fmo_pixel_label_set_text(state_label,state);
        }
#else
        fmo_pixel_label_set_text(state_label,state);
#endif
        if(relay)fmo_pixel_label_set_text(relay_label,relay);
        if(call)fmo_pixel_label_set_text(call_label,call);
        const bool tx=(state&&std::strncmp(state,"正在发送",12)==0)||talk_requested.load();
        const bool rx=(state&&(std::strncmp(state,"正在收听",12)==0||std::strncmp(state,"收听",6)==0||std::strncmp(state,"来自",6)==0));
        const auto mc=mqtt_connection.load();
        const bool err=(mc==fmo::MqttConnection::AuthenticationRejected||mc==fmo::MqttConnection::BrokerRejected||mc==fmo::MqttConnection::TransportFailed||mc==fmo::MqttConnection::LocalSetupFailed);
        ui_apply_hero_state(connected.load(),tx,rx,err);
    }
    bsp_lvgl_unlock();
}
void short_name(const char *source,char *out){
    unsigned units=0;size_t used=0;
    while(*source&&units<20){
        const unsigned char lead=*source;unsigned bytes=lead<0x80?1:(lead&0xe0)==0xc0?2:(lead&0xf0)==0xe0?3:(lead&0xf8)==0xf0?4:1;
        for(unsigned i=1;i<bytes;++i)if(!source[i]||(static_cast<unsigned char>(source[i])&0xc0)!=0x80){bytes=1;break;}
        const unsigned w=(bytes>1)?2u:1u;
        if(units+w>20)break;
        if(lead<0x20){out[used++]=' ';++source;}else {std::memcpy(out+used,source,bytes);used+=bytes;source+=bytes;}
        units+=w;
    }
    if(*source){std::memcpy(out+used,"...",3);used+=3;}out[used]=0;
}
void station_summary(const fmo::StationStatus &status,uint32_t now,char *out,size_t capacity){
    if(!status.valid_until||status.valid_until<=now){std::snprintf(out,capacity,"广播在线数待更新");return;}
    char online[8],peak[8],range[8];
    auto number=[](char *text,uint32_t n){if(n>9999)std::strcpy(text,"9999+");else std::snprintf(text,8,"%lu",static_cast<unsigned long>(n));};
    number(online,status.online);number(peak,status.peak);number(range,status.range_km);
    std::snprintf(out,capacity,"广播 %s/%s · %skm",online,peak,range);
}
void show_relay(const fmo::Relay &relay,const fmo::RelayList &list,uint32_t now){
    if(page!=fmo::Page::Main||!bsp_lvgl_lock(100))return;
    if(screen){char name[44],summary[80],caption[144];short_name(relay.name[0]?relay.name:relay.host,name);
        if(fmo::is_builtin_relay(relay)){
            std::snprintf(summary,sizeof(summary),"内置兜底中继");
        }else{
            const int slot=list.find(relay.uid);const bool matches=slot>=0&&relay.port==list.relays[slot].port&&!std::strcmp(relay.host,list.relays[slot].host)&&!std::memcmp(relay.fingerprint,list.relays[slot].fingerprint,32);
            station_summary(matches?list.status[slot]:fmo::StationStatus{},now,summary,sizeof(summary));
        }
        uint32_t count=0;
        if(connected&&mqtt_connections.read(esp_timer_get_time(),&count)){
            if(count>9999)std::snprintf(summary,sizeof(summary),"最近节点连接 9999+");
            else std::snprintf(summary,sizeof(summary),"最近节点连接 %lu",static_cast<unsigned long>(count));
        }
        std::snprintf(caption,sizeof(caption),"%s\n%s",name,summary);fmo_pixel_label_set_text(relay_label,caption);
    }bsp_lvgl_unlock();
}
const char *discovery_rejection_message(fmo::StationRejection reason){
    switch(reason){
    case fmo::StationRejection::UnknownIssuer:return "未验证广播：缺少签发链";
    case fmo::StationRejection::CertificateInvalid:return "广播证书未通过验证";
    case fmo::StationRejection::SignatureInvalid:return "广播签名未通过验证";
    default:return "等待新的签名广播";
    }
}
void server_list_view(const fmo::RelayList &list,uint32_t now=static_cast<uint32_t>(time(nullptr)),const fmo::Favorites *favorites=nullptr){
    if(!bsp_lvgl_lock(100))return;
    if(screen){
        stamp_widget_hide();
        ui_apply_mode(fmo::Page::Servers,"中继列表");
        lv_obj_add_flag(call_label,LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(relay_label,96);
        if(!list.count){
            fmo_pixel_label_set_text(relay_label,"暂无有效服务器");
            const auto rejection=discovery_rejection.load();
            const uint32_t issuer=discovery_unknown_issuer.load();
            if(rejection==fmo::StationRejection::UnknownIssuer&&issuer){
                char detail[96];
                std::snprintf(detail,sizeof(detail),"缺少中间证书\n广播声明编号 %lu",static_cast<unsigned long>(issuer));
                fmo_pixel_label_set_text(state_label,detail);
            }else fmo_pixel_label_set_text(state_label,discovery_rejection_message(rejection));
            fmo_pixel_label_set_text(hint_label,"确定重连发现服务\n长按下键返回通联");
            bsp_lvgl_unlock();return;
        }
        char rows[256]{},position[128],summary[80];size_t used=0;
        const unsigned first=list.count<=3?0:std::min<unsigned>(list.index?list.index-1:0,list.count-3);
        for(unsigned i=first;i<list.count&&i<first+3;++i){const auto &r=list.relays[i];char name[44];short_name(r.name[0]?r.name:r.host,name);used+=std::snprintf(rows+used,sizeof(rows)-used,"%c %s%s",i==list.index?'>':' ',name,i+1<list.count&&i+1<first+3?"\n":"");}
        station_summary(list.status[list.index],now,summary,sizeof(summary));
        std::snprintf(position,sizeof(position),"%u/%u %s%s\n%s",unsigned(list.index+1),unsigned(list.count),list.relays[list.index].callsign,favorites&&favorites->find(list.relays[list.index])>=0?" *":"",summary);
        fmo_pixel_label_set_text(relay_label,rows);fmo_pixel_label_set_text(state_label,position);
        fmo_pixel_label_set_text(hint_label,"上下选台 · 确定连接\n长按上收藏 · 长按下返回");
    }bsp_lvgl_unlock();
}
void favorites_view(const fmo::Favorites *favorites,const fmo::RelayList &servers,unsigned index,bool writable){
    if(!bsp_lvgl_lock(100))return;
    if(screen){
        stamp_widget_hide();
        ui_apply_mode(fmo::Page::Favorites,"收藏中继");
        lv_obj_add_flag(call_label,LV_OBJ_FLAG_HIDDEN);lv_obj_set_height(relay_label,96);
        if(!favorites||!writable){fmo_pixel_label_set_text(relay_label,"收藏记录不可读");fmo_pixel_label_set_text(state_label,"原记录未被覆盖");}
        else if(!favorites->count){fmo_pixel_label_set_text(relay_label,"暂无收藏服务器");fmo_pixel_label_set_text(state_label,"在选台页长按上键收藏");}
        else {
            index%=favorites->count;const auto now=static_cast<uint32_t>(time(nullptr));char rows[256]{},caption[96];size_t used=0;
            const unsigned first=favorites->count<=3?0:std::min<unsigned>(index?index-1:0,favorites->count-3);
            for(unsigned i=first;i<favorites->count&&i<first+3;++i){char name[44];const int slot=favorites->resolve(i,servers,now);
                short_name(slot<0?favorites->entries[i].callsign:servers.relays[slot].name[0]?servers.relays[slot].name:servers.relays[slot].callsign,name);
                used+=std::snprintf(rows+used,sizeof(rows)-used,"%c %s%s%s",i==index?'>':' ',name,slot<0?" (待更新)":"",i+1<favorites->count&&i+1<first+3?"\n":"");
            }
            std::snprintf(caption,sizeof(caption),"%u/%u %s\n%s",index+1,favorites->count,favorites->entries[index].callsign,favorites->resolve(index,servers,now)>=0?"有效广播 · 确定连接":"等待新的签名广播");
            fmo_pixel_label_set_text(relay_label,rows);fmo_pixel_label_set_text(state_label,caption);
        }
        fmo_pixel_label_set_text(hint_label,"上下选择 · 确定连接\n长按上取消 · 长按下返回");
    }bsp_lvgl_unlock();
}
__attribute__((noinline)) const char *edit_favorite(fmo::Favorites *favorites,bool writable,const fmo::RelayList &servers,unsigned index,bool removing){
    if(!favorites||!writable)return "收藏记录不可写，未覆盖";
    fmo::Favorites candidate=*favorites;bool erased=removing;
    if(removing){if(!candidate.erase(index))return "没有可取消的收藏";}
    else {
        if(index>=servers.count||!servers.expires[index]||servers.expires[index]<=uint64_t(time(nullptr)))return "请选择有效签名服务器";
        const auto &relay=servers.relays[index];const int existing=candidate.find(relay);erased=existing>=0;
        if(existing>=0)candidate.erase(existing);
        else if(!candidate.add(relay))return "收藏已满，最多8台";
    }
    if(!fmo::save_favorites(candidate))return "收藏保存未确认，请重试";
    *favorites=candidate;return erased?"已取消收藏":"已收藏服务器";
}
void normal_view(){
    page=fmo::Page::Main;
    main_needs_refresh=true;
    if(!bsp_lvgl_lock(100))return;
    if(screen){
        stamp_widget_hide();
#ifdef ESP_PLATFORM
        qr_widget_hide();
#endif
        ui_apply_mode(fmo::Page::Main);lv_obj_set_height(relay_label,40);lv_obj_remove_flag(call_label,LV_OBJ_FLAG_HIDDEN);lv_obj_remove_flag(relay_label,LV_OBJ_FLAG_HIDDEN);
        fmo_pixel_label_set_text(relay_label,"");fmo_pixel_label_set_text(state_label,"");
#ifdef ESP_PLATFORM
        if(state_sub_label)fmo_pixel_label_set_text(state_sub_label,"");
#endif
        fmo_pixel_label_set_text(hint_label,"上键选台 · 下键菜单\n长按确定讲话 · 调音量");
    }
    bsp_lvgl_unlock();
}
#ifdef ESP_PLATFORM
void web_config_view(const char *full_url,const char *short_url,bool roll=false,bool qsl=false){
    if(!bsp_lvgl_lock(150))return;
    if(screen){
        stamp_widget_hide();
        qr_widget_hide();
        ui_apply_mode(roll?fmo::Page::RollCode:fmo::Page::WebConfig,roll?"点名模式":qsl?"云端QSL卡片":"局域网手机配置");
        lv_obj_add_flag(call_label,LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(relay_label,LV_OBJ_FLAG_HIDDEN);
        qr_code=lv_qrcode_create(screen);
        if(qr_code){
            lv_qrcode_set_size(qr_code,124);
            lv_qrcode_set_dark_color(qr_code,lv_color_hex(0x000000));
            lv_qrcode_set_light_color(qr_code,lv_color_hex(0xFFFFFF));
            lv_qrcode_set_quiet_zone(qr_code,true);
            lv_obj_set_pos(qr_code,(240-124)/2,76);
            lv_qrcode_update(qr_code,full_url,std::strlen(full_url));
        }
        lv_obj_set_pos(state_label,16,208);
        lv_obj_set_width(state_label,208);
        lv_obj_set_height(state_label,48);
        lv_obj_set_style_text_color(state_label,lv_color_hex(0xe7ecf1),0);
        char info[96]{};
        std::snprintf(info,sizeof(info),"%s\n同Wi-Fi扫码 · 不断网",short_url?short_url:"");
        fmo_pixel_label_set_text(state_label,info);
        fmo_pixel_label_set_text(hint_label,roll?"确定返回通联并继续点名\n从菜单关闭点名":"确定/长按下返回通联\n上键切换全局热点配网");
    }
    bsp_lvgl_unlock();
}
#endif
constexpr const char *kMenuItems[]={"选择服务器","抄收记录","播放音量","手机配置","返回通联","退出FMO","发送APRS CQ","发送友台信标","友台广播","活动公告","收藏服务器","我的印章","短消息","结束信令音","连接内置中继","开机后台守听","转后台守听","兼容模式","活跃台站","翻转屏幕","响度均衡","单呼请求","点名模式","云端QSL卡片","中继QSO确认","取友台卡片","发布本台卡片"};
constexpr unsigned kMenuSize=sizeof(kMenuItems)/sizeof(*kMenuItems);

void menu_view(unsigned index){
    index%=kMenuSize;
    if(!bsp_lvgl_lock(100))return;
    if(screen){
        stamp_widget_hide();
        ui_apply_mode(fmo::Page::Menu,"快捷菜单");
        lv_obj_add_flag(call_label,LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(relay_label,96);
        char rows[160]{};size_t used=0;const unsigned first=std::min(index?index-1:0,kMenuSize-3);
        for(unsigned i=first;i<first+3;++i)used+=std::snprintf(rows+used,sizeof(rows)-used,"%c %s%s",i==index?'>':' ',kMenuItems[i],i<first+2?"\n":"");
        fmo_pixel_label_set_text(relay_label,rows);fmo_pixel_label_set_text(state_label,"快捷菜单");
        fmo_pixel_label_set_text(hint_label,"上下键选择 · 确定打开\n长按下键返回通联");
    }bsp_lvgl_unlock();
}
void broadcast_view(bool beacon,const char *grid,const char *state){
    page=fmo::Page::Broadcast;
    if(!bsp_lvgl_lock(100))return;
    if(screen){stamp_widget_hide();ui_apply_mode(fmo::Page::Broadcast,beacon?"友台信标":"APRS CQ");lv_obj_set_height(relay_label,40);lv_obj_remove_flag(call_label,LV_OBJ_FLAG_HIDDEN);
        fmo_pixel_label_set_text(relay_label,beacon?"友台信标":"APRS CQ");fmo_pixel_label_set_text(call_label,grid&&*grid?grid:"未设置网格");fmo_pixel_label_set_text(state_label,state);
        fmo_pixel_label_set_text(hint_label,"确定返回菜单\n长按下键返回通联");
    }bsp_lvgl_unlock();
}
void stamp_view(const fmo::StampConfig &cfg,unsigned preview_index,const uint8_t *custom_pixels,const char *callsign,const char *status_text=nullptr){
    const unsigned total=fmo::stamp_choices(cfg,custom_pixels);
    preview_index%=total;
    const bool is_custom=preview_index==fmo::kBuiltinStampCount&&cfg.custom_present&&custom_pixels;
    const bool is_cloud=preview_index>=fmo::kBuiltinStampCount&&!is_custom;
    if(!bsp_lvgl_lock(100))return;
    if(screen){
        ui_apply_mode(fmo::Page::Stamp,"我的印章");
        const bool cloud_ready=is_cloud&&stamp_widget_show_cloud(cfg.style_id,cfg.color_rgb);
        if(is_cloud){if(!cloud_ready)stamp_widget_hide();}
        else if(is_custom)stamp_widget_show(custom_pixels,cfg.color_rgb);
        else stamp_widget_show_builtin(preview_index,cfg.color_rgb);
        lv_obj_remove_flag(call_label,LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(relay_label,40);
        const char *shown_call=(callsign&&*callsign)?fmo::bare_callsign(callsign):"FMO STAMP";
        fmo_pixel_label_set_text(call_label,shown_call);
        char info[80],state[80];
        if(is_cloud)std::snprintf(info,sizeof(info),"云端印章 · %s\n%s",cfg.style_id,cfg.label);
        else if(is_custom)std::snprintf(info,sizeof(info),"定制图案 · CUSTOM\n%s",cfg.label[0]?cfg.label:"AI PASSPORT");
        else std::snprintf(info,sizeof(info),"%s · %s\n%s",fmo::stamp_builtin_id(preview_index),fmo::stamp_builtin_name(preview_index),cfg.label[0]?cfg.label:"AI PASSPORT");
        if(status_text&&*status_text)std::snprintf(state,sizeof(state),"%s",status_text);
        else if(is_cloud)std::snprintf(state,sizeof(state),"%s",cloud_ready?"当前已启用":"印章暂不可读");
        else std::snprintf(state,sizeof(state),"%u/%u · %s",preview_index+1,total,is_custom?(fmo::stamp_is_custom_style(cfg.style_id)?"当前已启用":"确定启用定制章"):(!std::strcmp(cfg.style_id,fmo::stamp_builtin_id(preview_index))?"当前已启用":"确定保存样式"));
        fmo_pixel_label_set_text(relay_label,info);
        fmo_pixel_label_set_text(state_label,state);
        fmo_pixel_label_set_text(hint_label,"上下切印章 · 确定保存\n长按下键返回通联");
    }bsp_lvgl_unlock();
}
void beep_view(const fmo::BeepConfig &cfg,unsigned mode_index,const char *status_text=nullptr){
    const unsigned total=cfg.custom_present?3u:2u;
    mode_index%=total;
    if(!bsp_lvgl_lock(100))return;
    if(screen){
        stamp_widget_hide();
        ui_apply_mode(fmo::Page::Beep,"结束信令音");
        lv_obj_add_flag(call_label,LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(relay_label,96);
        char rows[160]{};
        if(cfg.custom_present){
            const char *cname=fmo::beep_cloud_name(cfg.custom_id);
            char clabel[32]{};
            if(cname)std::snprintf(clabel,sizeof(clabel),"%s (#%u)",cname,static_cast<unsigned>(cfg.custom_id));
            else std::snprintf(clabel,sizeof(clabel),"自定义音 #%u",static_cast<unsigned>(cfg.custom_id));
            std::snprintf(rows,sizeof(rows),"%c 内置双音\n%c 关闭信令音\n%c %s",
                          mode_index==0?'>':' ',mode_index==1?'>':' ',mode_index==2?'>':' ',clabel);
        }else{
            std::snprintf(rows,sizeof(rows),"%c 内置双音\n%c 关闭信令音",
                          mode_index==0?'>':' ',mode_index==1?'>':' ');
        }
        char state[80]{};
        if(status_text&&*status_text){
            std::snprintf(state,sizeof(state),"%s",status_text);
        }else if(!cfg.enabled){
            std::snprintf(state,sizeof(state),"当前：已关闭");
        }else if(cfg.use_custom&&cfg.custom_present){
            const char *cname=fmo::beep_cloud_name(cfg.custom_id);
            if(cname)std::snprintf(state,sizeof(state),"当前：%s (#%u)",cname,static_cast<unsigned>(cfg.custom_id));
            else std::snprintf(state,sizeof(state),"当前：自定义音 #%u",static_cast<unsigned>(cfg.custom_id));
        }else{
            std::snprintf(state,sizeof(state),"当前：内置双音");
        }
        fmo_pixel_label_set_text(relay_label,rows);
        fmo_pixel_label_set_text(state_label,state);
        fmo_pixel_label_set_text(hint_label,"上下选择 · 确定保存试听\n长按下键返回通联");
    }bsp_lvgl_unlock();
}
void history_view(const fmo::ContactBook *book,unsigned index,bool available,const fmo::PeerStamps *peer_stamps=nullptr){
    if(!bsp_lvgl_lock(100))return;
    if(screen){
        ui_apply_mode(fmo::Page::History,"护照章册");
        lv_obj_set_height(relay_label,48);
        fmo_pixel_label_set_text(hint_label,"上下键翻阅 · 确定回菜单\n长按下键返回通联");
        if(!available||!book||!book->count){
            stamp_widget_hide();
            lv_obj_add_flag(call_label,LV_OBJ_FLAG_HIDDEN);
            fmo_pixel_label_set_text(relay_label,available?"暂无抄收记录":"抄收册暂不可读");
            fmo_pixel_label_set_text(state_label,available?"成功播放友台语音后记录":"原记录未被覆盖");
        }else {
            unsigned order[fmo::ContactBook::capacity];
            for(unsigned i=0;i<book->count;++i)order[i]=i;
            std::sort(order,order+book->count,[&](unsigned a,unsigned b){return book->contacts[a].last_seen>book->contacts[b].last_seen;});
            index%=book->count;const auto &c=book->contacts[order[index]];
            const char *learned=peer_stamps?peer_stamps->find(c.callsign):nullptr;
            const int bidx=learned?fmo::stamp_builtin_index(learned):-1;
            const unsigned style_idx=bidx>=0?unsigned(bidx):fmo::stamp_fallback_index(c.callsign);
            if(!stamp_widget_show_cloud(learned,fmo::kDefaultStampColor))
                stamp_widget_show_builtin(style_idx,fmo::kDefaultStampColor);
            const int offset=fmo_tz_offset_sec();
            char first[24]{},last[24]{},dates[100],count[80];tm date{};time_t utc=static_cast<time_t>(c.first_seen)+offset;
            gmtime_r(&utc,&date);std::strftime(first,sizeof(first),"%Y-%m-%d %H:%M",&date);utc=static_cast<time_t>(c.last_seen)+offset;
            gmtime_r(&utc,&date);std::strftime(last,sizeof(last),"%Y-%m-%d %H:%M",&date);
            std::snprintf(dates,sizeof(dates),"初次 %s\n最近 %s",first,last);
            std::snprintf(count,sizeof(count),"%u/%u 位 · 抄收 %lu 次",index+1,book->count,static_cast<unsigned long>(c.receptions));
            lv_obj_remove_flag(call_label,LV_OBJ_FLAG_HIDDEN);fmo_pixel_label_set_text(call_label,c.callsign);
            fmo_pixel_label_set_text(relay_label,dates);fmo_pixel_label_set_text(state_label,count);
        }
    }bsp_lvgl_unlock();
}
void peers_view(const fmo::PeerEvents *peers,unsigned index){
    if(!bsp_lvgl_lock(100))return;
    if(screen){
        stamp_widget_hide();
        ui_apply_mode(fmo::Page::Peers,"友台广播");
        lv_obj_set_height(relay_label,48);
        fmo_pixel_label_set_text(hint_label,"广播记录，不代表当前在线\n上下翻阅 · 确定回菜单\n长按下键返回通联");
        if(!peers||!peers->count){
            lv_obj_add_flag(call_label,LV_OBJ_FLAG_HIDDEN);
            fmo_pixel_label_set_text(relay_label,peers?"暂无有效友台广播":"广播记录内存不足");
            fmo_pixel_label_set_text(state_label,"仅显示验签通过的通知\n附近信标需先设置网格");
        }else {
            index%=peers->count;const auto &event=peers->events[index];
            const char *kind=event.kind==fmo::PeerKind::CQ?"CQ 呼叫":event.kind==fmo::PeerKind::OldFriendCQ?"老友呼叫":event.kind==fmo::PeerKind::Vocal?"语音活动通知":"上线通知";
            char details[112],position[80];
            std::snprintf(details,sizeof(details),"%s\n服务器 UID %lu",kind,static_cast<unsigned long>(event.server_uid));
            std::snprintf(position,sizeof(position),"%u/%u · 签名广播\n%s %s",index+1,peers->count,event.latitude,event.longitude);
            lv_obj_remove_flag(call_label,LV_OBJ_FLAG_HIDDEN);fmo_pixel_label_set_text(call_label,event.callsign);
            if(event.kind==fmo::PeerKind::Beacon){
                char rig[44],antenna[44],height[24];short_name(event.rig,rig);short_name(event.antenna,antenna);
                if(!event.antenna_height)std::strcpy(height,"高度未提供");
                else if(event.antenna_height>9999)std::strcpy(height,"9999+m");
                else std::snprintf(height,sizeof(height),"%lum",static_cast<unsigned long>(event.antenna_height));
                std::snprintf(details,sizeof(details),"%u/%u %sMHz\n信标 · %lu.%lukm · %s",index+1,peers->count,event.frequency,static_cast<unsigned long>(event.distance_m/1000),static_cast<unsigned long>(event.distance_m%1000/100),height);
                // Each equipment field has a separate bounded line.
                fmo_pixel_label_set_text(relay_label,details);
                char equipment[112];std::snprintf(equipment,sizeof(equipment),"设备 %s\n天线 %s",*rig?rig:"未提供",*antenna?antenna:"未提供");
                fmo_pixel_label_set_text(state_label,equipment);
                fmo_pixel_label_set_text(hint_label,"80km内签名信标，非在线名单\n上下翻阅 · 确定回菜单\n长按下键返回通联");
            }else {fmo_pixel_label_set_text(relay_label,details);fmo_pixel_label_set_text(state_label,position);}
        }
    }bsp_lvgl_unlock();
}
bool receive_peer(const char *line,size_t bytes,const fmo::Credential &identity,const char *root,uint32_t now,fmo::PeerEvents *peers,fmo::Navigation &nav,const fmo::BroadcastConfig *config=nullptr,const fmo::DiscoveryChain *chain=nullptr){
    if(!peers)return false;
    fmo::PeerAnnouncement event{};
    if(!fmo::peer_announcement(line,bytes,identity,root,now,&event,chain))return false;
    if(event.kind==fmo::PeerKind::Beacon&&(!config||!fmo::nearby_beacon(event,config->grid,&event.distance_m)))return false;
    if(!peers->add(event,now))return false;
    if(page==fmo::Page::Peers){nav.peer_index=0;peers_view(peers,0);}
    return true;
}
void announcement_view(const fmo::Announcements *announcements,const fmo::Navigation &nav){
    if(!bsp_lvgl_lock(100))return;
    if(screen){
        stamp_widget_hide();
        ui_apply_mode(fmo::Page::Announcements,"活动公告");
        lv_obj_add_flag(call_label,LV_OBJ_FLAG_HIDDEN);lv_obj_set_height(relay_label,96);
        if(!announcements||!announcements->count){
            fmo_pixel_label_set_text(relay_label,announcements?"暂无有效活动公告":"公告记录内存不足");
            fmo_pixel_label_set_text(state_label,"仅显示签名与正文摘要匹配的公告");
        }else {
            const unsigned index=nav.event_index%announcements->count;const auto &notice=announcements->notices[index];
            char body[fmo::kAnnouncementPageBytes],state[80];const unsigned pages=fmo::announcement_page(notice,0,body),selected=nav.event_page%pages;
            if(selected)fmo::announcement_page(notice,selected,body);
            std::snprintf(state,sizeof(state),"%u/%u · 页%u/%u\n%s",index+1,announcements->count,selected+1,pages,notice.body.callsign);
            fmo_pixel_label_set_text(relay_label,body);fmo_pixel_label_set_text(state_label,state);
        }
        fmo_pixel_label_set_text(hint_label,"上下翻页 · 确定回菜单\n长按下键返回通联\n文字公告，不自动执行");
    }bsp_lvgl_unlock();
}
void message_view(const fmo::AprsInbox *inbox,unsigned index){
    if(!bsp_lvgl_lock(100))return;
    if(screen){
        stamp_widget_hide();
        ui_apply_mode(fmo::Page::Messages,"短消息");
        lv_obj_add_flag(call_label,LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(relay_label,96);
        if(inbox&&inbox->count){
            const auto &message=inbox->messages[index%inbox->count];
            char state[64];
            std::snprintf(state,sizeof(state),"%u/%u · %s\n来源未验签",index%inbox->count+1,inbox->count,message.sender);
            fmo_pixel_label_set_text(relay_label,message.body);
            fmo_pixel_label_set_text(state_label,state);
        }else{
            fmo_pixel_label_set_text(relay_label,inbox?"暂无短消息":"短消息内存不足");
            fmo_pixel_label_set_text(state_label,"来源未验签");
        }
        fmo_pixel_label_set_text(hint_label,"上下键翻阅 · 确定回菜单\n仅保留本次会话");
    }
    bsp_lvgl_unlock();
}

void active_stations_view(const fmo::ActiveStations *stations,unsigned index){
    if(!bsp_lvgl_lock(100))return;
    if(screen){
        stamp_widget_hide();
        ui_apply_mode(fmo::Page::ActiveStations,"活跃台站");
        lv_obj_add_flag(call_label,LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(relay_label,96);
        if(stations&&stations->count){
            index%=stations->count;
            const auto &station=stations->entries[index];
            char state[80];
            if(station.relay_uid)std::snprintf(state,sizeof(state),"%u/%u · 来路 #%lu",index+1,stations->count,static_cast<unsigned long>(station.relay_uid));
            else std::snprintf(state,sizeof(state),"%u/%u · 来路未知",index+1,stations->count);
            fmo_pixel_label_set_text(relay_label,station.callsign);
            fmo_pixel_label_set_text(state_label,state);
        }else{
            fmo_pixel_label_set_text(relay_label,stations?"暂无活跃台站":"内存不足");
            fmo_pixel_label_set_text(state_label,"当前连接");
        }
        fmo_pixel_label_set_text(hint_label,"最近十分钟收到的语音\n上下键翻阅 · 确定回菜单");
    }
    bsp_lvgl_unlock();
}

void move_announcement(const fmo::Announcements *announcements,fmo::Navigation &nav,int delta){
    if(!announcements||!announcements->count){announcement_view(announcements,nav);return;}
    unsigned sizes[fmo::Announcements::capacity],total=0,current=0;char text[fmo::kAnnouncementPageBytes];
    const unsigned index=nav.event_index%announcements->count;
    for(unsigned i=0;i<announcements->count;++i){sizes[i]=fmo::announcement_page(announcements->notices[i],0,text);if(i<index)current+=sizes[i];total+=sizes[i];}
    current+=nav.event_page%sizes[index];current=(int(current)+delta%int(total)+int(total))%int(total);
    nav.event_index=0;while(current>=sizes[nav.event_index])current-=sizes[nav.event_index++];nav.event_page=current;
    announcement_view(announcements,nav);
}
// The STATUS parser needs a bounded 744-byte body. Keep that storage outside
// the task's long-lived frame and outside the certificate-verification path.
__attribute__((noinline)) bool receive_announcement_body(const char *line,size_t bytes,uint32_t now,fmo::Announcements *announcements){
    fmo::EventBody body{};
    return fmo::event_status(line,bytes,&body)&&announcements->body(body,now);
}
bool receive_announcement(const char *line,size_t bytes,const fmo::Credential &identity,const char *root,uint32_t now,fmo::Announcements *announcements,fmo::Navigation &nav,const fmo::DiscoveryChain *chain=nullptr){
    if(!announcements)return false;
    fmo::EventProof proof{};bool changed=false;
    if(fmo::joint_announcement(line,bytes,identity,root,now,&proof,chain))changed=announcements->proof(proof,now);
    else changed=receive_announcement_body(line,bytes,now,announcements);
    if(changed&&page==fmo::Page::Announcements){nav.event_index=nav.event_page=0;announcement_view(announcements,nav);}
    return changed;
}
void volume_view(unsigned percent,bool saved=true){
    if(!bsp_lvgl_lock(100))return;
    if(screen){char value[16];std::snprintf(value,sizeof(value),"%u%%",percent);
        stamp_widget_hide();
        ui_apply_mode(fmo::Page::Volume,"播放音量");
        lv_obj_set_height(relay_label,40);
        lv_obj_remove_flag(call_label,LV_OBJ_FLAG_HIDDEN);fmo_pixel_label_set_text(call_label,value);
        fmo_pixel_label_set_text(relay_label,"播放音量");fmo_pixel_label_set_text(state_label,saved?"上键加 · 下键减":"保存失败，音量未变");
        fmo_pixel_label_set_text(hint_label,"每次调整5% · 确定回菜单\n长按下键返回通联");
    }bsp_lvgl_unlock();
}
// Called by the input task, using the same persistent master volume as OS Settings.
void adjust_volume(int delta){
    const unsigned before=fmo_get_volume(),target=std::clamp<int>(int(before)+delta,0,100);
    const bool saved=before==target||fmo_save_volume(target);
    volume_percent=saved?target:before;volume_saved=saved;
    if(page==fmo::Page::Volume)volume_view(saved?target:before,saved);
    else {char hint[64];std::snprintf(hint,sizeof(hint),saved?"音量 %u%%":"音量保存失败，保持 %u%%",saved?target:before);show(hint);}
}
fmo::UiAction process_controls(fmo::Navigation &nav,fmo::RelayList &servers,const fmo::ContactBook *book,bool available,fmo::PeerEvents *peers=nullptr,fmo::Announcements *announcements=nullptr,fmo::Favorites *favorites=nullptr,bool favorites_writable=false,const fmo::StampConfig *stamp_cfg=nullptr,const uint8_t *custom_stamp=nullptr,const fmo::PeerStamps *peer_stamps=nullptr,const char *self_callsign=nullptr,const fmo::AprsInbox *inbox=nullptr,const fmo::BeepConfig *beep_cfg=nullptr,const fmo::ActiveStations *stations=nullptr){
    if(back_requested.exchange(false)){talk_requested=false;switch_requested=false;menu_requested=false;normal_view();}
    if(menu_requested.exchange(false)){talk_requested=false;page=fmo::Page::Menu;nav.menu_index=0;menu_view(nav.menu_index);}
    const unsigned next=next_requested.load(),previous=previous_requested.load();
    if(next!=nav.seen_next||previous!=nav.seen_previous){
        const int delta=int(std::min<unsigned>(next-nav.seen_next,64))-int(std::min<unsigned>(previous-nav.seen_previous,64));nav.seen_next=next;nav.seen_previous=previous;
        talk_requested=false;
        if(page==fmo::Page::Menu){nav.menu_index=(int(nav.menu_index)+delta%int(kMenuSize)+int(kMenuSize))%int(kMenuSize);menu_view(nav.menu_index);}
        else if(page==fmo::Page::History){if(book&&book->count)nav.history_index=(int(nav.history_index)+delta%int(book->count)+int(book->count))%int(book->count);history_view(book,nav.history_index,available,peer_stamps);}
        else if(page==fmo::Page::Favorites){if(favorites&&favorites->count)nav.favorite_index=(int(nav.favorite_index)+delta%int(favorites->count)+int(favorites->count))%int(favorites->count);favorites_view(favorites,servers,nav.favorite_index,favorites_writable);}
        else if(page==fmo::Page::Announcements){move_announcement(announcements,nav,delta);}
        else if(page==fmo::Page::Messages){
            if(inbox&&inbox->count){
                const int count=inbox->count;
                nav.message_index=(int(nav.message_index)+delta%count+count)%count;
            }
            message_view(inbox,nav.message_index);
        }
        else if(page==fmo::Page::ActiveStations||page==fmo::Page::DirectCall){
            if(stations&&stations->count){
                const int count=stations->count;
                nav.active_index=(int(nav.active_index)+delta%count+count)%count;
            }
            if(page==fmo::Page::ActiveStations)active_stations_view(stations,nav.active_index);
        }
        else if(page==fmo::Page::Peers){if(peers&&peers->count)nav.peer_index=(int(nav.peer_index)+delta%int(peers->count)+int(peers->count))%int(peers->count);peers_view(peers,nav.peer_index);}
        else if(page==fmo::Page::Stamp){
            const fmo::StampConfig fallback{};const auto &sc=stamp_cfg?*stamp_cfg:fallback;
            const unsigned total=fmo::stamp_choices(sc,custom_stamp);
            nav.stamp_index=(int(nav.stamp_index)+delta%int(total)+int(total))%int(total);
            stamp_view(sc,nav.stamp_index,custom_stamp,self_callsign);
        }
        else if(page==fmo::Page::Beep){
            const fmo::BeepConfig fallback{};const auto &bc=beep_cfg?*beep_cfg:fallback;
            const unsigned total=bc.custom_present?3u:2u;
            nav.beep_index=(int(nav.beep_index)+delta%int(total)+int(total))%int(total);
            beep_view(bc,nav.beep_index);
        }
        else if(page==fmo::Page::Servers){servers.move(delta);server_list_view(servers,time(nullptr),favorites);}
    }
    if(favorite_requested.exchange(false)&&(page==fmo::Page::Servers||page==fmo::Page::Favorites)){
        talk_requested=false;switch_requested=false;const bool removing=page==fmo::Page::Favorites;
        const char *message=edit_favorite(favorites,favorites_writable,servers,removing?nav.favorite_index:servers.index,removing);
        if(removing){if(favorites&&favorites->count)nav.favorite_index=std::min(nav.favorite_index,favorites->count-1);favorites_view(favorites,servers,nav.favorite_index,favorites_writable);}
        else server_list_view(servers,time(nullptr),favorites);
        if(bsp_lvgl_lock(100)){if(screen)fmo_pixel_label_set_text(state_label,message);bsp_lvgl_unlock();}
    }
    if(!switch_requested.exchange(false))return fmo::UiAction::None;
    if(page==fmo::Page::Menu){
        switch(nav.menu_index){
        case 0:page=fmo::Page::Servers;server_list_view(servers,time(nullptr),favorites);break;
        case 1:page=fmo::Page::History;nav.history_index=0;history_view(book,0,available,peer_stamps);break;
        case 2:page=fmo::Page::Volume;volume_view(volume_percent.load(),volume_saved.load());break;
        case 3:return fmo::UiAction::PhoneSetup;
        case 4:normal_view();break;
        case 5:return fmo::UiAction::Exit;
        case 6:return fmo::UiAction::CQ;
        case 7:return fmo::UiAction::Beacon;
        case 8:page=fmo::Page::Peers;nav.peer_index=0;peers_view(peers,0);break;
        case 9:page=fmo::Page::Announcements;nav.event_index=nav.event_page=0;announcement_view(announcements,nav);break;
        case 10:page=fmo::Page::Favorites;nav.favorite_index=0;favorites_view(favorites,servers,0,favorites_writable);break;
        case 11:{
            page=fmo::Page::Stamp;
            const fmo::StampConfig fallback{};const auto &sc=stamp_cfg?*stamp_cfg:fallback;
            if(fmo::stamp_is_custom_style(sc.style_id)&&sc.custom_present&&custom_stamp)nav.stamp_index=fmo::kBuiltinStampCount;
            else if(fmo::cloud_stamp_id(sc.style_id))nav.stamp_index=fmo::stamp_choices(sc,custom_stamp)-1;
            else {const int bi=fmo::stamp_builtin_index(sc.style_id);nav.stamp_index=bi>=0?unsigned(bi):0u;}
            stamp_view(sc,nav.stamp_index,custom_stamp,self_callsign);
            break;
        }
        case 12:page=fmo::Page::Messages;nav.message_index=0;message_view(inbox,0);break;
        case 13:{
            page=fmo::Page::Beep;
            const fmo::BeepConfig fallback{};const auto &bc=beep_cfg?*beep_cfg:fallback;
            nav.beep_index=!bc.enabled?1u:(bc.use_custom&&bc.custom_present?2u:0u);
            beep_view(bc,nav.beep_index);
            break;
        }
        case 14:return fmo::UiAction::ConnectBuiltin;
        case 15:return fmo::UiAction::ToggleSentinel;
        case 16:return fmo::UiAction::BackgroundListen;
        case 17:return fmo::UiAction::ToggleCompat;
        case 18:page=fmo::Page::ActiveStations;nav.active_index=0;active_stations_view(stations,0);break;
        case 19:return fmo::UiAction::ToggleDisplayFlip;
        case 20:return fmo::UiAction::ToggleRxLoudness;
        case 21:return fmo::UiAction::OpenDirectCall;
        case 22:return fmo::UiAction::ToggleRoll;
        case 23:return fmo::UiAction::OpenQsl;
        case 24:return fmo::UiAction::ExchangeQso;
        case 25:return fmo::UiAction::FetchLinkCard;
        case 26:return fmo::UiAction::PublishLinkCard;
        }
    }else if(page==fmo::Page::Stamp){return fmo::UiAction::SaveStamp;}
    else if(page==fmo::Page::Beep){return fmo::UiAction::SaveBeep;}
    else if(page==fmo::Page::DirectCall){return fmo::UiAction::StartDirectCall;}
    else if(page==fmo::Page::RollCode){normal_view();}
    else if(page==fmo::Page::History||page==fmo::Page::Volume||page==fmo::Page::Broadcast||page==fmo::Page::Peers||page==fmo::Page::Announcements||page==fmo::Page::Messages||page==fmo::Page::ActiveStations){page=fmo::Page::Menu;menu_view(nav.menu_index);}
    else if(page==fmo::Page::Favorites){
        const int slot=favorites&&favorites_writable?favorites->resolve(nav.favorite_index,servers,time(nullptr)):-1;
        if(slot>=0){servers.index=slot;return fmo::UiAction::Connect;}
        favorites_view(favorites,servers,nav.favorite_index,favorites_writable);
    }
    else if(page==fmo::Page::Servers)return servers.count?fmo::UiAction::Connect:fmo::UiAction::Discover;
    return fmo::UiAction::None;
}
void navigate(fmo::UiAction action){
    if(action==fmo::UiAction::PhoneSetup||action==fmo::UiAction::OpenQsl||action==fmo::UiAction::OpenGlobalSetup||action==fmo::UiAction::Exit||action==fmo::UiAction::BackgroundListen){
        talk_requested=false;
        // running remains true: registry cooperatively defers teardown until
        // this worker has stopped networking, saved its book and parked.
#ifdef ESP_PLATFORM
        if(action==fmo::UiAction::OpenGlobalSetup)fmo_switch_to_wifi_setup();
        else if(action==fmo::UiAction::Exit||action==fmo::UiAction::BackgroundListen)fmo_switch_to_launcher();
#else
        if(action==fmo::UiAction::PhoneSetup||action==fmo::UiAction::OpenQsl||action==fmo::UiAction::OpenGlobalSetup)fmo_switch_to_wifi_setup();
        else fmo_switch_to_launcher();
#endif
    }
}
const char *mqtt_connection_message(fmo::MqttConnection state){
    switch(state){
    case fmo::MqttConnection::Online:return "在线 · 长按确定讲话";
    case fmo::MqttConnection::AuthenticationRejected:return "服务器拒绝认证";
    case fmo::MqttConnection::BrokerRejected:return "服务器拒绝连接";
    case fmo::MqttConnection::TransportFailed:return "连接服务器失败";
    case fmo::MqttConnection::Disconnected:return "已断线 · 等待重连";
    case fmo::MqttConnection::LocalSetupFailed:return "无法启动服务器连接";
    default:return "正在连接服务器";
    }
}
int subscribe_dm(esp_mqtt_client_handle_t client,uint32_t uid){
    if(!uid)return kDmSubscriptionDenied;
    char topic[24];
    fmo::make_dm_topic(uid,topic);
    const int msg_id=esp_mqtt_client_subscribe(client,topic,0);
    return msg_id>0?msg_id:kDmSubscriptionDenied;
}
void event(void *,esp_event_base_t,int32_t id,void *data){
    auto *e=static_cast<esp_mqtt_event_handle_t>(data);
    if(id==MQTT_EVENT_CONNECTED){
        mqtt_inbox.reset();mqtt_connections.reset();mqtt_mutelist->reset();mqtt_connection=fmo::MqttConnection::Online;connected=true;
        dm_invitation.clear();
        esp_mqtt_client_subscribe(e->client,"FMO/RAW",0);
        // Subscribe from the MQTT task so even a fast SUBACK cannot race the
        // assignment of its message ID. Like FMO Passport v0.6.19, always
        // listen on FMO/DM/<uid> so incoming invitations work without paid
        // entitlement; only outbound DM initiation requires entitlement.
        dm_subscription=dm_local_uid?subscribe_dm(e->client,dm_local_uid):0;
        esp_mqtt_client_subscribe(e->client,"FMO/REGU/MUTELIST/#",1);
        esp_mqtt_client_subscribe(e->client,"$SYS/brokers/+/stats/connections/count",0);
        esp_mqtt_client_subscribe(e->client,"FMO/SERVER_INFO",0);
        if(const uint32_t srv_uid=mqtt_relay_uid.load()){
            char topic[40];
            std::snprintf(topic,sizeof(topic),"FMO/SERVER_INFO/SRV/%lu",static_cast<unsigned long>(srv_uid));
            esp_mqtt_client_subscribe(e->client,topic,0);
            std::snprintf(topic,sizeof(topic),"FMO/REGU/MUTELIST/SRV/%lu",static_cast<unsigned long>(srv_uid));
            esp_mqtt_client_subscribe(e->client,topic,1);
        }
        if(link_qso){
            link_qso->reset();
            char topic[24];fmo::link_qso_topic(dm_local_uid,topic);
            const int msg_id=esp_mqtt_client_subscribe(e->client,topic,1);
            link_qso->subscription=msg_id>0?msg_id:kDmSubscriptionDenied;
        }
        if(worker)xTaskNotifyGive(worker);
    }else if(id==MQTT_EVENT_SUBSCRIBED){
        auto update_subscription=[&](std::atomic<int> &subscription){
            const int pending=subscription.load();
            if(pending<=0||pending!=e->msg_id)return;
            subscription=e->data&&e->data_len==1&&static_cast<uint8_t>(e->data[0])<=2?
                         kDmSubscriptionReady:kDmSubscriptionDenied;
            if(worker)xTaskNotifyGive(worker);
        };
        update_subscription(dm_subscription);
        if(link_qso)update_subscription(link_qso->subscription);
#ifdef ESP_PLATFORM
    }else if(id==MQTT_EVENT_PUBLISHED){
        if(link_qso){
            link_qso->receipts.record(e->msg_id);
            if(worker)xTaskNotifyGive(worker);
        }
#endif
    }else if(id==MQTT_EVENT_DISCONNECTED||id==MQTT_EVENT_ERROR){
        using State=fmo::MqttConnection;
        if(id==MQTT_EVENT_ERROR){
            const auto *error=e->error_handle;
            if(error&&error->error_type==MQTT_ERROR_TYPE_CONNECTION_REFUSED){
                if(connected.load()){
                    // Match FMO Passport v0.6.24: ignore stale/transient connect-refused while link is still up.
                    return;
                }
                // MQTT 3.1.1 CONNACK codes 4 and 5 mean bad credentials or not authorized.
                const int code=error->connect_return_code;
                mqtt_connection=(code==4||code==5)?State::AuthenticationRejected:State::BrokerRejected;
            }else {
                mqtt_connection=State::TransportFailed;
            }
        }else{
            auto state=mqtt_connection.load();
            if(state==State::Online||state==State::Connecting)mqtt_connection=State::Disconnected;
        }
        connected=false;talk_requested=false;dm_subscription=0;dm_peer_uid=0;dm_initiated=false;dm_invitation.clear();mqtt_inbox.reset();mqtt_connections.reset();mqtt_mutelist->reset();
        if(link_qso)link_qso->reset();
        if(worker)xTaskNotifyGive(worker);
    }else if(id==MQTT_EVENT_DATA){
        if(stop_requested||!queue||!assembly)return;
#ifdef ESP_PLATFORM
        if(link_qso&&connected&&!talk_requested&&!dm_peer_uid){
            const auto result=link_qso->card.fragment(e->topic,e->topic_len,e->data,e->data_len,
                                                       e->current_data_offset,e->total_data_len);
            if(result!=fmo::LinkCardReceiver::Result::Unrelated){
                mqtt_inbox.reset();
                if(worker&&result!=fmo::LinkCardReceiver::Result::Consumed)xTaskNotifyGive(worker);
                return;
            }
        }
#endif
        const uint32_t dm_uid=dm_subscription==kDmSubscriptionReady?dm_local_uid.load():0;
        const uint32_t qso_uid=link_qso&&link_qso->subscription==kDmSubscriptionReady?dm_local_uid.load():0;
        const auto kind=mqtt_inbox.feed(e->topic,e->topic_len,e->data,e->data_len,e->current_data_offset,e->total_data_len,assembly,fmo::kPacketMax,dm_uid,e->retain,dm_peer_uid!=0,qso_uid);
        if(kind==fmo::MqttKind::Voice&&!dm_peer_uid){Raw raw{};raw.size=e->total_data_len;std::memcpy(raw.data,assembly,raw.size);xQueueSend(queue,&raw,0);if(worker)xTaskNotifyGive(worker);}
        else if(kind==fmo::MqttKind::DirectMessage){
            const std::string_view payload{reinterpret_cast<const char *>(assembly),static_cast<size_t>(e->total_data_len)};
            if(!fmo::dm_topic_matches(mqtt_inbox.last_topic,dm_uid)||!connected)return;
            if(payload==fmo::kDmGoodbye&&dm_peer_uid){
                dm_remote_bye=true;
                dm_hangup=true;
                talk_requested=false;
                if(worker)xTaskNotifyGive(worker);
            }else if(!dm_peer_uid&&dm_invitation.receive(payload,dm_uid,esp_timer_get_time())){
                main_needs_refresh=true;
                if(worker)xTaskNotifyGive(worker);
            }else if(dm_peer_uid&&payload.size()>=64){
                Raw raw{};raw.size=e->total_data_len;raw.direct=true;
                std::memcpy(raw.data,assembly,raw.size);
                xQueueSend(queue,&raw,0);
                if(worker)xTaskNotifyGive(worker);
            }
        }
        else if(kind==fmo::MqttKind::NodeConnections){uint32_t count;if(fmo::node_connection_count(assembly,e->total_data_len,&count))mqtt_connections.update(count,esp_timer_get_time());}
        else if(kind==fmo::MqttKind::ServerInfo){uint32_t online=0;if(fmo::parse_server_info(assembly,static_cast<size_t>(e->total_data_len),&online))mqtt_connections.update(online,esp_timer_get_time());}
        else if(kind==fmo::MqttKind::MuteList){mqtt_mutelist->apply_topic(mqtt_inbox.last_topic,assembly,static_cast<size_t>(e->total_data_len));}
        else if(kind==fmo::MqttKind::LinkQso&&connected&&link_qso&&
                fmo::link_qso_topic_matches(mqtt_inbox.last_topic,qso_uid)&&
                link_qso->feed(assembly,e->total_data_len,qso_uid,time(nullptr))){
            main_needs_refresh=true;
            if(worker)xTaskNotifyGive(worker);
        }
    }
}
void close_mqtt(){
    std::lock_guard<std::mutex> lock(mute_mqtt_lifetime);
    connected=false;talk_requested=false;
    if(mqtt){esp_mqtt_client_stop(mqtt);esp_mqtt_client_destroy(mqtt);mqtt=nullptr;}
    link_qso.reset();
    dm_local_uid=0;dm_peer_uid=0;dm_subscription=0;mqtt_relay_uid=0;dm_hangup=false;dm_remote_bye=false;dm_initiated=false;dm_invitation.clear();mqtt_inbox.reset();mqtt_connections.reset();mqtt_mutelist.reset();mqtt_connection=fmo::MqttConnection::Connecting;if(queue)xQueueReset(queue);
}
bool start_mqtt(const fmo::Credential &identity,const uint8_t *secret,const fmo::Relay &relay,std::string *uri,std::string *password){
    std::lock_guard<std::mutex> lock(mute_mqtt_lifetime);
    ++mute_relay_session;
    mqtt_connection=fmo::MqttConnection::LocalSetupFailed;
    const bool builtin=fmo::is_builtin_relay(relay);
    const bool auth_ok=builtin?fmo::guest_jwt_password(identity,time(nullptr),password):fmo::auth_password(identity,secret,relay,time(nullptr),password);
    if(!auth_ok)return false;
    *uri="mqtt://"+std::string(relay.host)+":"+std::to_string(relay.port);
    // Match the reference firmware's stable per-callsign session identity.
    // esp_mqtt_client_init copies this string synchronously in IDF 5.5.3.
    char client_id[32],username[20];
    std::snprintf(client_id,sizeof(client_id),"PASSPORT-%.12s",fmo::bare_callsign(identity.callsign));
    fmo::mqtt_username_for_relay(identity,relay,username);
    esp_mqtt_client_config_t config{};config.broker.address.uri=uri->c_str();config.credentials.client_id=client_id;config.credentials.username=username;config.credentials.authentication.password=password->c_str();config.session.keepalive=30;config.session.protocol_ver=MQTT_PROTOCOL_V_3_1_1;config.network.disable_auto_reconnect=true;config.network.timeout_ms=1500;config.task.stack_size=6144;config.buffer.size=2048;config.buffer.out_size=8192;
    mqtt=esp_mqtt_client_init(&config);if(!mqtt)return false;
    mqtt_mutelist.reset(new(std::nothrow) fmo::MuteList);
    if(!mqtt_mutelist){esp_mqtt_client_destroy(mqtt);mqtt=nullptr;return false;}
    dm_local_uid=builtin?0:identity.uid;
    mqtt_relay_uid=builtin?1845u:relay.uid;
    if(fmo::link_qso_uid(dm_local_uid)&&fmo::link_qso_enabled())link_qso.reset(new(std::nothrow) fmo::LinkQsoInbox);
    dm_entitled_until=builtin?0:fmo::load_direct_call_entitlement(identity,time(nullptr));
    mqtt_connection=fmo::MqttConnection::Connecting;
    if(esp_mqtt_client_register_event(mqtt,static_cast<esp_mqtt_event_id_t>(ESP_EVENT_ANY_ID),event,nullptr)!=ESP_OK||esp_mqtt_client_start(mqtt)!=ESP_OK){esp_mqtt_client_destroy(mqtt);mqtt=nullptr;mqtt_mutelist.reset();link_qso.reset();dm_local_uid=0;mqtt_relay_uid=0;mqtt_connection=fmo::MqttConnection::LocalSetupFailed;return false;}
    return true;
}
bool socket_write(int fd,const char *data,size_t size){
    size_t at=0;unsigned waits=0;
    while(at<size&&!stop_requested){
        const int n=send(fd,data+at,size-at,0);if(n>0){at+=n;continue;}
        if(n<0&&errno==EINTR){if(++waits<=5)continue;return false;}
        if(n>=0||(errno!=EAGAIN&&errno!=EWOULDBLOCK)||++waits>5)return false;
        fd_set writable;FD_ZERO(&writable);FD_SET(fd,&writable);timeval timeout{0,20000};if(select(fd+1,nullptr,&writable,nullptr,&timeout)<0&&errno!=EINTR)return false;
    }return at==size;
}
// A signal interruption is transient, just like a nonblocking socket with
// no data. Defer to the next worker iteration so stop/PTT remain responsive.
// -2 means retry later; zero is orderly EOF; -1 is a fatal socket error.
int socket_read(int fd,char *data,size_t capacity){
    const int n=recv(fd,data,capacity,0);
    if(n<0&&(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK))return -2;
    return n;
}
// Restart only the discovery socket, preserving MQTT/audio and trusted cache.
// A monotonic cooldown prevents repeated button presses from flooding logins.
bool restart_discovery(int &fd,int64_t &next_attempt,int64_t &next_manual,int64_t now){
    if(now<next_manual)return false;
    if(fd>=0)close(fd);
    fd=-1;next_attempt=0;next_manual=now+15000000;
    return true;
}
void discovery_retry_view(bool restarted,bool ready=true){
    if(page!=fmo::Page::Servers||!bsp_lvgl_lock(100))return;
    if(screen)fmo_pixel_label_set_text(state_label,!ready?"请先完成校时与证书配置":restarted?"正在重新连接发现服务":"请稍后再试，间隔15秒");
    bsp_lvgl_unlock();
}
int open_aprs(const char *host){
    addrinfo hints{},*info=nullptr;hints.ai_family=AF_INET;hints.ai_socktype=SOCK_STREAM;
    if(getaddrinfo(host,"14580",&hints,&info))return -1;
    int fd=-1;
    for(auto *p=info;p&&!stop_requested;p=p->ai_next){
        fd=socket(p->ai_family,p->ai_socktype,p->ai_protocol);if(fd<0)continue;
        fcntl(fd,F_SETFL,fcntl(fd,F_GETFL,0)|O_NONBLOCK);
        const int rc=connect(fd,p->ai_addr,p->ai_addrlen);bool ready=rc==0;const bool pending=rc<0&&errno==EINPROGRESS;
        for(unsigned n=0;!ready&&pending&&n<30&&!stop_requested;++n){fd_set write;FD_ZERO(&write);FD_SET(fd,&write);timeval timeout{0,100000};const int result=select(fd+1,nullptr,&write,nullptr,&timeout);if(result>0){int error=0;socklen_t bytes=sizeof(error);ready=getsockopt(fd,SOL_SOCKET,SO_ERROR,&error,&bytes)==0&&!error;break;}if(result<0)break;}
        if(ready){int enabled=1;setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&enabled,sizeof(enabled));break;}
        close(fd);fd=-1;
    }
    freeaddrinfo(info);return fd;
}
int decode_radpcm(const fmo::Frame &frame,int16_t *pcm){
    static constexpr int steps[]={7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767};
    static constexpr int indices[]={-1,-1,-1,-1,2,4,6,8};
    if(!frame.data||frame.size<16||frame.size>328||frame.data[4]>88)return -1;
    const unsigned sample_count=static_cast<unsigned>(frame.size-8)*2u;
    int predictor=static_cast<int16_t>(frame.data[2]|uint16_t(frame.data[3])<<8),index=frame.data[4];
    for(unsigned i=0;i<sample_count;++i){const unsigned nibble=(frame.data[8+i/2]>>(i%2?0:4))&15;int step=steps[index],diff=step>>3;if(nibble&1)diff+=step>>2;if(nibble&2)diff+=step>>1;if(nibble&4)diff+=step;predictor=std::clamp(predictor+((nibble&8)?-diff:diff),-32768,32767);index=std::clamp(index+indices[nibble&7],0,88);pcm[i]=predictor;}
    return static_cast<int>(sample_count);
}
void stop_capture(bool &audio,bool &capturing,bool &encoding,bool &decoder_ready){
    if(!capturing)return;
    bsp_audio_deinit();audio=capturing=encoding=decoder_ready=false;
    if(queue)xQueueReset(queue);
}
void cleanup_session(fmo::Credential &identity,uint8_t *secret,std::string &uri,std::string &password,std::string &error,int &aprs,bool audio){
    talk_requested=false;
    close_mqtt();
    if(aprs>=0){close(aprs);aprs=-1;}
    if(audio)bsp_audio_deinit();
    fmo_clock_stop();
    sodium_memzero(secret,64);
    if(!password.empty())sodium_memzero(password.data(),password.size());
    // vTaskDelete does not unwind C++ locals. Release every owning string
    // before parking the task, rather than merely clearing its length.
    std::string{}.swap(password);
    std::string{}.swap(uri);
    std::string{}.swap(error);
    std::string{}.swap(identity.user_json);
    std::string{}.swap(identity.intermediate_json);
}
fmo::SessionRevocation reject_revoked_session(fmo::Credential &identity,uint8_t *secret,std::string &uri,std::string &password,std::string &error,
                            int &aprs,bool &audio,bool &capturing,bool &encoding,bool &decoder_ready,uint32_t epoch,uint32_t now){
    const auto result=fmo::revocation_session_state(identity,epoch,now);
    if(result==fmo::SessionRevocation::Allowed)return result;
    cleanup_session(identity,secret,uri,password,error,aprs,audio);
    audio=capturing=encoding=decoder_ready=false;current_speaker[0]=0;
    if(queue)xQueueReset(queue);
    return result;
}
__attribute__((noinline)) void play_local_beep(const fmo::BeepConfig &cfg,bool &audio,bool capturing,int16_t *pcm){
    if(!cfg.enabled||capturing||stop_requested)return;
    bool temp_audio=false;
    if(!audio){
        if(bsp_audio_init_playback()!=ESP_OK)return;
        if(bsp_audio_set_format(8000,16,1)!=ESP_OK){bsp_audio_deinit();return;}
        bsp_audio_set_volume(100);
        temp_audio=true;
    }
    fmo::BeepStream stream;
    stream.open(cfg);
    const uint32_t total=stream.total_samples();
    for(uint32_t off=0;off<total&&!stop_requested&&!talk_requested;off+=fmo::kBeepFrameSamples){
        const uint32_t n=std::min<uint32_t>(fmo::kBeepFrameSamples,total-off);
        stream.read_samples(off,pcm,n);
        if(bsp_audio_write(pcm,n*sizeof(int16_t))!=ESP_OK)break;
    }
    stream.close();
    if(temp_audio)bsp_audio_deinit();
}
bool publish_fmo_voice(uint32_t target,const uint8_t *data,size_t bytes){
    if(target&&(dm_subscription!=kDmSubscriptionReady||(dm_initiated&&time(nullptr)>=dm_entitled_until)))return false;
    if(!mqtt||!connected||!bytes||dm_peer_uid.load()!=target||dm_hangup)return false;
    char topic[24];
    if(target)fmo::make_dm_topic(target,topic);
    return esp_mqtt_client_publish(mqtt,target?topic:"FMO/RAW",reinterpret_cast<const char *>(data),bytes,0,0)>=0;
}

__attribute__((noinline)) void finish_ptt_with_beep(const fmo::BeepConfig &cfg,const fmo::Credential &identity,
                                                    const fmo::Relay &selected,OpusEncoder *encoder,
                                                    uint32_t stream_begin,int64_t tx_start,uint16_t &tx_index,
                                                    bool &audio,bool &capturing,bool &encoding,bool &decoder_ready,
                                                    int16_t *pcm,uint8_t *encoded,uint8_t *outgoing,fmo::Packet &packet,
                                                    bool compat_tx,uint32_t target){
    // Release capture immediately so no post-release microphone samples are retained.
    if(capturing){bsp_audio_deinit();audio=capturing=false;}
    fmo::BeepStream stream;
    stream.open(cfg);
    const uint32_t total=stream.total_samples();
    const char *tx_call=compat_tx?fmo::bare_callsign(identity.callsign):identity.callsign;
    ESP_LOGI("fmo","Roger beep (%s, %lu samples) TX+play",stream.is_custom()?"custom":"builtin",static_cast<unsigned long>(total));
    if(connected&&mqtt&&encoder){
        for(uint32_t off=0;off<total&&!stop_requested&&connected&&!talk_requested;off+=fmo::kBeepFrameSamples){
            if(esp_timer_get_time()-tx_start>=60000000)break;
            stream.read_samples(off,pcm,fmo::kBeepFrameSamples);
            const int bytes=opus_encode(encoder,pcm,static_cast<int>(fmo::kBeepFrameSamples),encoded,1275);
            if(bytes<=0)break;
            packet={};
            packet.vendor=0x1001;packet.uid=identity.uid;std::strcpy(packet.callsign,tx_call);
            packet.server_uid=selected.uid;packet.stream_begin=stream_begin;
            packet.timestamp=stream_begin+static_cast<uint32_t>((esp_timer_get_time()-tx_start)/1000);
            packet.count=1;packet.frames[0]={1,encoded,static_cast<size_t>(bytes),tx_index++};
            if(!tx_index)tx_index=1;
            const auto n=fmo::write_packet(outgoing,1400,packet);
            if(!publish_fmo_voice(target,outgoing,n))break;
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }
    encoding=false;decoder_ready=false;
    if(!stop_requested&&!talk_requested){
        audio=bsp_audio_init_playback()==ESP_OK;
        if(audio)audio=bsp_audio_set_format(8000,16,1)==ESP_OK;
        if(!audio){bsp_audio_deinit();}
        else{
            bsp_audio_set_volume(100);
            for(uint32_t off=0;off<total&&!stop_requested&&!talk_requested;off+=fmo::kBeepFrameSamples){
                const uint32_t n=std::min<uint32_t>(fmo::kBeepFrameSamples,total-off);
                stream.read_samples(off,pcm,n);
                if(bsp_audio_write(pcm,n*sizeof(int16_t))!=ESP_OK)break;
            }
        }
    }
    stream.close();
}
#ifdef ESP_PLATFORM
void direct_call_view(const fmo::DmHello &hello,const fmo::ActiveStations *stations,unsigned index,int subscription){
    if(!bsp_lvgl_lock(100))return;
    if(screen){
        stamp_widget_hide();
        ui_apply_mode(fmo::Page::DirectCall,"单呼请求");
        lv_obj_add_flag(call_label,LV_OBJ_FLAG_HIDDEN);
        const auto *station=stations&&index<stations->count?&stations->entries[index]:nullptr;
        if(subscription!=kDmSubscriptionReady){
            fmo_pixel_label_set_text(relay_label,subscription>0?"等待中继确认订阅":
                                    subscription==kDmSubscriptionDenied?"中继未接受单呼订阅":"中继单呼未就绪");
            fmo_pixel_label_set_text(state_label,"");
            fmo_pixel_label_set_text(hint_label,"长按下键返回");
        }else{
            fmo_pixel_label_set_text(relay_label,hello.uid?hello.callsign:station?station->callsign:"等待单呼请求");
            fmo_pixel_label_set_text(state_label,hello.uid?"收到邀请 · 来源未验签":"当前中继的活跃台站");
            fmo_pixel_label_set_text(hint_label,hello.uid?"确定接听 · 长按下键返回":"上下选台 · 确定单呼\n长按下键返回");
        }
    }
    bsp_lvgl_unlock();
}
#endif
#ifdef ESP_PLATFORM
lv_display_rotation_t original_rotation=LV_DISPLAY_ROTATION_0;
bool flipped_display=false;

void apply_fmo_rotation(bool flipped){
    if(!screen)return;
    auto *display=lv_obj_get_display(screen);
    const auto rotation=flipped?static_cast<lv_display_rotation_t>((original_rotation+2)%4):original_rotation;
    lv_display_set_rotation(display,rotation);
    flipped_display=flipped;
}
#endif
void run(void *){
    struct WorkerScratch {
        fmo::Credential identity{};
        fmo::RelayList servers{};
        fmo::Relay selected{};
        fmo::Relay discovered{};
        fmo::StationStatus snapshot{};
        fmo::StampConfig stamp_cfg{};
        fmo::BeepConfig beep_cfg{};
        fmo::BroadcastConfig broadcast{};
        fmo::Packet packet{};
        int16_t pcm[640]{};
        uint8_t encoded[1275]{};
        uint8_t outgoing[1400]{};
        char line[513]{};
        char chunk[256]{};
        alignas(4) uint8_t raw_storage[4+fmo::kPacketMax]{};
        struct ObservedRelay { fmo::Relay relay{}; uint32_t valid_until=0; fmo::StationStatus status{}; };
        ObservedRelay observed[12]{};
        unsigned observed_count=0;
        char peer_pass_calls[16][13]{};
        unsigned peer_pass_count=0;
        uint32_t rejected_uids[16]{};
        unsigned rejected_count=0;
        char listen_name[48]{};
        char listen_call[13]{};
    };
    uint8_t secret[64]{};std::string error,uri,password;int aprs=-1;bool audio=false,capturing=false;
    std::unique_ptr<WorkerScratch> scratch(new(std::nothrow) WorkerScratch);
    if(!scratch){show("FMO内存不足");running=false;vTaskSuspend(nullptr);return;}
    auto &identity=scratch->identity;auto &servers=scratch->servers;auto *pcm=scratch->pcm;
    auto &stamp_cfg=scratch->stamp_cfg;auto &beep_cfg=scratch->beep_cfg;auto &broadcast=scratch->broadcast;
    bool cache_dirty=false;int64_t next_cache_save=0;
    // Heap-owned to preserve the worker's bounded audio stack. vTaskDelete
    // skips destructors, so cleanup explicitly releases all buffers before park.
    std::unique_ptr<fmo::ContactBook> book(new(std::nothrow) fmo::ContactBook);
    std::unique_ptr<fmo::PeerEvents> peers(new(std::nothrow) fmo::PeerEvents);
    std::unique_ptr<fmo::ActiveStations> stations(new(std::nothrow) fmo::ActiveStations);
    std::unique_ptr<fmo::AprsInbox> inbox(new(std::nothrow) fmo::AprsInbox);
    std::unique_ptr<fmo::Announcements> announcements(new(std::nothrow) fmo::Announcements);
    std::unique_ptr<fmo::Favorites> favorites(new(std::nothrow) fmo::Favorites);
    std::unique_ptr<fmo::PeerStamps> peer_stamps(new(std::nothrow) fmo::PeerStamps);
    std::unique_ptr<fmo::PeerMetaCache> peer_meta(new(std::nothrow) fmo::PeerMetaCache);
#ifdef ESP_PLATFORM
    bool peer_meta_dirty=false;int64_t next_peer_meta_save=esp_timer_get_time()+180000000;
    if(peer_meta)load_peer_meta_flash(peer_meta.get());
#endif
    const bool stamp_writable=fmo::load_stamp_config(&stamp_cfg)!=fmo::StampLoad::Unavailable;
    const bool beep_writable=fmo::load_beep_config(&beep_cfg)!=fmo::BeepLoad::Unavailable;
    std::unique_ptr<uint8_t[]> custom_stamp;
    if(stamp_writable&&stamp_cfg.custom_present){
        custom_stamp.reset(new(std::nothrow) uint8_t[fmo::kStampPixelBytes]);
        if(custom_stamp&&fmo::load_custom_stamp_image(stamp_cfg,custom_stamp.get())!=fmo::StampLoad::Ready)custom_stamp.reset();
    }
    const bool peer_stamps_writable=peer_stamps&&fmo::load_peer_stamps(peer_stamps.get())!=fmo::StampLoad::Unavailable;
    bool peer_stamps_dirty=false;
    const bool favorites_writable=favorites&&fmo::load_favorites(favorites.get())!=fmo::FavoritesLoad::Unavailable;
    bool book_dirty=false;const bool book_writable=book&&fmo::load_contact_book(book.get())!=fmo::BookLoad::Unavailable;
    int64_t next_book_save=esp_timer_get_time()+60000000;
    const bool broadcast_config_ok=fmo::load_broadcast_config(&broadcast);bool broadcast_ready=false;
    bool compat_tx=fmo::compat_tx_enabled();
    bool rx_loudness=fmo::rx_loudness_enabled();
    fmo::RxLoudness rx_gain;
    std::string aprs_login_text,aprs_login_call;
#ifdef ESP_PLATFORM
    fmo::LinkQsoLogEntry pending_qso_log{};
    int64_t next_qso_save=0;
    const auto save_pending_qso=[&](){
        if(!pending_qso_log.peer_uid)return true;
        if(fmo::append_link_qso_log(pending_qso_log)==fmo::LinkQsoLogSave::Unavailable){
            next_qso_save=esp_timer_get_time()+5'000'000;
            return false;
        }
        pending_qso_log={};
        return true;
    };
#endif
    auto cleanup=[&](){
#ifdef ESP_PLATFORM
        save_pending_qso();
        fmo_cloud_backup_poll(false);
        fmo_http_stop_lan();
        if(peer_meta_dirty&&peer_meta){save_peer_meta_flash(*peer_meta);peer_meta_dirty=false;}
#endif
        std::string{}.swap(aprs_login_text);std::string{}.swap(aprs_login_call);cleanup_session(identity,secret,uri,password,error,aprs,audio);if(cache_dirty&&scratch)fmo::save_relay_cache(scratch->servers,time(nullptr));if(book_dirty)fmo::save_contact_book(*book);if(peer_stamps_dirty&&peer_stamps)fmo::save_peer_stamps(*peer_stamps);book.reset();peers.reset();announcements.reset();stations.reset();inbox.reset();favorites.reset();peer_stamps.reset();peer_meta.reset();custom_stamp.reset();scratch.reset();};
    fmo::Navigation nav;
#ifdef ESP_PLATFORM
    uint32_t shown_dm_uid=0;
    unsigned shown_dm_index=0;
    int shown_dm_subscription=0;
    bool roll_enabled=false;
#endif
    [[maybe_unused]] int64_t dm_last_activity=0;
    [[maybe_unused]] bool dm_peer_heard=false;
#ifdef ESP_PLATFORM
    fmo::LinkQsoFrame qso_incoming{},qso_answered{},qso_card_peer{};
    fmo::LinkQsoTurns::Turn qso_outgoing{};
    int64_t qso_sent=0,qso_incoming_at=0,qso_notice_until=0;
    uint64_t qso_request_utc=0;
    int qso_reply_id=0;
    uint32_t qso_reply_mark=0;
    int64_t qso_reply_until=0;
    uint32_t card_watch=0;
    int64_t card_deadline=0;
    bool card_image_subscribed=false;
    unsigned qso_session=0;
    const char *qso_notice=nullptr;
    auto record_qso=[&](const fmo::LinkQsoFrame &frame,uint64_t request,fmo::LinkQsoLogKind kind){
        pending_qso_log={identity.uid,frame.uid,scratch->selected.uid,static_cast<uint32_t>(time(nullptr)),
                         static_cast<uint32_t>(request),{},kind};
        std::memcpy(pending_qso_log.callsign,frame.call,sizeof(pending_qso_log.callsign));
        next_qso_save=0;
    };
    const auto enqueue_card=[](void *client,const char *topic,const char *data,size_t bytes){
        return esp_mqtt_client_enqueue(static_cast<esp_mqtt_client_handle_t>(client),topic,data,bytes,1,1,false);
    };
    auto stop_card=[&](){
        if(link_qso)link_qso->card.cancel();
        if(card_watch&&mqtt&&connected){
            char topic[36];
            fmo::link_card_topic(card_watch,false,topic);esp_mqtt_client_unsubscribe(mqtt,topic);
            if(card_image_subscribed){
                fmo::link_card_topic(card_watch,true,topic);esp_mqtt_client_unsubscribe(mqtt,topic);
            }
        }
        card_watch=0;card_image_subscribed=false;
    };
    auto send_qso=[&](uint32_t peer,fmo::LinkQsoKind kind){
        if(!mqtt||!connected||!link_qso||link_qso->subscription!=kDmSubscriptionReady||
           !fmo::link_qso_uid(peer)||fmo::revocation_state(identity,time(nullptr))==fmo::RevocationState::Revoked)return -1;
        fmo::LinkQsoFrame frame;
        frame.uid=identity.uid;frame.utc=time(nullptr);frame.kind=kind;
        std::snprintf(frame.call,sizeof(frame.call),"%s",identity.callsign);
        const size_t glen=std::min<size_t>(6,std::strlen(broadcast.grid));
        if(fmo::link_qso_grid({broadcast.grid,glen}))std::memcpy(frame.grid,broadcast.grid,glen);
        uint8_t payload[fmo::kLinkQsoBytes];
        char topic[24];fmo::link_qso_topic(peer,topic);
        if(!fmo::write_link_qso(payload,frame))return -1;
        return esp_mqtt_client_enqueue(mqtt,topic,reinterpret_cast<const char *>(payload),sizeof(payload),1,0,false);
    };
#endif
    auto service_controls=[&](){if(announcements&&announcements->prune(time(nullptr))&&page==fmo::Page::Announcements)announcement_view(announcements.get(),nav);
        if(stations){
            const bool online=connected;
            const bool changed=online?stations->prune(esp_timer_get_time()):stations->count!=0;
            if(!online)stations->count=0;
            if(changed&&page==fmo::Page::ActiveStations){nav.active_index=0;active_stations_view(stations.get(),0);}
        }
        const auto action=process_controls(nav,servers,book.get(),book_writable,peers.get(),announcements.get(),favorites.get(),favorites_writable,&stamp_cfg,custom_stamp.get(),peer_stamps.get(),identity.callsign,inbox.get(),&beep_cfg,stations.get());
#ifdef ESP_PLATFORM
        if(action==fmo::UiAction::PublishLinkCard){
            normal_view();
            if(!connected||!link_qso||link_qso->subscription!=kDmSubscriptionReady||roll_enabled||dm_peer_uid){
                show("请连接支持QSO的中继");
            }else if(link_qso->publisher.pending()||card_watch){
                show("正在传输卡片");
            }else if(fmo_http_busy()||talk_requested||audio||
                     fmo::revocation_state(identity,time(nullptr))==fmo::RevocationState::Revoked){
                show("当前不能发布卡片");
            }else {
                fmo_cloud_backup_poll(false);
                const int64_t now=esp_timer_get_time();
                const bool started=link_qso->publisher.begin(identity.uid,identity.callsign,now,link_qso->receipts,enqueue_card,mqtt);
                qso_notice=started?"正在发布本台卡片":"发布未开始 · 检查本机卡片";
                qso_notice_until=now+8'000'000;
                show(qso_notice);
            }
            return fmo::UiAction::None;
        }
        if(action==fmo::UiAction::FetchLinkCard){
            normal_view();
            if(!connected||!link_qso||!qso_card_peer.uid||roll_enabled||dm_peer_uid){
                show("请先在当前中继完成QSO确认");
            }else if(card_watch||link_qso->publisher.pending()){
                show("正在接收友台卡片");
            }else if(link_qso->card.begin(qso_card_peer.uid,qso_card_peer.call)){
                char topic[36];fmo::link_card_topic(qso_card_peer.uid,false,topic);
                if(esp_mqtt_client_subscribe(mqtt,topic,1)>0){
                    card_watch=qso_card_peer.uid;card_deadline=esp_timer_get_time()+15'000'000;
                    fmo_cloud_backup_poll(false);
                    show("正在接收友台卡片",nullptr,qso_card_peer.call);
                }else{stop_card();show("卡片主题订阅失败");}
            }
            return fmo::UiAction::None;
        }
        if(action==fmo::UiAction::ExchangeQso){
            normal_view();
            const int64_t now=esp_timer_get_time();
            const auto set_notice=[&](const char *message){
                qso_notice=message;qso_notice_until=now+8'000'000;
                show(message);
            };
            if(!connected||!link_qso||link_qso->subscription!=kDmSubscriptionReady){
                set_notice(link_qso&&link_qso->subscription==kDmSubscriptionDenied?
                           "中继拒绝QSO订阅":!fmo::link_qso_enabled()?
                           "请先在手机设置开启中继QSO":"QSO订阅未就绪");
            }else if(pending_qso_log.peer_uid){
                set_notice("上次QSO记录保存待重试");
            }else if(qso_reply_id>0){
                set_notice("等待中继确认QSO回执");
            }else if(roll_enabled||dm_peer_uid){
                set_notice("请先退出点名或单呼");
            }else if(qso_outgoing.uid&&now-qso_sent<fmo::kLinkQsoAckUs&&!qso_incoming.uid){
                set_notice("正在等待对方QSO确认");
            }else {
                if(qso_incoming.uid&&!fmo::link_qso_fresh(qso_incoming.utc,time(nullptr)))qso_incoming={};
                const auto peer=link_qso->turns.eligible(identity.uid,now,qso_incoming.uid);
                if(!peer.uid||(qso_incoming.uid&&std::strcmp(fmo::bare_callsign(peer.call),fmo::bare_callsign(qso_incoming.call)))||
                   !std::strcmp(fmo::bare_callsign(peer.call),fmo::bare_callsign(identity.callsign))){
                    set_notice("QSO需双方轮流各两次及十秒");
                }else if(qso_incoming.uid){
                    qso_reply_mark=link_qso->receipts.mark();
                    qso_reply_id=send_qso(peer.uid,fmo::LinkQsoKind::Ack);
                    if(qso_reply_id>0){
                        qso_reply_until=now+12'000'000;
                        qso_outgoing={};
                        set_notice("等待中继确认QSO回执");
                    }else set_notice("QSO回执提交失败");
                }else if(send_qso(peer.uid,fmo::LinkQsoKind::Request)>0){
                    qso_outgoing=peer;qso_sent=now;qso_request_utc=time(nullptr);
                    set_notice("已提交QSO请求 · 等待回执");
                }else set_notice("QSO请求提交失败");
            }
            return fmo::UiAction::None;
        }
        if(action==fmo::UiAction::ToggleRoll){
            fmo_cloud_backup_poll(false);
            if(roll_enabled){
                fmo_http_stop_lan();
                roll_enabled=false;
                normal_view();
                show("点名模式已关闭");
            }else if(connected){
                char url[96]{};
                roll_enabled=fmo_http_start_lan(url,sizeof(url),true);
                if(roll_enabled){
                    const std::string short_url="http://"+WifiManager::GetInstance().GetIpAddress()+"/roll";
                    page=fmo::Page::RollCode;
                    web_config_view(url,short_url.c_str(),true);
                }else{
                    normal_view();
                    show("点名模式启动失败");
                }
            }else{
                normal_view();
                show("连接中继后可开启点名");
            }
            return fmo::UiAction::None;
        }
        const bool qsl=action==fmo::UiAction::OpenQsl;
        if((action==fmo::UiAction::PhoneSetup||qsl||action==fmo::UiAction::BackgroundListen)&&roll_enabled){
            normal_view();
            show("请先关闭点名模式");
            return fmo::UiAction::None;
        }
        if(action==fmo::UiAction::OpenDirectCall){
            if(dm_peer_uid){
                talk_requested=false;
                dm_hangup=true;
                normal_view();
                return fmo::UiAction::None;
            }
            const auto hello=dm_invitation.current(esp_timer_get_time());
            if(!hello.uid&&time(nullptr)>=dm_entitled_until){
                normal_view();
                show("发起单呼需授权 · 收到邀请可直接接听");
                return fmo::UiAction::None;
            }
            page=fmo::Page::DirectCall;
            nav.active_index=shown_dm_index=0;
            shown_dm_uid=hello.uid;
            shown_dm_subscription=dm_subscription;
            direct_call_view(hello,stations.get(),0,shown_dm_subscription);
            return fmo::UiAction::None;
        }
        if(page==fmo::Page::DirectCall){
            const int64_t now=esp_timer_get_time();
            const auto hello=dm_invitation.current(now);
            const int subscription=dm_subscription.load();
            const bool answering=hello.uid!=0;
            const bool entitled=time(nullptr)<dm_entitled_until;
            if(action==fmo::UiAction::StartDirectCall&&subscription==kDmSubscriptionReady&&connected&&mqtt&&dm_local_uid&&
               (answering||entitled)&&fmo::revocation_state(identity,time(nullptr))!=fmo::RevocationState::Revoked){
                const auto *station=stations&&nav.active_index<stations->count?&stations->entries[nav.active_index]:nullptr;
                const uint32_t target=answering?hello.uid:station?station->uid:0;
                bool ok=false;
                if(target&&target!=identity.uid){
                    if(answering){
                        // Matches FMO Passport v0.6.19: answering an incoming DM enters DM directly without re-sending DMHELLO.
                        ok=true;
                    }else{
                        char payload[32],topic[24];
                        if(fmo::make_dm_hello(identity.uid,identity.callsign,payload)){
                            fmo::make_dm_topic(target,topic);
                            ok=esp_mqtt_client_publish(mqtt,topic,payload,strlen(payload),0,0)>=0&&connected;
                        }
                    }
                }
                if(ok){
                    talk_requested=false;
                    dm_remote_bye=false;dm_hangup=false;
                    dm_initiated=!answering;
                    if(queue)xQueueReset(queue);
                    dm_invitation.clear();
                    dm_last_activity=now;
                    dm_peer_heard=false;
                    dm_peer_uid=target;
                    normal_view();
                    show(answering?"单呼 · 长按确定讲话":"单呼 · 等待对方语音");
                    return fmo::UiAction::None;
                }
            }
            if(shown_dm_uid!=hello.uid||shown_dm_index!=nav.active_index||shown_dm_subscription!=subscription||
               action==fmo::UiAction::StartDirectCall){
                shown_dm_uid=hello.uid;
                shown_dm_index=nav.active_index;
                shown_dm_subscription=subscription;
                direct_call_view(hello,stations.get(),nav.active_index,subscription);
            }
            return fmo::UiAction::None;
        }
#endif
        if(action==fmo::UiAction::BackgroundListen)fmo::set_sentinel_session_armed(true);
        else if(action==fmo::UiAction::Exit)fmo::set_sentinel_session_armed(false);
        navigate(action);
        if(action==fmo::UiAction::BackgroundListen)return fmo::UiAction::None;
#ifdef ESP_PLATFORM
        if(action==fmo::UiAction::PhoneSetup||qsl){
            fmo_cloud_backup_poll(false);
            talk_requested=false;
            close_mqtt();
            if(!password.empty())sodium_memzero(password.data(),password.size());
            std::string{}.swap(password);std::string{}.swap(uri);std::string{}.swap(error);
            if(aprs>=0){close(aprs);aprs=-1;}
            if(audio){bsp_audio_deinit();audio=capturing=false;}
            save_pending_qso();
            if(cache_dirty&&scratch){fmo::save_relay_cache(scratch->servers,time(nullptr));cache_dirty=false;}
            if(book_dirty&&book){fmo::save_contact_book(*book);book_dirty=false;}
            if(peer_stamps_dirty&&peer_stamps){fmo::save_peer_stamps(*peer_stamps);peer_stamps_dirty=false;}
            if(peer_meta_dirty&&peer_meta){save_peer_meta_flash(*peer_meta);peer_meta_dirty=false;}
            // Temporarily release reloadable FMO buffers (~46 KB) so HTTPS CRL checks & uploads have ample SRAM.
            book.reset();peers.reset();announcements.reset();stations.reset();inbox.reset();favorites.reset();peer_stamps.reset();peer_meta.reset();custom_stamp.reset();
            if(queue){vQueueDelete(queue);queue=nullptr;}
            assembly=nullptr;
            if(rx_storage){sodium_memzero(rx_storage,kQueueCount*sizeof(Raw)+fmo::kPacketMax);delete[] rx_storage;rx_storage=nullptr;}
            if(stamp_image_buf){
                if(bsp_lvgl_lock(150)){stamp_widget_hide();lv_image_cache_drop(&stamp_dsc);bsp_lvgl_unlock();}
                delete[] stamp_image_buf;stamp_image_buf=nullptr;stamp_dsc={};
            }
            auto restore_fmo_buffers=[&](){
                constexpr size_t kRxBytes=kQueueCount*sizeof(Raw)+fmo::kPacketMax;
                if(!rx_storage){
                    rx_storage=new(std::nothrow) uint8_t[kRxBytes]();
                    if(rx_storage){
                        queue=xQueueCreateStatic(kQueueCount,sizeof(Raw),rx_storage,&queue_buffer);
                        assembly=queue?(rx_storage+kQueueCount*sizeof(Raw)):nullptr;
                    }
                }
                if(!stamp_image_buf){
                    stamp_image_buf=new(std::nothrow) uint8_t[fmo::kStampImageBytes]();
                    stamp_dsc={};
                    if(stamp_image_buf){
                        stamp_dsc.header.magic=LV_IMAGE_HEADER_MAGIC;
                        stamp_dsc.header.cf=LV_COLOR_FORMAT_I4;
                        stamp_dsc.header.w=fmo::kStampWidth;
                        stamp_dsc.header.h=fmo::kStampHeight;
                        stamp_dsc.header.stride=fmo::kStampWidth/2;
                        stamp_dsc.data_size=fmo::kStampImageBytes;
                        stamp_dsc.data=stamp_image_buf;
                    }
                }
                if(!book){book.reset(new(std::nothrow) fmo::ContactBook);if(book)fmo::load_contact_book(book.get());}
                if(!peers)peers.reset(new(std::nothrow) fmo::PeerEvents);
                if(!inbox)inbox.reset(new(std::nothrow) fmo::AprsInbox);
                if(!stations)stations.reset(new(std::nothrow) fmo::ActiveStations);
                if(!announcements)announcements.reset(new(std::nothrow) fmo::Announcements);
                if(!favorites){favorites.reset(new(std::nothrow) fmo::Favorites);if(favorites)fmo::load_favorites(favorites.get());}
                if(!peer_stamps){peer_stamps.reset(new(std::nothrow) fmo::PeerStamps);if(peer_stamps)fmo::load_peer_stamps(peer_stamps.get());}
                if(!peer_meta){peer_meta.reset(new(std::nothrow) fmo::PeerMetaCache);if(peer_meta)load_peer_meta_flash(peer_meta.get());}
            };
            char lan_url[96]{};
            if(WifiManager::GetInstance().IsConnected()&&fmo_http_start_lan(lan_url,sizeof(lan_url))){
                const std::string ip=WifiManager::GetInstance().GetIpAddress();
                char short_url[64]{};
                std::snprintf(short_url,sizeof(short_url),"http://%s/fmo%s",ip.c_str(),qsl?"?view=qsl":"");
                if(qsl)std::strncat(lan_url,"&view=qsl",sizeof(lan_url)-std::strlen(lan_url)-1);
                page=fmo::Page::WebConfig;
                back_requested=false;switch_requested=false;previous_requested=0;next_requested=0;
                web_config_view(lan_url,short_url,false,qsl);
                bool open_global=false;
                while(!stop_requested&&page==fmo::Page::WebConfig){
                    fmo_keep_awake();
                    if(back_requested.exchange(false)||switch_requested.exchange(false))break;
                    if(previous_requested.exchange(0)>0){open_global=true;break;}
                    next_requested.exchange(0);
                    if(!WifiManager::GetInstance().IsConnected())break;
                    ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(250));
                }
                for(int w=0;fmo_http_busy()&&w<3000;w+=50)vTaskDelay(pdMS_TO_TICKS(50));
                fmo_http_stop_lan();
                if(open_global){
                    fmo_switch_to_wifi_setup();
                    return fmo::UiAction::None;
                }
                if(stop_requested)return fmo::UiAction::None;
                // Hide QR before re-allocating FMO buffers so heap stays unfragmented.
                if(bsp_lvgl_lock(150)){qr_widget_hide();bsp_lvgl_unlock();}
                restore_fmo_buffers();
                // Hot-reload settings modified from the phone browser without rebooting or dropping Wi-Fi.
                fmo::load_beep_config(&beep_cfg);
                if(fmo::load_stamp_config(&stamp_cfg)!=fmo::StampLoad::Unavailable&&stamp_cfg.custom_present){
                    if(!custom_stamp)custom_stamp.reset(new(std::nothrow) uint8_t[fmo::kStampPixelBytes]);
                    if(custom_stamp&&fmo::load_custom_stamp_image(stamp_cfg,custom_stamp.get())!=fmo::StampLoad::Ready)custom_stamp.reset();
                }else{
                    custom_stamp.reset();
                }
                fmo::load_broadcast_config(&broadcast);
                compat_tx=fmo::compat_tx_enabled();
                const uint32_t reload_now=static_cast<uint32_t>(time(nullptr));
                fmo::load_relay_cache(&servers,reload_now);
                normal_view();
                return fmo::UiAction::PhoneSetup;
            }
            fmo_switch_to_wifi_setup();
            return fmo::UiAction::None;
        }
#endif
        if(action==fmo::UiAction::SaveStamp){
            const char *msg="印章配置不可写，未覆盖";
            if(stamp_writable){
                fmo::StampConfig next=stamp_cfg;
                const bool pick_custom=nav.stamp_index==fmo::kBuiltinStampCount&&stamp_cfg.custom_present&&custom_stamp;
                if(pick_custom)std::strcpy(next.style_id,"CUSTOM");
                else if(nav.stamp_index<fmo::kBuiltinStampCount)std::strcpy(next.style_id,fmo::stamp_builtin_id(nav.stamp_index));
                if(fmo::save_stamp_config(next)){stamp_cfg=next;msg="印章样式已保存";}
                else msg="印章保存失败，请重试";
            }
            stamp_view(stamp_cfg,nav.stamp_index,custom_stamp.get(),identity.callsign,msg);
            return fmo::UiAction::None;
        }
        if(action==fmo::UiAction::SaveBeep){
            const char *msg="信令音配置不可写，未覆盖";
            if(beep_writable){
                fmo::BeepConfig next=beep_cfg;
                const unsigned total=beep_cfg.custom_present?3u:2u;
                const unsigned mode=nav.beep_index%total;
                next.enabled=(mode!=1u);
                next.use_custom=(mode==2u&&beep_cfg.custom_present);
                if(fmo::save_beep_config(next)){
                    beep_cfg=next;
                    msg=!next.enabled?"结束信令音已关闭":(next.use_custom?"已启用自定义信令音":"已启用内置双音");
                    if(next.enabled)play_local_beep(beep_cfg,audio,capturing,pcm);
                }else msg="信令音保存失败，请重试";
            }
            beep_view(beep_cfg,nav.beep_index,msg);
            return fmo::UiAction::None;
        }
        if(action==fmo::UiAction::ToggleSentinel){
            const bool next=!fmo::sentinel_boot_enabled();
            const bool ok=fmo::set_sentinel_boot_enabled(next);
            const char *msg=ok?(next?"开机后台守听：已开启\n开机与退出FMO自动守听":"开机后台守听：已关闭\n仅点「转后台守听」生效"):"保存失败，请重试";
            if(bsp_lvgl_lock(100)){if(screen)fmo_pixel_label_set_text(state_label,msg);bsp_lvgl_unlock();}
            return fmo::UiAction::None;
        }
#ifdef ESP_PLATFORM
        if(action==fmo::UiAction::ToggleDisplayFlip){
            const bool next=!flipped_display;
            const bool saved=fmo::set_display_flip_enabled(next);
            if(bsp_lvgl_lock(-1)){
                if(saved)apply_fmo_rotation(next);
                if(screen)fmo_pixel_label_set_text(state_label,saved?(next?"已翻转 180°":"已恢复方向"):"方向保存失败");
                bsp_lvgl_unlock();
            }
            return fmo::UiAction::None;
        }
#endif
        if(action==fmo::UiAction::ToggleRxLoudness){
            const bool next=!rx_loudness;
            const bool saved=fmo::set_rx_loudness_enabled(next);
            if(saved){rx_loudness=next;rx_gain.reset();}
            if(bsp_lvgl_lock(100)){
                if(screen)fmo_pixel_label_set_text(state_label,saved?(next?"响度均衡已开启":"响度均衡已关闭"):"响度设置保存失败");
                bsp_lvgl_unlock();
            }
            return fmo::UiAction::None;
        }
        if(action==fmo::UiAction::ToggleCompat){
            const bool next=!compat_tx;
            const bool ok=fmo::set_compat_tx_enabled(next);
            if(ok)compat_tx=next;
            const char *msg=ok?(next?"兼容模式：已开启\n发射去P-前缀(裸呼号)":"兼容模式：已关闭\n发射使用证书原呼号"):"保存失败，请重试";
            if(bsp_lvgl_lock(100)){if(screen)fmo_pixel_label_set_text(state_label,msg);bsp_lvgl_unlock();}
            return fmo::UiAction::None;
        }
        if(action==fmo::UiAction::Discover&&!broadcast_ready){discovery_retry_view(false,false);return fmo::UiAction::None;}
        if(action==fmo::UiAction::CQ||action==fmo::UiAction::Beacon){broadcast_view(action==fmo::UiAction::Beacon,broadcast.grid,broadcast_ready?"正在检查广播条件":"请先完成校时与证书配置");if(!broadcast_ready)return fmo::UiAction::None;}
        return action;};
    // Setup and local history remain usable during time sync, while offline,
    // and before a certificate has been issued.
    auto wait_for_exit=[&](const char *state,const char *relay){while(!stop_requested){const auto act=service_controls();if(act==fmo::UiAction::Connect)normal_view();show(state,relay,identity.callsign);ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(1000));}};
    fmo_clock_start();
    while(!fmo_clock_valid()&&!stop_requested){service_controls();show("正在校准设备时间");ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(1000));}
    if(stop_requested){cleanup();running=false;vTaskSuspend(nullptr);return;}
    if(!fmo::load_identity(&identity,secret,&error)){ESP_LOGW("fmo","Identity not ready: %s",error.c_str());wait_for_exit(error.c_str(),"手机设置 → FMO 身份与证书");cleanup();running=false;vTaskSuspend(nullptr);return;}
    ESP_LOGI("fmo","Session ready uid=%lu beep=%s",static_cast<unsigned long>(identity.uid),beep_cfg.enabled?(beep_cfg.use_custom?"custom":"builtin"):"off");
    const auto restored=fmo::revocation_restore(identity,fmo_root_start,time(nullptr));
    const uint32_t revocation_epoch=restored.epoch;
    const auto initial_revocation=fmo::revocation_session_state(identity,revocation_epoch,time(nullptr));
    if(initial_revocation!=fmo::SessionRevocation::Allowed){
        sodium_memzero(secret,sizeof(secret));
        wait_for_exit(initial_revocation==fmo::SessionRevocation::Revoked?"本机身份已吊销，请重新申请":"身份已更新，请重新打开FMO","手机设置 → FMO 身份与证书");
        cleanup();running=false;vTaskSuspend(nullptr);return;
    }
    const bool aprs_tx_capable=broadcast_config_ok&&broadcast.enabled&&fmo::aprs_login(identity.callsign,broadcast,&aprs_login_text,&aprs_login_call);
    const bool aprs_capable=aprs_tx_capable||fmo::aprs_login(identity.callsign,fmo::BroadcastConfig{},&aprs_login_text,&aprs_login_call);
    fmo::load_relay_cache(&servers,time(nullptr));
    if(fmo_http_refresh_stations(&servers,identity.callsign))cache_dirty=true;
    auto &relays=servers.relays;auto &count=servers.count;auto &index=servers.index;
    auto &selected=scratch->selected;selected={};bool has_selected=fmo::load_relay(&selected);
    if(has_selected){
        const int refreshed=servers.refresh_saved_relay(selected,time(nullptr));
        if(refreshed>=0)index=refreshed;
        else if(servers.find(selected.uid)<0){
            if(count==fmo::RelayList::capacity)--count;
            if(servers.add(selected,0,time(nullptr)))index=count-1;
        }
        show("准备连接",selected.name[0]?selected.name:selected.host,identity.callsign);
    }
    else if(count){selected=relays[0];has_selected=true;fmo::save_relay(selected,&error);show("使用已验证服务器缓存",selected.name[0]?selected.name:selected.host,identity.callsign);}
    else {
        selected=fmo::builtin_relay();
        has_selected=true;
        ESP_LOGI("fmo","No saved/cached PASS relay; falling back to built-in relay %s:%u",selected.host,static_cast<unsigned>(selected.port));
        show("使用内置兜底中继",selected.name,identity.callsign);
    }
    const int decoder_bytes=opus_decoder_get_size(1),encoder_bytes=opus_encoder_get_size(1);
    if(decoder_bytes<=0||encoder_bytes<=0||static_cast<size_t>(std::max(decoder_bytes,encoder_bytes))>audio_workspace::kAuxBytes){wait_for_exit("语音编解码内存不足","可使用菜单查看记录或配网");cleanup();running=false;vTaskSuspend(nullptr);return;}
    auto *decoder=reinterpret_cast<OpusDecoder *>(audio_workspace::aux());auto *encoder=reinterpret_cast<OpusEncoder *>(audio_workspace::aux());
    bool encoding=false,decoder_ready=false,ptt_preempted=false,rx_ui_active=false;uint32_t stream_begin=0,last_uid=0,last_stream=0,rx_timer_sec=UINT32_MAX;int64_t last_rx=0,rx_stream_start=0,tx_start=0,next_connect=0,next_aprs=0,last_ui=0,audio_active_us=0,aprs_last_poll=0;unsigned aprs_server=0;int64_t next_manual_discovery=0;
    bool aprs_login_sent=false,aprs_ack=false,aprs_verified=false;int64_t aprs_opened=0,aprs_last_data=0,last_broadcast[2]={-60000000,-60000000};
    struct RxHudSnapshot { uint32_t uid=0,server_uid=0; uint8_t smeter=0,codec=0; char callsign[13]{}; } rx_hud_snap{};
    uint32_t favorite_on_connect_until=0;
    auto last_logged_mqtt=fmo::MqttConnection::Connecting;
    broadcast_ready=true;
    uint16_t tx_index=1;auto *line=scratch->line;size_t line_bytes=0;bool oversized_line=false;
    auto *encoded=scratch->encoded;auto *outgoing=scratch->outgoing;auto &packet=scratch->packet;
    auto &raw=*reinterpret_cast<Raw *>(scratch->raw_storage);
    static_assert(sizeof(scratch->raw_storage)>=sizeof(Raw));
    auto ensure_playback_audio=[&]()->bool{
        if(audio&&!capturing)return true;
        if(audio){bsp_audio_deinit();audio=capturing=false;}
        audio=bsp_audio_init_playback()==ESP_OK&&bsp_audio_set_format(8000,16,1)==ESP_OK;
        if(!audio){bsp_audio_deinit();return false;}
        bsp_audio_set_volume(100);
        audio_active_us=esp_timer_get_time();
        return true;
    };
    auto has_peer_pass=[&](const char *cs)->bool{
        for(unsigned i=0;i<scratch->peer_pass_count;++i)if(fmo::is_own_relay(cs,scratch->peer_pass_calls[i]))return true;
        return false;
    };
    auto is_priority_relay=[&](const fmo::Relay &r)->bool{
        return fmo::is_official_interop_relay(r.callsign)||fmo::is_own_relay(r.callsign,identity.callsign);
    };
    auto is_rejected_uid=[&](uint32_t uid)->bool{
        for(unsigned i=0;i<scratch->rejected_count;++i)if(scratch->rejected_uids[i]==uid)return true;
        return false;
    };
    auto mark_rejected_uid=[&](uint32_t uid){
        if(!uid||is_rejected_uid(uid))return;
        const unsigned slot=(scratch->rejected_count<16)?scratch->rejected_count++:0u;
        scratch->rejected_uids[slot]=uid;
    };
    auto evict_non_priority_relay=[&](bool rejected_only=false)->bool{
        if(!rejected_only&&servers.count<fmo::RelayList::capacity)return true;
        for(int pass=0;pass<(rejected_only?1:2);++pass){
            for(int i=int(servers.count)-1;i>=0;--i){
                const auto &r=servers.relays[i];
                if(is_priority_relay(r))continue;
                if(connected&&has_selected&&r.uid==selected.uid)continue;
                if(pass==0&&!is_rejected_uid(r.uid))continue;
                for(unsigned j=unsigned(i)+1;j<servers.count;++j){
                    servers.relays[j-1]=servers.relays[j];
                    servers.expires[j-1]=servers.expires[j];
                    servers.status[j-1]=servers.status[j];
                }
                --servers.count;
                servers.relays[servers.count]={};servers.expires[servers.count]=0;servers.status[servers.count]={};
                if(servers.count&&servers.index>=servers.count)servers.index=servers.count-1;
                return true;
            }
        }
        return false;
    };
    auto promote_interop_relay=[&](const fmo::Relay &r,uint32_t until,const fmo::StationStatus &st,const char *kind,uint32_t now_s)->bool{
        const bool heuristic=!std::strcmp(kind,"appasp");
        if(heuristic&&is_rejected_uid(r.uid))return false;
        if(servers.find(r.uid)<0){
            // Reserve at least 2 slots for verified Passport-CA, official BI4TES, and own relays;
            // heuristic APPASP relays may still replace previously auth-rejected heuristic slots.
            if(heuristic&&servers.count>=fmo::RelayList::capacity-2&&!evict_non_priority_relay(true))return false;
            if(!heuristic&&servers.count>=fmo::RelayList::capacity&&!evict_non_priority_relay(false))return false;
        }
        if(!servers.add(r,until,now_s,&st))return false;
        discovery_rejection=fmo::StationRejection::None;
        ESP_LOGI("fmo","Discovered %s interop relay %s (%s:%u uid=%lu)",kind,r.name,r.host,static_cast<unsigned>(r.port),static_cast<unsigned long>(r.uid));
        cache_dirty=true;
        if(favorites_writable&&favorites)fmo::remember_connected_relay(favorites.get(),r,until,now_s);
        if(!has_selected){selected=r;has_selected=true;index=servers.find(r.uid);fmo::save_relay(selected,&error);next_connect=0;}
        if(page==fmo::Page::Favorites)favorites_view(favorites.get(),servers,nav.favorite_index,favorites_writable);
        if(page==fmo::Page::Servers)server_list_view(servers,now_s,favorites.get());
        return true;
    };
    auto remember_observed=[&](const fmo::Relay &r,uint32_t until,const fmo::StationStatus &st,uint32_t now_s){
        unsigned kept=0;
        for(unsigned i=0;i<scratch->observed_count;++i){
            if(scratch->observed[i].valid_until<=now_s)continue;
            if(kept!=i)scratch->observed[kept]=scratch->observed[i];
            ++kept;
        }
        scratch->observed_count=kept;
        for(unsigned i=0;i<scratch->observed_count;++i){
            if(scratch->observed[i].relay.uid==r.uid){
                scratch->observed[i]={r,until,st};
                observed_fmo_count=scratch->observed_count;
                return;
            }
        }
        const unsigned slot=(scratch->observed_count<12)?scratch->observed_count++:0u;
        scratch->observed[slot]={r,until,st};
        observed_fmo_count=scratch->observed_count;
    };
    auto remember_peer_pass=[&](const char *cs,uint32_t now_s){
        if(!cs||!*cs)return;
        if(!has_peer_pass(cs)){
            const unsigned slot=(scratch->peer_pass_count<16)?scratch->peer_pass_count++:0u;
            std::snprintf(scratch->peer_pass_calls[slot],sizeof(scratch->peer_pass_calls[slot]),"%.12s",cs);
            ESP_LOGI("fmo","Learned APPASP PASS relay hint: %s",scratch->peer_pass_calls[slot]);
        }
        for(unsigned i=0;i<scratch->observed_count;++i){
            const auto &obs=scratch->observed[i];
            if(obs.valid_until>now_s&&fmo::is_own_relay(obs.relay.callsign,cs)){
                promote_interop_relay(obs.relay,obs.valid_until,obs.status,"appasp",now_s);
            }
        }
    };
    auto refresh_idle_main_ui=[&](){
        if(page!=fmo::Page::Main)return;
        if(dm_peer_uid){
            show(dm_peer_heard?"单呼 · 长按确定讲话":"单呼 · 等待对方语音");
            ui_apply_hero_meta("单呼","长按下键退出","语音发送到单呼对象");
            return;
        }
        const auto invitation=dm_invitation.current(esp_timer_get_time());
        if(invitation.uid){
            show("收到单呼邀请 · 从菜单接听",nullptr,invitation.callsign);
            return;
        }
#ifdef ESP_PLATFORM
        if(connected&&!roll_enabled){
            if(link_qso&&link_qso->publisher.pending()){
                show("正在发布本台卡片");return;
            }
            if(card_watch){
                show("正在接收友台卡片",nullptr,qso_card_peer.call);return;
            }
            if(qso_notice&&esp_timer_get_time()<qso_notice_until){
                show(qso_notice);return;
            }
            if(qso_incoming.uid&&fmo::link_qso_fresh(qso_incoming.utc,time(nullptr))){
                show("收到QSO请求 · 从菜单确认",nullptr,qso_incoming.call);return;
            }
            if(qso_outgoing.uid){
                show("等待对方QSO确认",nullptr,qso_outgoing.call);return;
            }
        }
#endif
        show(has_selected?mqtt_connection_message(mqtt_connection.load()):aprs>=0?"等待服务器签名广播":"服务器发现服务连接中",nullptr,current_speaker[0]?current_speaker:identity.callsign);
        if(has_selected)show_relay(selected,servers,time(nullptr));
        const char *foot_l=!has_selected?"等待选台":(fmo::is_builtin_relay(selected)?"内置兜底":(fmo::is_official_interop_relay(selected.callsign)?"官方互通":(fmo::is_own_relay(selected.callsign,identity.callsign)?"我的中继":"PASS中继")));
        char foot_r[24]{},meta[48]{};
        const unsigned vol=volume_percent.load();
        if(vol==0)std::snprintf(foot_r,sizeof(foot_r),"静音 0%%");
        else std::snprintf(foot_r,sizeof(foot_r),"音量 %u%%",vol);
        const unsigned obs=observed_fmo_count.load();
        if(aprs_ack)std::snprintf(meta,sizeof(meta),"APRS在线 可连%u 观察%u",unsigned(servers.count+1),obs);
        else std::snprintf(meta,sizeof(meta),"APRS%s · 信令音%s",aprs>=0?"连接中":"离线",beep_cfg.enabled?"开":"关");
#ifdef ESP_PLATFORM
        if(roll_enabled)ui_apply_hero_meta("点名模式",foot_r,meta);
        else
#endif
        ui_apply_hero_meta(foot_l,foot_r,meta);
    };
    auto render_rx_hud=[&](const RxHudSnapshot &pkt,uint32_t elapsed_sec,bool include_body){
        if(page!=fmo::Page::Main)return;
        uint32_t heard_count=0;
        if(book){
            const char *bare=fmo::bare_callsign(pkt.callsign);
            for(unsigned i=0;i<book->count;++i){
                if(book->contacts[i].uid==pkt.uid||(bare[0]&&!std::strcmp(fmo::bare_callsign(book->contacts[i].callsign),bare))){
                    heard_count=book->contacts[i].receptions;
                    break;
                }
            }
        }
        char foot_l[32]{},foot_r[24]{};
        if(dm_peer_uid)std::snprintf(foot_l,sizeof(foot_l),"单呼收听");
        else if(heard_count)std::snprintf(foot_l,sizeof(foot_l),"通联章 %lu 次",static_cast<unsigned long>(heard_count));
        else std::snprintf(foot_l,sizeof(foot_l),"首次通联");
        std::snprintf(foot_r,sizeof(foot_r),"收听 %lu:%02lu",static_cast<unsigned long>(elapsed_sec/60u),static_cast<unsigned long>(elapsed_sec%60u));
        if(!include_body){
            ui_apply_hero_meta(foot_l,foot_r,nullptr);
            return;
        }
        // Gather APRS metadata from PeerMetaCache + signed PeerEvents
        const auto *pm_found=peer_meta?peer_meta->find(pkt.callsign):nullptr;
        // Line 1: source relay (+ optional S-meter)
        char line1[64]{};
        if(pkt.server_uid&&pkt.server_uid!=selected.uid){
            const char *src_name=nullptr;
            const int slot=servers.find(pkt.server_uid);
            if(slot>=0)src_name=servers.relays[slot].name[0]?servers.relays[slot].name:servers.relays[slot].callsign;
            if(!src_name){
                for(unsigned i=0;i<scratch->observed_count;++i){
                    if(scratch->observed[i].relay.uid==pkt.server_uid){
                        src_name=scratch->observed[i].relay.name[0]?scratch->observed[i].relay.name:scratch->observed[i].relay.callsign;
                        break;
                    }
                }
            }
            if(!src_name&&pm_found&&pm_found->relay_name[0])src_name=pm_found->relay_name;
            if(src_name&&src_name[0]){
                char sn[44]{};short_name(src_name,sn);
                std::snprintf(line1,sizeof(line1),"来自 %s",sn);
            }else{
                std::snprintf(line1,sizeof(line1),"来自中继 #%lu",static_cast<unsigned long>(pkt.server_uid));
            }
        }else{
            char sn[44]{};short_name(selected.name[0]?selected.name:selected.callsign,sn);
            std::snprintf(line1,sizeof(line1),"收听 · %s",sn[0]?sn:"本台中继");
        }
        if(pkt.smeter>0){
            const size_t n=std::strlen(line1);
            if(n+6<sizeof(line1))std::snprintf(line1+n,sizeof(line1)-n," S%u",static_cast<unsigned>(pkt.smeter));
        }
        const char *lat=nullptr,*lon=nullptr,*freq_raw=nullptr,*rig=nullptr,*ant=nullptr,*qth=nullptr;
        if(pm_found){
            if(pm_found->latitude[0]&&pm_found->longitude[0]){lat=pm_found->latitude;lon=pm_found->longitude;}
            if(pm_found->frequency[0])freq_raw=pm_found->frequency;
            if(pm_found->rig[0])rig=pm_found->rig;
            if(pm_found->antenna[0])ant=pm_found->antenna;
            if(pm_found->qth[0])qth=pm_found->qth;
        }
        if(peers){
            const char *bare=fmo::bare_callsign(pkt.callsign);
            for(unsigned i=0;i<peers->count;++i){
                const auto &ev=peers->events[i];
                if(ev.uid==pkt.uid||(bare[0]&&!std::strcmp(fmo::bare_callsign(ev.callsign),bare))){
                    if((!lat||!lon)&&ev.latitude[0]&&ev.longitude[0]){lat=ev.latitude;lon=ev.longitude;}
                    if(!freq_raw&&ev.frequency[0])freq_raw=ev.frequency;
                    if(!rig&&ev.rig[0])rig=ev.rig;
                    if(!ant&&ev.antenna[0])ant=ev.antenna;
                    break;
                }
            }
        }
        char freq_str[12]{};
        if(freq_raw&&freq_raw[0]){
            std::snprintf(freq_str,sizeof(freq_str),"%s",freq_raw);
            if(std::strchr(freq_str,'.')){
                size_t len=std::strlen(freq_str);
                while(len>2&&freq_str[len-1]=='0'&&freq_str[len-2]!='.')freq_str[--len]=0;
            }
        }
        char loc_str[24]{},g6[7]{};
        bool loc_is_dist=false;
        uint32_t dist_m=0;uint16_t bearing_deg=0;
        if(lat&&lon)fmo::aprs_coords_to_grid(lat,lon,g6);
        if(lat&&lon&&broadcast.grid[0]&&fmo::aprs_distance_bearing(broadcast.grid,lat,lon,&dist_m,&bearing_deg)){
            loc_is_dist=true;
            if(dist_m<100000u)std::snprintf(loc_str,sizeof(loc_str),"%lu.%lukm %03u°",static_cast<unsigned long>(dist_m/1000u),static_cast<unsigned long>((dist_m%1000u)/100u),static_cast<unsigned>(bearing_deg));
            else std::snprintf(loc_str,sizeof(loc_str),"%lukm %03u°",static_cast<unsigned long>((dist_m+500u)/1000u),static_cast<unsigned>(bearing_deg));
        }else if(g6[0]){
            std::snprintf(loc_str,sizeof(loc_str),"%s",g6);
        }
        const char *bare_spk=fmo::bare_callsign(pkt.callsign);
        const bool qth_generic=(!qth||!qth[0]||!std::strcmp(qth,"Hello FMO")||(bare_spk[0]&&!std::strcmp(qth,bare_spk)));
        char auto_qth[32]{};
        if(qth_generic&&lat&&lon)fmo::aprs_coords_to_qth(lat,lon,auto_qth,sizeof(auto_qth));
        const char *qth_real=!qth_generic?qth:(auto_qth[0]?auto_qth:nullptr);
        // Line 2: concise APRS frequency / distance+bearing (or grid) / QTH (horizontal scroll if wider than 208px)
        char line2[96]{};bool qth_used=false,uid_used=false;
        auto append_part=[](char *dst,size_t cap,const char *part){
            if(!part||!*part)return;
            const size_t cur=std::strlen(dst);
            if(cur)std::snprintf(dst+cur,cap-cur," · %s",part);
            else std::snprintf(dst,cap,"%s",part);
        };
        if(freq_str[0]){char fb[20]{};std::snprintf(fb,sizeof(fb),"%sMHz",freq_str);append_part(line2,sizeof(line2),fb);}
        if(loc_str[0])append_part(line2,sizeof(line2),loc_str);
        if(!freq_str[0]&&qth_real){append_part(line2,sizeof(line2),qth_real);qth_used=true;}
        else if(!line2[0]&&qth&&qth[0]){append_part(line2,sizeof(line2),qth);qth_used=true;}
        if(!line2[0]){std::snprintf(line2,sizeof(line2),"UID %lu · 音量 %u%%",static_cast<unsigned long>(pkt.uid),volume_percent.load());uid_used=true;}
        // Line 3 (panel_meta): remaining QTH + rig + antenna, or clean static grid/codec fallback
        char meta_line[112]{};
        if(!qth_used&&qth_real)append_part(meta_line,sizeof(meta_line),qth_real);
        if(rig&&rig[0])append_part(meta_line,sizeof(meta_line),rig);
        if(ant&&ant[0])append_part(meta_line,sizeof(meta_line),ant);
        if(!meta_line[0]&&!qth_used&&qth&&qth[0]&&std::strcmp(qth,"Hello FMO")!=0)append_part(meta_line,sizeof(meta_line),qth);
        if(!meta_line[0]){
            const char *codec_name=(pkt.codec==1)?"Opus":"ADPCM";
            if(g6[0]&&loc_is_dist)std::snprintf(meta_line,sizeof(meta_line),"网格 %s · %s",g6,codec_name);
            else if(uid_used)std::snprintf(meta_line,sizeof(meta_line),"%s · 音量 %u%%",codec_name,volume_percent.load());
            else std::snprintf(meta_line,sizeof(meta_line),"%s · UID %lu",codec_name,static_cast<unsigned long>(pkt.uid));
        }
        char state_buf[220]{};
        std::snprintf(state_buf,sizeof(state_buf),"%s\n%s",line1,line2);
        if(has_selected)show_relay(selected,servers,time(nullptr));
        show(state_buf,nullptr,pkt.callsign[0]?pkt.callsign:current_speaker);
        ui_apply_hero_meta(foot_l,foot_r,meta_line);
    };
    uint32_t tx_target=0;
    while(!stop_requested){
        const int64_t now=esp_timer_get_time();
        if(dm_peer_uid&&(dm_hangup||now-dm_last_activity>=fmo::kDmIdleUs||(dm_initiated&&time(nullptr)>=dm_entitled_until))){
            talk_requested=false;
            ptt_released=false;
            const uint32_t target=dm_peer_uid.exchange(0);
            const bool remote=dm_remote_bye.exchange(false);
            dm_hangup=false;dm_initiated=false;
            if(!remote&&connected&&mqtt&&target){
                char topic[24];fmo::make_dm_topic(target,topic);
                esp_mqtt_client_publish(mqtt,topic,fmo::kDmGoodbye,sizeof(fmo::kDmGoodbye)-1,0,0);
            }
            if(queue)xQueueReset(queue);
            last_uid=last_stream=0;
            decoder_ready=false;
            show("已退出单呼");
        }
        // Free expired slots before processing broadcasts, including when full.
        // The active MQTT relay is kept separately; pruning never drops a call.
        if(servers.prune(time(nullptr))){cache_dirty=true;if(page==fmo::Page::Favorites)favorites_view(favorites.get(),servers,nav.favorite_index,favorites_writable);if(page==fmo::Page::Servers)server_list_view(servers,time(nullptr),favorites.get());if(has_selected)show_relay(selected,servers,time(nullptr));}
        if(peers&&peers->prune(time(nullptr))&&page==fmo::Page::Peers)peers_view(peers.get(),nav.peer_index);
#ifdef ESP_PLATFORM
        if(!connected||qso_session!=mute_relay_session){
            qso_session=mute_relay_session;
            if(link_qso){link_qso->turns.reset();link_qso->publisher.reset();}
            if(card_watch)stop_card();
            qso_incoming={};qso_outgoing={};qso_answered={};qso_card_peer={};qso_notice=nullptr;qso_reply_id=0;
        }
        if(pending_qso_log.peer_uid&&now>=next_qso_save&&!talk_requested&&!encoding&&now-last_rx>=1'000'000){
            const bool saved=save_pending_qso();
            qso_notice=saved?"QSO记录已保存":"QSO记录保存失败 · 等待重试";
            qso_notice_until=now+8'000'000;main_needs_refresh=true;
        }
        if(qso_reply_id>0&&link_qso){
            if(link_qso->receipts.take(qso_reply_id,qso_reply_mark)){
                qso_answered=qso_card_peer=qso_incoming;qso_incoming={};qso_reply_id=0;
                record_qso(qso_answered,qso_answered.utc,fmo::LinkQsoLogKind::ReplyBrokerAck);
                qso_notice="中继已确认收到QSO回执";
                qso_notice_until=now+8'000'000;main_needs_refresh=true;
            }else if(now>=qso_reply_until){
                qso_reply_id=0;qso_notice="中继未确认QSO回执";
                qso_notice_until=now+8'000'000;main_needs_refresh=true;
            }
        }
        if(qso_incoming.uid&&qso_reply_id<=0&&now-qso_incoming_at>=fmo::kLinkQsoAckUs)qso_incoming={};
        if(qso_outgoing.uid&&now-qso_sent>=fmo::kLinkQsoAckUs){
            qso_outgoing={};qso_notice="等待QSO回执超时";qso_notice_until=now+8'000'000;
        }
        if(connected&&link_qso&&link_qso->subscription==kDmSubscriptionReady&&!roll_enabled&&!dm_peer_uid){
            const auto receipt=link_qso->take(fmo::LinkQsoKind::Ack);
            if(receipt.uid&&qso_outgoing.uid==receipt.uid&&
               !std::strcmp(fmo::bare_callsign(qso_outgoing.call),fmo::bare_callsign(receipt.call))&&
               fmo::link_qso_fresh(receipt.utc,time(nullptr))&&receipt.utc+5>=qso_request_utc){
                record_qso(receipt,qso_request_utc,fmo::LinkQsoLogKind::PeerConfirmed);
                qso_card_peer=receipt;qso_outgoing={};
                qso_notice="对方已确认QSO";
                qso_notice_until=now+8'000'000;
                main_needs_refresh=true;
            }
            const auto request=link_qso->take(fmo::LinkQsoKind::Request);
            if(request.uid&&!qso_incoming.uid&&
               (qso_answered.uid!=request.uid||qso_answered.utc!=request.utc)&&
               std::strcmp(fmo::bare_callsign(request.call),fmo::bare_callsign(identity.callsign))&&
               fmo::link_qso_fresh(request.utc,time(nullptr))){
                qso_incoming=request;qso_incoming_at=now;qso_notice=nullptr;
                main_needs_refresh=true;
            }
        }
        if(connected&&link_qso&&link_qso->publisher.pending()){
            using PublishState=fmo::LinkCardPublisher::State;
            const uint32_t utc=time(nullptr);
            const bool valid=utc<identity.expires&&fmo::revocation_state(identity,utc)!=fmo::RevocationState::Revoked;
            const auto state=link_qso->publisher.poll(now,link_qso->receipts,valid?+enqueue_card:nullptr,mqtt);
            if(state==PublishState::Sent||state==PublishState::Failed){
                qso_notice=state==PublishState::Sent?"中继已确认卡片发布":"中继未确认卡片发布";
                qso_notice_until=now+8'000'000;main_needs_refresh=true;
            }
        }
        if(card_watch&&link_qso){
            using CardState=fmo::LinkCardReceiver::State;
            const auto state=link_qso->card.state();
            if(talk_requested||dm_peer_uid||roll_enabled||now>=card_deadline||
               state==CardState::Failed||state==CardState::Saved){
                qso_notice=state==CardState::Saved?"友台卡片已保存 · 手机查看":"卡片接收已停止";
                qso_notice_until=now+8'000'000;
                stop_card();main_needs_refresh=true;
            }else if(state==CardState::WaitingImage&&!card_image_subscribed){
                char topic[36];fmo::link_card_topic(card_watch,true,topic);
                if(esp_mqtt_client_subscribe(mqtt,topic,1)>0)card_image_subscribed=true;
                else {stop_card();show("卡片图片主题订阅失败");}
            }
        }
#endif
        const auto action=service_controls();
        if(stop_requested)break;
        if(main_needs_refresh.exchange(false)&&page==fmo::Page::Main){
            if(rx_ui_active&&now-last_rx<1000000&&rx_hud_snap.callsign[0]){
                const uint32_t sec=now>=rx_stream_start?static_cast<uint32_t>((now-rx_stream_start)/1000000):0u;
                render_rx_hud(rx_hud_snap,sec,true);
            }else{
                refresh_idle_main_ui();
                last_ui=now;
            }
        }
        const auto revocation=reject_revoked_session(identity,secret,uri,password,error,aprs,audio,capturing,encoding,decoder_ready,revocation_epoch,time(nullptr));
        if(revocation!=fmo::SessionRevocation::Allowed){
            broadcast_ready=false;
            wait_for_exit(revocation==fmo::SessionRevocation::Revoked?"本机身份已吊销，通联已停止":"身份已更新，请重新打开FMO","手机设置 → FMO 身份与证书");break;
        }
        if(static_cast<uint64_t>(time(nullptr))>=identity.expires){close_mqtt();if(aprs>=0){close(aprs);aprs=-1;}if(audio)bsp_audio_deinit();audio=capturing=false;sodium_memzero(secret,sizeof(secret));broadcast_ready=false;wait_for_exit("设备证书已过期，请重新申请","手机设置 → FMO 身份与证书");break;}
        // Only a physical PTT release may append a tone. Menu navigation,
        // capture failure, route preemption and timeout simply stop capture.
        if(!talk_requested){
            const bool released=ptt_released.exchange(false);
            if(released&&encoding&&tx_index!=1&&!ptt_preempted&&page==fmo::Page::Main&&
               connected&&dm_peer_uid==tx_target&&!dm_hangup&&WifiManager::GetInstance().IsConnected()&&beep_cfg.enabled&&now-tx_start<60000000){
                finish_ptt_with_beep(beep_cfg,identity,selected,encoder,stream_begin,tx_start,tx_index,audio,capturing,encoding,decoder_ready,pcm,encoded,outgoing,packet,compat_tx,tx_target);
                if(audio)audio_active_us=esp_timer_get_time();
            }else{
                stop_capture(audio,capturing,encoding,decoder_ready);
            }
            ptt_preempted=false;
        }
        if(action==fmo::UiAction::Discover)discovery_retry_view(restart_discovery(aprs,next_aprs,next_manual_discovery,now));
#ifdef ESP_PLATFORM
        if(action==fmo::UiAction::PhoneSetup){
            fmo::Relay reloaded{};
            if(fmo::load_relay(&reloaded)){selected=reloaded;has_selected=true;}
            else {selected=fmo::builtin_relay();has_selected=true;}
            next_connect=0;next_aprs=0;last_ui=0;
            show("正在重连中继",selected.name[0]?selected.name:selected.host,identity.callsign);
            show_relay(selected,servers,time(nullptr));
        }
#endif
        if(action==fmo::UiAction::ConnectBuiltin){
            favorite_on_connect_until=0;
            talk_requested=false;close_mqtt();
            selected=fmo::builtin_relay();has_selected=true;
            fmo::clear_relay(&error);next_connect=0;
            ESP_LOGI("fmo","Switched to built-in fallback relay %s:%u",selected.host,static_cast<unsigned>(selected.port));
            normal_view();show("正在连接内置中继",selected.name,identity.callsign);show_relay(selected,servers,time(nullptr));
        }
        if(action==fmo::UiAction::Connect&&count){
            favorite_on_connect_until=0;
            if(servers.expires[index]&&servers.expires[index]<=uint64_t(time(nullptr))){normal_view();show("服务器信息过期，等待更新");}
            else {
                talk_requested=false;close_mqtt();
                selected=relays[index];has_selected=true;
                if(favorites_writable&&favorites->find(selected)<0)favorite_on_connect_until=servers.expires[index];
                fmo::save_relay(selected,&error);next_connect=0;
                normal_view();show_relay(selected,servers,time(nullptr));
            }
        }
        if(favorite_on_connect_until&&connected&&!talk_requested&&now-last_rx>=2000000){
            const uint32_t signed_until=favorite_on_connect_until;
            favorite_on_connect_until=0;
            if(fmo::remember_connected_relay(favorites.get(),selected,signed_until,time(nullptr))){
                if(page==fmo::Page::Favorites)favorites_view(favorites.get(),servers,nav.favorite_index,favorites_writable);
                if(page==fmo::Page::Servers)server_list_view(servers,time(nullptr),favorites.get());
            }
        }
        if(action==fmo::UiAction::CQ||action==fmo::UiAction::Beacon){
            const bool beacon=action==fmo::UiAction::Beacon;const unsigned slot=beacon?1:0;const char *message=nullptr;
            const fmo::BroadcastGate gate{broadcast_ready,broadcast_config_ok,aprs_tx_capable,WifiManager::GetInstance().IsConnected(),aprs>=0,aprs_verified,has_selected&&connected&&!fmo::is_builtin_relay(selected),now,last_rx,last_broadcast[slot]};
            message=fmo::broadcast_block_reason(broadcast,beacon?fmo::BroadcastKind::Beacon:fmo::BroadcastKind::CQ,gate);
            if(!message){
                std::string frame;
                const char *st=(beacon&&broadcast.legacy_beacon&&!fmo::stamp_is_custom_style(stamp_cfg.style_id))?stamp_cfg.style_id:nullptr;
                if(!fmo::broadcast_frame(identity,secret,broadcast,beacon?fmo::BroadcastKind::Beacon:fmo::BroadcastKind::CQ,selected.uid,time(nullptr),&frame,st))message="报文生成失败，请缩短配置字段";
                else if(socket_write(aprs,frame.data(),frame.size())){last_broadcast[slot]=now;message="已写入APRS连接\n未确认远端接收";}
                else {close(aprs);aprs=-1;aprs_verified=false;message="发送未确认，请重连后重试";}
            }
            broadcast_view(beacon,broadcast.grid,message);
        }
        if(!WifiManager::GetInstance().IsConnected()){talk_requested=false;close_mqtt();if(aprs>=0){close(aprs);aprs=-1;}if(audio)bsp_audio_deinit();audio=capturing=encoding=decoder_ready=false;last_uid=last_stream=0;current_speaker[0]=0;show("网络未连接");ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(1000));continue;}
        if(aprs>=0&&((!aprs_ack&&now-aprs_opened>15000000)||now-aprs_last_data>90000000)){ESP_LOGW("fmo","APRS socket timeout (ack=%d), reconnecting",aprs_ack?1:0);close(aprs);aprs=-1;aprs_verified=false;}
        if(aprs_capable&&now>=next_aprs&&aprs<0&&!talk_requested&&now-last_rx>=1500000){const char *aprs_host=(aprs_server++%2)?"rotate.aprs2.net":"china.aprs2.net";aprs=open_aprs(aprs_host);ESP_LOGI("fmo","APRS connect %s -> fd=%d",aprs_host,aprs);next_aprs=now+30000000;aprs_opened=aprs_last_data=esp_timer_get_time();aprs_login_sent=aprs_ack=aprs_verified=false;line_bytes=0;oversized_line=false;}
        if(aprs>=0&&!talk_requested&&(now-last_rx>=200000||now-aprs_last_poll>=500000)){aprs_last_poll=now;auto *chunk=scratch->chunk;const int n=socket_read(aprs,chunk,sizeof(scratch->chunk));
            if(n==0||n==-1){ESP_LOGW("fmo","APRS closed (n=%d)",n);close(aprs);aprs=-1;}
            else if(n>0){aprs_last_data=now;for(int k=0;k<n;++k){char ch=chunk[k];if(ch=='\n'){
                if(line_bytes&&!oversized_line){if(line[line_bytes-1]=='\r')--line_bytes;line[line_bytes]=0;
                    const uint32_t now_s=static_cast<uint32_t>(time(nullptr));
                    if(line[0]=='#'){
                        if(!aprs_login_sent){if(socket_write(aprs,aprs_login_text.data(),aprs_login_text.size()))aprs_login_sent=true;else {close(aprs);aprs=-1;break;}}
                        else {const std::string prefix="# logresp "+aprs_login_call+" ";if(!std::strncmp(line,prefix.c_str(),prefix.size())){aprs_ack=true;aprs_verified=aprs_tx_capable&&fmo::aprs_login_verified(line,aprs_login_call.c_str());ESP_LOGI("fmo","APRS logresp ack (verified=%d)",aprs_verified?1:0);}}
                    }else{
                        // Always capture lightweight peer APRS metadata (zero crypto, ~1 us) so QSO RX HUD never misses packets during busy channels.
                        if(peer_meta){
                            fmo::PeerMeta pm{};
                            if(fmo::parse_aprs_peer_meta(line,line_bytes,now_s,&pm)){
                                peer_meta->remember(pm);
#ifdef ESP_PLATFORM
                                peer_meta_dirty=true;
#endif
                                if(rx_ui_active&&rx_hud_snap.callsign[0]&&!std::strcmp(fmo::bare_callsign(rx_hud_snap.callsign),pm.callsign)){
                                    const uint32_t sec=now>=rx_stream_start?static_cast<uint32_t>((now-rx_stream_start)/1000000):0u;
                                    render_rx_hud(rx_hud_snap,sec,true);
                                }
                            }
                        }
                        if(aprs_ack&&inbox&&inbox->receive(std::string_view(line,line_bytes),aprs_login_call)){
                            if(page==fmo::Page::Messages){
                                nav.message_index=0;
                                message_view(inbox.get(),0);
                            }
                        }else if(fmo::parse_appasp_listening(line,line_bytes,scratch->listen_name,scratch->listen_call)){
                            remember_peer_pass(scratch->listen_call,now_s);
                        }else if(!connected||now-last_rx>=1000000){auto &discovered=scratch->discovered;discovered={};uint32_t until=0;auto &snapshot=scratch->snapshot;snapshot={};fmo::StationRejection rejection;uint32_t unknown_issuer=0;
                            if(fmo::station_announcement(line,line_bytes,identity,fmo_root_start,now_s,&discovered,&until,&snapshot,&rejection,discovery_chain,&unknown_issuer)&&
                               (servers.find(discovered.uid)>=0||servers.count<fmo::RelayList::capacity||evict_non_priority_relay())&&
                               servers.add(discovered,until,now_s,&snapshot)){
                                discovery_rejection=fmo::StationRejection::None;
                                ESP_LOGI("fmo","Discovered verified relay %s (%s:%u uid=%lu)",discovered.name,discovered.host,static_cast<unsigned>(discovered.port),static_cast<unsigned long>(discovered.uid));
                                if(page==fmo::Page::Favorites)favorites_view(favorites.get(),servers,nav.favorite_index,favorites_writable);
                                cache_dirty=true;
                                if(!has_selected){selected=discovered;has_selected=true;index=servers.find(discovered.uid);fmo::save_relay(selected,&error);next_connect=0;}
                                if(page==fmo::Page::Servers)server_list_view(servers,now_s,favorites.get());
                            }else if(rejection==fmo::StationRejection::UnknownIssuer&&fmo::interop_station_announcement(line,line_bytes,now_s,&discovered,&until,&snapshot,&unknown_issuer)){
                                if(fmo::is_official_interop_relay(discovered.callsign)){
                                    promote_interop_relay(discovered,until,snapshot,"official",now_s);
                                }else if(fmo::is_own_relay(discovered.callsign,identity.callsign)){
                                    promote_interop_relay(discovered,until,snapshot,"own",now_s);
                                }else if(has_peer_pass(discovered.callsign)){
                                    promote_interop_relay(discovered,until,snapshot,"appasp",now_s);
                                }else{
                                    remember_observed(discovered,until,snapshot,now_s);
                                    if(!count){
                                        discovery_unknown_issuer=unknown_issuer;
                                        discovery_rejection=rejection;
                                        if(page==fmo::Page::Servers)server_list_view(servers,now_s,favorites.get());
                                    }
                                }
                            }else if(rejection==fmo::StationRejection::NotStation){
                                if(!receive_peer(line,line_bytes,identity,fmo_root_start,now_s,peers.get(),nav,broadcast_config_ok?&broadcast:nullptr,discovery_chain)&&
                                   !receive_announcement(line,line_bytes,identity,fmo_root_start,now_s,announcements.get(),nav,discovery_chain)&&
                                   peer_stamps_writable&&peer_stamps){
                                    char peer_call[13]{},peer_sty[8]{};
                                    if(fmo::parse_pat1_stamp(line,line_bytes,peer_call,peer_sty)&&peer_stamps->remember(peer_call,peer_sty))peer_stamps_dirty=true;
                                }
                            }else if(!count&&(rejection==fmo::StationRejection::UnknownIssuer||rejection==fmo::StationRejection::CertificateInvalid||rejection==fmo::StationRejection::SignatureInvalid)){
                                if(discovery_rejection.load()!=rejection||discovery_unknown_issuer.load()!=unknown_issuer){
                                    ESP_LOGW("fmo","Station beacon rejected: reason=%d issuerSn=%lu",static_cast<int>(rejection),static_cast<unsigned long>(unknown_issuer));
                                }
                                discovery_unknown_issuer=unknown_issuer;
                                discovery_rejection=rejection;
                                if(page==fmo::Page::Servers)server_list_view(servers,now_s,favorites.get());
                            }
                        }
                    }
                }line_bytes=0;oversized_line=false;
            }else if(line_bytes<512&&!oversized_line)line[line_bytes++]=ch;else oversized_line=true;}}
        }
#ifdef ESP_PLATFORM
        if(peer_meta_dirty&&peer_meta&&!talk_requested&&!encoding&&now-last_rx>=3000000&&now>=next_peer_meta_save){
            save_peer_meta_flash(*peer_meta);peer_meta_dirty=false;next_peer_meta_save=now+180000000;
        }
#endif
        if(cache_dirty&&!talk_requested&&!encoding&&now-last_rx>=2000000&&now>=next_cache_save){if(fmo::save_relay_cache(servers,time(nullptr)))cache_dirty=false;next_cache_save=now+60000000;}
        if((book_dirty||peer_stamps_dirty)&&!talk_requested&&!encoding&&now-last_rx>=2000000&&now>=next_book_save){
            if(book_dirty&&fmo::save_contact_book(*book)){
                book_dirty=false;
#ifdef ESP_PLATFORM
                fmo_cloud_backup_changed();
#endif
            }
            if(peer_stamps_dirty&&peer_stamps&&fmo::save_peer_stamps(*peer_stamps)){
                peer_stamps_dirty=false;
#ifdef ESP_PLATFORM
                fmo_cloud_backup_changed();
#endif
            }
            next_book_save=now+60000000;
        }
#ifdef ESP_PLATFORM
        fmo_cloud_backup_poll(page==fmo::Page::Main&&!roll_enabled&&!dm_peer_uid&&!talk_requested&&!card_watch&&
                              (!link_qso||!link_qso->publisher.pending())&&
                              !encoding&&!audio&&!book_dirty&&!peer_stamps_dirty&&now-last_rx>=4000000);
#endif
        const auto cur_mqtt=mqtt_connection.load();
        if(cur_mqtt!=last_logged_mqtt){
            ESP_LOGI("fmo","MQTT state -> %d (%s)",static_cast<int>(cur_mqtt),mqtt_connection_message(cur_mqtt));
            if(cur_mqtt==fmo::MqttConnection::AuthenticationRejected&&has_selected&&!fmo::is_builtin_relay(selected)&&!is_priority_relay(selected)){
                mark_rejected_uid(selected.uid);
            }
            last_logged_mqtt=cur_mqtt;
        }
        if(has_selected&&!connected&&now>=next_connect){
            close_mqtt();
            show(fmo::is_builtin_relay(selected)?"正在连接内置中继":"正在认证中继");
            show_relay(selected,servers,time(nullptr));
#ifdef ESP_PLATFORM
            if(fmo::is_builtin_relay(selected))fmo_http_refresh_guest_secret();
#endif
            ESP_LOGI("fmo","MQTT connect %s:%u (auth=%s)",selected.host,static_cast<unsigned>(selected.port),fmo::is_builtin_relay(selected)?"guest-jwt":"sas4");
            const bool started=start_mqtt(identity,secret,selected,&uri,&password);
            if(!started)ESP_LOGW("fmo","MQTT start failed");
            next_connect=now+30000000;decoder_ready=false;
        }
        if(talk_requested&&connected){
            if(!encoding){if(last_uid&&now-last_rx<1000000){talk_requested=false;show("频道忙，请松开确定键");continue;}
                if(opus_encoder_init(encoder,8000,1,2048)!=0){talk_requested=false;show("语音编码初始化失败");continue;}
                // Play v0.6.11 PTT start chirp (1200 Hz, 45 ms) on demand before switching to capture.
                if(beep_cfg.enabled&&!capturing&&ensure_playback_audio()){fmo::beep_render_ptt_start(pcm,fmo::kBeepPttStartSamples);bsp_audio_write(pcm,fmo::kBeepPttStartSamples*sizeof(int16_t));}
                // Start capture only after PTT: no pre-press microphone samples are retained.
                if(audio)bsp_audio_deinit();
                audio=bsp_audio_init_capture()==ESP_OK;capturing=true;
                if(audio)audio=bsp_audio_set_format(8000,16,1)==ESP_OK;
                if(!audio){bsp_audio_deinit();capturing=false;talk_requested=false;show("麦克风初始化失败");continue;}
                opus_encoder_ctl(encoder,4010,4);opus_encoder_ctl(encoder,4024,3001);opus_encoder_ctl(encoder,4002,-1000);opus_encoder_ctl(encoder,4006,1);opus_encoder_ctl(encoder,4020,1);
                timeval utc{};gettimeofday(&utc,nullptr);
                tx_target=dm_peer_uid;
                encoding=true;ptt_preempted=false;decoder_ready=false;tx_start=now;stream_begin=static_cast<uint32_t>(uint64_t(utc.tv_sec)*1000+utc.tv_usec/1000);tx_index=1;show("正在发送 · 松开停止",nullptr,identity.callsign);
            }
            // Keep receiving routing headers during PTT so an earlier stream can
            // interrupt our transmission. Never mix its PCM with capture.
            for(unsigned drained=0;drained<kQueueCount&&xQueueReceive(queue,&raw,0)==pdTRUE;++drained){
                auto &other=packet;other={};
                if(raw.direct==(tx_target!=0)&&fmo::parse_packet(raw.data,raw.size,&other)&&(!tx_target||other.uid==tx_target)&&other.uid!=identity.uid&&fmo::route_priority_preempts(other.stream_begin,other.uid,stream_begin,identity.uid)){
                    talk_requested=false;ptt_preempted=true;last_uid=other.uid;last_stream=other.stream_begin;last_rx=now;std::strcpy(current_speaker,other.callsign);show("频道忙，发送已停止",nullptr,current_speaker);break;
                }
            }
            if(!talk_requested)continue;
            if(now-tx_start>=60000000){talk_requested=false;show("已到一分钟，发送已停止");continue;}
            if(bsp_audio_read(pcm,320*sizeof(int16_t))!=ESP_OK){talk_requested=false;ptt_preempted=true;show("麦克风读取失败");continue;}
            if(!talk_requested||stop_requested||dm_peer_uid!=tx_target||dm_hangup)continue;
            const int bytes=opus_encode(encoder,pcm,320,encoded,sizeof(scratch->encoded));if(bytes<=0){talk_requested=false;ptt_preempted=true;continue;}
            if(tx_index==1)ESP_LOGI("fmo","PTT first Opus frame=%d B stack_hwm=%u B",bytes,static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
            if(tx_index%25==1){const unsigned sec=static_cast<unsigned>((now-tx_start)/1000000);char timer_buf[24]{};std::snprintf(timer_buf,sizeof(timer_buf),"发射 %u:%02u",sec/60,sec%60);ui_apply_hero_meta(nullptr,timer_buf,nullptr);}
            const char *tx_call=compat_tx?fmo::bare_callsign(identity.callsign):identity.callsign;
            packet={};packet.vendor=0x1001;packet.uid=identity.uid;std::strcpy(packet.callsign,tx_call);packet.server_uid=selected.uid;packet.stream_begin=stream_begin;packet.timestamp=stream_begin+static_cast<uint32_t>((esp_timer_get_time()-tx_start)/1000);packet.count=1;packet.frames[0]={1,encoded,static_cast<size_t>(bytes),tx_index++};if(!tx_index)tx_index=1;
            const auto n=fmo::write_packet(outgoing,sizeof(scratch->outgoing),packet);if(!publish_fmo_voice(tx_target,outgoing,n)){talk_requested=false;ptt_preempted=true;show("发送失败，等待重连");}
            else if(tx_target)dm_last_activity=now;
#ifdef ESP_PLATFORM
            else if(link_qso&&link_qso->subscription==kDmSubscriptionReady)
                link_qso->turns.observe(identity.uid,tx_call,stream_begin,now);
#endif
        }else{
            if(encoding){encoding=false;decoder_ready=false;xQueueReset(queue);}
            if(capturing){bsp_audio_deinit();audio=capturing=false;}
            if(connected&&xQueueReceive(queue,&raw,0)==pdTRUE){
                static int64_t last_parse_warn_us=0;
                for(unsigned burst=0;burst<4&&!stop_requested&&!talk_requested;++burst){
                    if(burst>0&&xQueueReceive(queue,&raw,0)!=pdTRUE)break;
                    const int64_t rx_now=esp_timer_get_time();
                    packet={};
                    if(!fmo::parse_packet(raw.data,raw.size,&packet)){
                        if(rx_now-last_parse_warn_us>=2000000){
                            last_parse_warn_us=rx_now;
                            const uint16_t ver=raw.size>=2?(raw.data[0]|uint16_t(raw.data[1])<<8):0;
                            const uint16_t fn=raw.size>=36?(raw.data[34]|uint16_t(raw.data[35])<<8):0;
                            const uint8_t codec=raw.size>=73?raw.data[72]:0;
                            const uint32_t srv=raw.size>=45?(raw.data[41]|(uint32_t(raw.data[42])<<8)|(uint32_t(raw.data[43])<<16)|(uint32_t(raw.data[44])<<24)):0;
                            ESP_LOGW("fmo","RX parse drop: len=%u ver=%u fn=%u codec=%u srv=%lu",
                                     static_cast<unsigned>(raw.size),(unsigned)ver,(unsigned)fn,(unsigned)codec,static_cast<unsigned long>(srv));
                        }
                        continue;
                    }
                    const uint32_t direct_peer=dm_peer_uid;
                    if(raw.direct!=(direct_peer!=0)||(raw.direct&&packet.uid!=direct_peer))continue;
                    if(packet.uid!=identity.uid){
                        if(mqtt_mutelist->is_muted(packet.callsign))continue;
                        // Half duplex and deterministic route arbitration; stale later streams do not preempt during active speech.
                        if(last_uid&&packet.uid!=last_uid&&rx_now-last_rx<450000&&!fmo::route_priority_preempts(packet.stream_begin,packet.uid,last_stream,last_uid))continue;
                        if(!ensure_playback_audio()){show("音频设备不可用");break;}
                        const bool stream_changed=(last_uid!=packet.uid||last_stream!=packet.stream_begin||rx_now-last_rx>=1000000||std::strcmp(current_speaker,packet.callsign)!=0);
                        if(last_uid!=packet.uid||last_stream!=packet.stream_begin)decoder_ready=false;
                        last_uid=packet.uid;last_stream=packet.stream_begin;last_rx=rx_now;audio_active_us=rx_now;
                        if(stream_changed){
                            rx_gain.reset();
                            std::strcpy(current_speaker,packet.callsign);
                            rx_hud_snap={packet.uid,packet.server_uid,packet.smeter,packet.count?packet.frames[0].codec:uint8_t(0),{}};
                            std::strcpy(rx_hud_snap.callsign,packet.callsign);
                            rx_stream_start=rx_now;
                            rx_timer_sec=0;
                            const auto *pm_dbg=peer_meta?peer_meta->find(packet.callsign):nullptr;
                            ESP_LOGI("fmo","RX start: uid=%lu srv=%lu(sel=%lu) codec=%u fn=%u meta=%s(n=%u,lat=%d,freq=%d,qth=%d,grid=%d)",
                                     static_cast<unsigned long>(packet.uid),static_cast<unsigned long>(packet.server_uid),
                                     static_cast<unsigned long>(selected.uid),
                                     packet.count?(unsigned)packet.frames[0].codec:0u,static_cast<unsigned>(packet.count),
                                     pm_dbg?"hit":"miss",peer_meta?peer_meta->count:0u,
                                     (pm_dbg&&pm_dbg->latitude[0])?1:0,(pm_dbg&&pm_dbg->frequency[0])?1:0,
                                     (pm_dbg&&pm_dbg->qth[0])?1:0,broadcast.grid[0]?1:0);
                            render_rx_hud(rx_hud_snap,0,true);
                            rx_ui_active=true;
                        }else{
                            const uint32_t sec=rx_now>=rx_stream_start?static_cast<uint32_t>((rx_now-rx_stream_start)/1000000):0u;
                            if(sec!=rx_timer_sec){
                                rx_timer_sec=sec;
                                render_rx_hud(rx_hud_snap,sec,false);
                            }
                        }
                        bool played=false;
                        for(size_t i=0;i<packet.count&&!stop_requested&&!talk_requested;++i){const auto &f=packet.frames[i];int samples=-1;
                            if(f.codec==1){if(!decoder_ready){decoder_ready=opus_decoder_init(decoder,8000,1)==0;}if(decoder_ready)samples=opus_decode(decoder,f.data,f.size,pcm,640,0);}
                            else {samples=decode_radpcm(f,pcm);decoder_ready=false;}
                            if(samples>0&&samples<=640){
                                if(rx_loudness)rx_gain.process(pcm,samples);
                                if(bsp_audio_write(pcm,samples*sizeof(int16_t))==ESP_OK)played=true;
                            }
                        }
                        if(played&&raw.direct){dm_last_activity=rx_now;dm_peer_heard=true;}
#ifdef ESP_PLATFORM
                        if(played&&!raw.direct&&link_qso&&link_qso->subscription==kDmSubscriptionReady)
                            link_qso->turns.observe(packet.uid,packet.callsign,packet.stream_begin,rx_now);
                        if(played&&!raw.direct&&roll_enabled){
                            const auto *meta=peer_meta?peer_meta->find(packet.callsign):nullptr;
                            fmo_http_roll_heard(packet.uid,packet.stream_begin,time(nullptr),packet.callsign,
                                                meta?meta->frequency:"",meta?meta->rig:"",meta?meta->antenna:"");
                        }
#endif
                        if(played&&!raw.direct&&stations&&stations->heard(packet.uid,packet.server_uid,packet.callsign,rx_now)&&page==fmo::Page::ActiveStations){
                            nav.active_index=0;
                            active_stations_view(stations.get(),0);
                        }
                        const uint32_t book_relay_uid=fmo::is_builtin_relay(selected)?fmo::kBuiltinRelayBookUid:selected.uid;
                        if(played&&!raw.direct&&book_writable&&book->heard(packet.uid,packet.callsign,book_relay_uid,packet.stream_begin,time(nullptr))){
                            book_dirty=true;
                            const uint32_t sec=rx_now>=rx_stream_start?static_cast<uint32_t>((rx_now-rx_stream_start)/1000000):0u;
                            render_rx_hud(rx_hud_snap,sec,false);
                        }
                    }
                }
            }else{
                if(audio&&!capturing&&now-audio_active_us>=3500000){
                    ESP_LOGI("fmo","Channel idle 3.5s; powering down codec/PA");
                    bsp_audio_deinit();audio=false;decoder_ready=false;
                }
                ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(fmo_screen_is_on()?100:(aprs>=0?250:500)));
            }
            if((fmo_screen_is_on()||rx_ui_active)&&now-last_ui>=1000000&&now-last_rx>=1000000){
                rx_ui_active=false;
                refresh_idle_main_ui();
                last_ui=now;
            }
        }
    }
    cleanup();running=false;vTaskSuspend(nullptr);
}
lv_obj_t *label(int y,const lv_font_t *font){auto *l=fmo_pixel_label(screen,"",font,0xdddddd);lv_obj_set_pos(l,12,y);lv_obj_set_width(l,216);lv_obj_set_style_text_align(l,LV_TEXT_ALIGN_CENTER,0);lv_label_set_long_mode(l,LV_LABEL_LONG_DOT);return l;}
void start(){
    fmo::set_sentinel_session_armed(false);
    fmo_sentinel_stop_sync();
    discovery_unknown_issuer=0;
    discovery_rejection=fmo::StationRejection::NotStation;
    observed_fmo_count=0;
    stop_requested=false;talk_requested=false;ptt_released=false;dm_subscription=0;dm_entitled_until=0;dm_initiated=false;connected=false;switch_requested=false;page=fmo::Page::Main;menu_requested=false;back_requested=false;favorite_requested=false;main_needs_refresh=false;next_requested=previous_requested=0;current_speaker[0]=0;
    volume_percent=fmo_get_volume();volume_saved=true;
#ifdef ESP_PLATFORM
    const bool display_flip=fmo::display_flip_enabled();
#endif
    stamp_image_buf=new(std::nothrow) uint8_t[fmo::kStampImageBytes]();
    stamp_dsc={};
    if(stamp_image_buf){
        stamp_dsc.header.magic=LV_IMAGE_HEADER_MAGIC;
        stamp_dsc.header.cf=LV_COLOR_FORMAT_I4;
        stamp_dsc.header.w=fmo::kStampWidth;
        stamp_dsc.header.h=fmo::kStampHeight;
        stamp_dsc.header.stride=fmo::kStampWidth/2;
        stamp_dsc.data_size=fmo::kStampImageBytes;
        stamp_dsc.data=stamp_image_buf;
    }
    bsp_lvgl_lock(-1);
    screen=lv_obj_create(nullptr);lv_obj_set_style_bg_color(screen,lv_color_hex(0x0b0f13),0);lv_obj_remove_flag(screen,LV_OBJ_FLAG_SCROLLABLE);
    auto make_box=[](lv_obj_t *parent,int x,int y,int w,int h,int r,uint32_t bg,int bw,uint32_t bc){
        auto *o=lv_obj_create(parent);lv_obj_set_pos(o,x,y);lv_obj_set_size(o,w,h);
        lv_obj_set_style_radius(o,r,0);lv_obj_set_style_bg_color(o,lv_color_hex(bg),0);lv_obj_set_style_bg_opa(o,LV_OPA_COVER,0);
        lv_obj_set_style_border_width(o,bw,0);lv_obj_set_style_border_color(o,lv_color_hex(bc),0);
        lv_obj_set_style_pad_all(o,0,0);lv_obj_remove_flag(o,LV_OBJ_FLAG_SCROLLABLE);return o;
    };
    auto *brand=fmo_pixel_label(screen,"FMO",fmo_font_16(),0xff7a1a);lv_obj_set_pos(brand,12,6);
    auto *subbrand=fmo_pixel_label(screen,"PASSPORT",fmo_font_16(),0x7b8896);lv_obj_set_pos(subbrand,48,6);
    top_clock=fmo_pixel_label(screen,"--:--",fmo_font_16(),0xa8b5c2);lv_obj_set_pos(top_clock,132,6);lv_obj_set_width(top_clock,96);lv_obj_set_style_text_align(top_clock,LV_TEXT_ALIGN_RIGHT,0);
    hero_card=make_box(screen,12,30,216,132,12,0x1b232c,1,0x2e3b47);
    hero_dot=make_box(screen,22,42,8,8,4,0xffb37a,0,0);
    hero_rule=make_box(screen,24,126,192,1,0,0x33414f,0,0);
    hero_foot_l=fmo_pixel_label(screen,"准备中",fmo_font_16(),0xb7c4d0);lv_obj_set_pos(hero_foot_l,24,134);lv_obj_set_width(hero_foot_l,112);lv_label_set_long_mode(hero_foot_l,LV_LABEL_LONG_DOT);
    hero_foot_r=fmo_pixel_label(screen,"音量 80%",fmo_font_16(),0xb7c4d0);lv_obj_set_pos(hero_foot_r,136,134);lv_obj_set_width(hero_foot_r,80);lv_obj_set_style_text_align(hero_foot_r,LV_TEXT_ALIGN_RIGHT,0);
    sub_header=make_box(screen,12,30,216,32,8,0x182029,1,0x26313c);
    make_box(sub_header,0,4,4,24,2,0xff7a1a,0,0);
    sub_title=fmo_pixel_label(sub_header,"FMO",fmo_font_16(),0xe7ecf1);lv_obj_set_pos(sub_title,12,6);lv_obj_set_width(sub_title,196);lv_label_set_long_mode(sub_title,LV_LABEL_LONG_DOT);
    lv_obj_add_flag(sub_header,LV_OBJ_FLAG_HIDDEN);
    panel_card=make_box(screen,12,170,216,94,10,0x141a21,1,0x24303c);
    panel_rule=make_box(screen,24,224,192,1,0,0x222d38,0,0);
    panel_meta=fmo_pixel_label(screen,"APRS 连接中",fmo_font_16(),0x8b98a5);lv_obj_set_pos(panel_meta,20,232);lv_obj_set_width(panel_meta,200);lv_obj_set_style_text_align(panel_meta,LV_TEXT_ALIGN_CENTER,0);lv_label_set_long_mode(panel_meta,LV_LABEL_LONG_DOT);
    stamp_image=lv_image_create(screen);lv_obj_set_pos(stamp_image,(240-fmo::kStampWidth)/2,74);lv_obj_add_flag(stamp_image,LV_OBJ_FLAG_HIDDEN);
    relay_label=label(36,fmo_font_16());call_label=label(84,fmo_font_20());state_label=label(174,fmo_font_16());state_sub_label=label(198,fmo_font_16());hint_label=label(272,fmo_font_16());
    lv_obj_set_height(relay_label,40);lv_obj_set_height(call_label,36);lv_obj_set_height(state_label,22);lv_obj_set_height(state_sub_label,22);lv_obj_set_height(hint_label,44);
    lv_obj_set_style_text_color(hint_label,lv_color_hex(0x7b8896),0);
    lv_label_set_text(hint_label,"上键选台 · 下键菜单\n长按确定讲话 · 调音量");
    ui_apply_mode(fmo::Page::Main);
#ifdef ESP_PLATFORM
    original_rotation=lv_display_get_rotation(lv_obj_get_display(screen));
    apply_fmo_rotation(display_flip);
#endif
    lv_screen_load(screen);bsp_lvgl_unlock();
    if(!audio_workspace::acquire(audio_workspace::Owner::Plugin)){show("音频资源正在使用");return;}
    constexpr size_t kRxStorageBytes=kQueueCount*sizeof(Raw)+fmo::kPacketMax;
    rx_storage=new(std::nothrow) uint8_t[kRxStorageBytes]();
    if(!rx_storage){audio_workspace::release(audio_workspace::Owner::Plugin);show("FMO音频内存不足");return;}
    queue=xQueueCreateStatic(kQueueCount,sizeof(Raw),rx_storage,&queue_buffer);assembly=rx_storage+kQueueCount*sizeof(Raw);
    if(!queue){assembly=nullptr;delete[] rx_storage;rx_storage=nullptr;audio_workspace::release(audio_workspace::Owner::Plugin);show("FMO音频队列启动失败");return;}
    running=true;worker=xTaskCreateStatic(run,"fmo",kStackBytes,nullptr,5,reinterpret_cast<StackType_t *>(audio_workspace::storage),&task_buffer);
    if(!worker){running=false;vQueueDelete(queue);queue=nullptr;assembly=nullptr;delete[] rx_storage;rx_storage=nullptr;audio_workspace::release(audio_workspace::Owner::Plugin);show("FMO任务启动失败");}
}
bool prepare_stop(){stop_requested=true;talk_requested=false;if(worker)xTaskNotifyGive(worker);return !running.load();}
void stop(){
    if(!prepare_stop())return;
    if(worker){vTaskDelete(worker);worker=nullptr;}if(queue){vQueueDelete(queue);queue=nullptr;}assembly=nullptr;
    if(rx_storage){sodium_memzero(rx_storage,kQueueCount*sizeof(Raw)+fmo::kPacketMax);delete[] rx_storage;rx_storage=nullptr;}
    if(audio_workspace::owner.load()==audio_workspace::Owner::Plugin){sodium_memzero(audio_workspace::storage,audio_workspace::kBytes);audio_workspace::release(audio_workspace::Owner::Plugin);}
    bsp_lvgl_lock(-1);
#ifdef ESP_PLATFORM
    if(flipped_display)apply_fmo_rotation(false);
#endif
    qr_widget_hide();
    release_cloud_stamp_widget();
    if(stamp_image_buf)lv_image_cache_drop(&stamp_dsc);
    if(screen)lv_obj_delete(screen);
    screen=state_label=state_sub_label=relay_label=call_label=hint_label=stamp_image=nullptr;
    top_clock=hero_card=hero_dot=hero_rule=hero_foot_l=hero_foot_r=nullptr;
    sub_header=sub_title=panel_card=panel_rule=panel_meta=nullptr;
    bsp_lvgl_unlock();
    delete[] stamp_image_buf;stamp_image_buf=nullptr;stamp_dsc={};
}
void handle_key(uint8_t button,app_btn_event_t e,uint16_t){
    if(button==BSP_BTN_UP&&e==BTN_EVT_LONG){if(page==fmo::Page::Main)adjust_volume(5);else if(page==fmo::Page::Servers||page==fmo::Page::Favorites)favorite_requested=true;return;}
    if(button==BSP_BTN_DOWN&&e==BTN_EVT_LONG){
        talk_requested=false;
        if(page==fmo::Page::Main&&dm_peer_uid)dm_hangup=true;
        else if(page==fmo::Page::Main)adjust_volume(-5);else back_requested=true;
        return;
    }
    if((button==BSP_BTN_UP||button==BSP_BTN_DOWN)&&e==BTN_EVT_CLICK){
        if(page==fmo::Page::Volume){adjust_volume(button==BSP_BTN_UP?5:-5);return;}
        talk_requested=false;
        if(page==fmo::Page::Main){
            if(button==BSP_BTN_DOWN){page=fmo::Page::Menu;menu_requested=true;return;}
            page=fmo::Page::Servers;++next_requested;return;
        }
        if(button==BSP_BTN_UP)++previous_requested;else ++next_requested;
        return;
    }
    if(button==BSP_BTN_OK){
        if(e==BTN_EVT_LONG){if(page!=fmo::Page::Main)return;if(connected){ptt_released=false;talk_requested=true;}else show("请先连接中继");}
        else if(e==BTN_EVT_RELEASE||e==BTN_EVT_LONG_UP){
            if(talk_requested)ptt_released=true;
            talk_requested=false;
        }
        else if(e==BTN_EVT_CLICK)switch_requested=true;
    }
}
void key(uint8_t button,app_btn_event_t e,uint16_t mv){
    handle_key(button,e,mv);
    // Wake after publishing the request. Offline/setup pages can block between
    // keys instead of polling, and stop requests use the same wake path.
    if(worker)xTaskNotifyGive(worker);
}
}
#ifdef ESP_PLATFORM
bool fmo_app_get_mutes(char (&calls)[32][13],unsigned *count,bool *known,unsigned *relay_session){
    std::lock_guard<std::mutex> lock(mute_mqtt_lifetime);
    if(!connected||!mqtt_mutelist)return false;
    const auto snapshot=mqtt_mutelist->snapshot();
    *count=snapshot.count;
    *known=snapshot.known;
    *relay_session=mute_relay_session;
    for(unsigned i=0;i<snapshot.count;++i)std::strcpy(calls[i],snapshot.calls[i].data());
    return true;
}

FmoMuteResult fmo_app_change_mute(const char *call,bool add,unsigned relay_session){
    std::lock_guard<std::mutex> lock(mute_mqtt_lifetime);
    if(!connected||!mqtt||!mqtt_mutelist)return FmoMuteResult::Offline;
    if(relay_session!=mute_relay_session)return FmoMuteResult::RelayChanged;
    const auto snapshot=mqtt_mutelist->snapshot();
    if(!snapshot.known)return FmoMuteResult::NoSnapshot;
    unsigned idx=0;
    while(idx<snapshot.count&&std::strcmp(snapshot.calls[idx].data(),call))++idx;
    if(add==(idx<snapshot.count))return FmoMuteResult::Unchanged;
    if(add&&snapshot.count==fmo::MuteList::capacity)return FmoMuteResult::Full;
    char csv[fmo::kMuteCsvMax+1]{};
    size_t length=0;
    for(unsigned i=0;i<snapshot.count;++i){
        if(i==idx)continue;
        if(length)csv[length++]=',';
        const auto &entry=snapshot.calls[i];
        const size_t size=std::strlen(entry.data());
        std::memcpy(csv+length,entry.data(),size);
        length+=size;
    }
    if(add){
        if(length)csv[length++]=',';
        const size_t size=std::strlen(call);
        std::memcpy(csv+length,call,size);
        length+=size;
    }
    if(!mqtt_mutelist->reserve_write(snapshot.revision,esp_timer_get_time()))return FmoMuteResult::Pending;
    if(esp_mqtt_client_enqueue(mqtt,fmo::kMuteTopic,csv,length,1,0,false)>=0)return FmoMuteResult::Submitted;
    mqtt_mutelist->cancel_write();
    return FmoMuteResult::Failed;
}
#endif
#ifdef ESP_PLATFORM
namespace {
constexpr const char *kFmoIconRows[PASSPORT_PLUGIN_ICON_ROWS] = {
    ".................",
    "...........#.....",
    "...........#.....",
    "...........#.....",
    "...........#.....",
    "....#########....",
    "....#.......#....",
    "....#.......#....",
    "....#.#####.#....",
    "....#.......#....",
    "....#.#####.#....",
    "....#.......#....",
    "....#...#...#....",
    "....#...#...#....",
    "....#.......#....",
    "....#########....",
    ".................",
};

const passport_plugin_t kFmoPlugin = {
    .id = "fmo",
    .name = "FMO",
    .en_name = "FMO",
    .desc = "通联 · 守听",
    .tag = "Wi-Fi",
    .theme_color = 0xFF7A1A,
    .icon_rows = kFmoIconRows,
    .caps = PASSPORT_PLUGIN_CAP_HEAVY_HEAP | PASSPORT_PLUGIN_CAP_BALANCED_WIFI | PASSPORT_PLUGIN_CAP_OWNS_LONG_OK,
    .heap_largest = 16 * 1024,
    .heap_free = 64 * 1024,
    .mcp_alias = "fmo",
    .web_path = "/fmo",
    .web_title = "FMO 互通通联配置",
    .web_subtitle = "证书 · 中继 · 印章 · 尾音",
    .init = nullptr,
    .start = start,
    .stop = stop,
    .on_key = key,
    .prepare_stop = prepare_stop,
    .on_back = nullptr,
    .register_http = fmo_http_register,
    .http_busy = fmo_http_busy,
    .on_system_state = fmo_sentinel_on_system_state,
};
} // namespace

extern "C" int passport_fmo_plugin_register(int base_app_id) {
    return passport_plugin_register(&kFmoPlugin, base_app_id);
}
#else
const passport_app_t g_fmo_app={.id=APP_ID_FMO,.name="FMO",.en_name="FMO",.desc="通联 · 守听",.tag="Wi-Fi",.theme_color=0xff9b40,.init=nullptr,.start=start,.stop=stop,.on_key=key,.prepare_stop=prepare_stop};
#endif
