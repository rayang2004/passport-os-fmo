#include "fmo_cloud_backup.h"
#include "fmo_cloud_book.h"
#include "fmo_aprs.h"
#include "fmo_http.h"
#include "fmo_host_bridge.h"
#include "fmo_revocation.h"
#include "fmo_store.h"
#include "wifi_manager.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cJSON.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <new>
#include <string>

namespace {
constexpr auto kOrigin="https://fmo.simy.live/stamp/";
constexpr uint32_t kChangedCheckSeconds=300,kUnchangedCheckSeconds=7200,kHeapRetrySeconds=60;
constexpr size_t kReadLimit=32768;
std::atomic<bool> window{false},running{false},changed{false};
std::atomic<uint32_t> next_check{20};

uint32_t uptime(){return static_cast<uint32_t>(esp_timer_get_time()/1000000);}
bool allowed(){
    return window&&WifiManager::GetInstance().HasStationIp()&&!fmo_http_busy();
}
bool enough_heap(){
    return heap_caps_get_free_size(MALLOC_CAP_8BIT)>=48000&&
           heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)>=21504;
}

struct Http {
    esp_http_client_handle_t client=nullptr;
    const int64_t deadline=esp_timer_get_time()+12000000;
    explicit Http(const std::string &url,esp_http_client_method_t method){
        esp_http_client_config_t config{};
        config.url=url.c_str();config.method=method;config.crt_bundle_attach=esp_crt_bundle_attach;
        config.disable_auto_redirect=true;config.timeout_ms=2500;
        config.buffer_size=512;config.buffer_size_tx=512;
        client=esp_http_client_init(&config);
    }
    ~Http(){if(client)esp_http_client_cleanup(client);}
    bool may_continue() const{return allowed()&&esp_timer_get_time()<deadline;}
};

enum class ReadResult { Failed, Missing, Ready };
ReadResult read_cloud(const std::string &query,fmo::CloudBook &book,bool allow_missing){
    Http http(std::string(kOrigin)+"restore"+query,HTTP_METHOD_GET);
    if(!http.client||!http.may_continue()||esp_http_client_open(http.client,0)!=ESP_OK||
       esp_http_client_fetch_headers(http.client)<0)return ReadResult::Failed;
    const int status=esp_http_client_get_status_code(http.client);
    if(status!=200&&(!allow_missing||status!=404))return ReadResult::Failed;
    char chunk[512],line[128];
    size_t used=0,total=0;
    while(http.may_continue()){
        const int n=esp_http_client_read(http.client,chunk,sizeof(chunk));
        if(n<0)return ReadResult::Failed;
        if(n==0){
            if(!esp_http_client_is_complete_data_received(http.client))return ReadResult::Failed;
            if(status==404){
                std::unique_ptr<cJSON,decltype(&cJSON_Delete)> reply(cJSON_ParseWithLength(line,used),cJSON_Delete);
                const auto *reason=cJSON_GetObjectItemCaseSensitive(reply.get(),"error");
                return cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(reply.get(),"ok"))&&cJSON_IsString(reason)&&
                       !std::strcmp(reason->valuestring,"没有备份或无权读取")?ReadResult::Missing:ReadResult::Failed;
            }
            return (!used||book.read_line({line,used}))&&book.complete()?ReadResult::Ready:ReadResult::Failed;
        }
        if((total+=n)>kReadLimit)return ReadResult::Failed;
        for(int i=0;i<n;++i){
            if(status==200&&chunk[i]=='\n'){
                if(!book.read_line({line,used}))return ReadResult::Failed;
                used=0;
            }else{
                if(used==sizeof(line))return ReadResult::Failed;
                line[used++]=chunk[i];
            }
        }
    }
    return ReadResult::Failed;
}

bool upload_cloud(const std::string &query,const fmo::CloudBook &book){
    size_t size=0;
    auto count=[](void *data,std::string_view chunk){*static_cast<size_t *>(data)+=chunk.size();return true;};
    if(!book.write_json(count,&size)||size>kReadLimit)return false;
    Http http(std::string(kOrigin)+"backup"+query,HTTP_METHOD_POST);
    if(!http.client||!http.may_continue()||!fmo::cloud_backup_enabled()||
       esp_http_client_set_header(http.client,"Content-Type","application/json")!=ESP_OK||
       esp_http_client_open(http.client,size)!=ESP_OK)return false;
    auto send=[](void *data,std::string_view chunk){
        auto &transport=*static_cast<Http *>(data);
        while(!chunk.empty()&&transport.may_continue()){
            const int n=esp_http_client_write(transport.client,chunk.data(),chunk.size());
            if(n<=0)return false;
            chunk.remove_prefix(n);
        }
        return chunk.empty();
    };
    if(!book.write_json(send,&http)||esp_http_client_fetch_headers(http.client)<0)return false;
    const int status=esp_http_client_get_status_code(http.client);
    return status>=200&&status<300;
}

uint32_t sync(){
    if(!allowed()||!enough_heap())return kHeapRetrySeconds;
    auto local=std::unique_ptr<fmo::ContactBook>(new(std::nothrow) fmo::ContactBook);
    auto styles=std::unique_ptr<fmo::PeerStamps>(new(std::nothrow) fmo::PeerStamps);
    auto cloud=std::unique_ptr<fmo::CloudBook>(new(std::nothrow) fmo::CloudBook);
    if(!local||!styles||!cloud)return kHeapRetrySeconds;
    if(fmo::load_contact_book(local.get())==fmo::BookLoad::Unavailable||
       fmo::load_peer_stamps(styles.get())==fmo::StampLoad::Unavailable)return kChangedCheckSeconds;
    if(!local->count&&!styles->count)return kChangedCheckSeconds;
    std::string pk;
    fmo::Credential identity;
    if(!fmo_clock_valid()||!fmo::public_identity(&pk,&identity,nullptr)||
       fmo::revocation_state(identity,time(nullptr))==fmo::RevocationState::Revoked)return kChangedCheckSeconds;
    const std::string_view call(fmo::bare_callsign(identity.callsign));
    if(call.size()<3||call.size()>8||call.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789")!=call.npos||
       pk.size()!=43||pk.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-")!=pk.npos)
        return kChangedCheckSeconds;
    const std::string query="?call="+std::string(call)+"&pk="+pk;
    const auto result=read_cloud(query,*cloud,true);
    if(result==ReadResult::Failed)return kChangedCheckSeconds;
    if(cloud->covers(*local,*styles))return kUnchangedCheckSeconds;
    if(!cloud->merge(*local,*styles))return kChangedCheckSeconds;
    local.reset();styles.reset();
    if(!upload_cloud(query,*cloud))return kChangedCheckSeconds;
    auto saved=std::unique_ptr<fmo::CloudBook>(new(std::nothrow) fmo::CloudBook);
    if(!saved||read_cloud(query,*saved,false)!=ReadResult::Ready||!saved->covers(*cloud))return kChangedCheckSeconds;
    ESP_LOGI("fmo_cloud","Book backup verified");
    return kUnchangedCheckSeconds;
}
void backup_task(void *){
    next_check=uptime()+sync();
    running=false;
    vTaskDelete(nullptr);
}
}
void fmo_cloud_backup_poll(bool idle){
    window=idle;
    if(!idle||running)return;
    const uint32_t now=uptime();
    if(changed.exchange(false))next_check=std::min(next_check.load(),now+kChangedCheckSeconds);
    if(now<next_check)return;
    if(!fmo::cloud_backup_enabled()||!allowed()||!enough_heap()){
        next_check=uptime()+kHeapRetrySeconds;
        return;
    }
    running=true;
    if(xTaskCreate(backup_task,"fmo_cloud",6144,nullptr,2,nullptr)!=pdPASS){
        next_check=uptime()+kHeapRetrySeconds;
        running=false;
    }
}
void fmo_cloud_backup_changed(){changed=true;}
