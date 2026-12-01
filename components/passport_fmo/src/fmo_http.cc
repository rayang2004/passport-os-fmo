#include "fmo_http.h"
#include "fmo_store.h"
#include "fmo_wire.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "wifi_manager.h"
#include <cJSON.h>
#include <atomic>
#include <algorithm>
#include <memory>
#include <string>
#include <vector>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#ifdef ESP_PLATFORM
#include <unistd.h>
#endif
#include "fmo_book.h"
#ifdef ESP_PLATFORM
#include "fmo_book_flash.h"
#endif
#include "fmo_stamp.h"
#include "fmo_beep.h"
#include "fmo_aprs.h"
#include "fmo_revocation.h"
#include "fmo_crl_store.h"
#include "fmo_refresh_schedule.h"
#include "fmo_operation.h"
#include "fmo_sync_schedule.h"
#include "fmo_roll.h"
#include "fmo_cloud.h"
#ifdef ESP_PLATFORM
#include "fmo_cloud_flash.h"
#include "fmo_keyed_flash.h"
#endif
#include "fmo_gallery.h"
#include "esp_heap_caps.h"
#include <new>
#include <mutex>
#include "fmo_host_bridge.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_random.h"
#include <sys/time.h>
#endif
extern const char fmo_root_start[] asm("_binary_passport_root_json_start");
namespace {
std::atomic<bool> busy{false};
std::atomic<unsigned> maintenance_active{0};
#ifdef ESP_PLATFORM
fmo::OperationGate operation;
struct Operation {
    bool owned=false,ready=true;
    explicit Operation(bool heavy=true){
        if(!heavy)return;
        owned=operation.request();
        if(!owned){ready=false;return;}
        const auto deadline=esp_timer_get_time()+3000000;
        while(!operation.ready()&&esp_timer_get_time()<deadline)
            vTaskDelay(pdMS_TO_TICKS(20));
        ready=operation.ready();
        if(!ready){operation.cancel();if(!operation.active())operation.parked(false);owned=false;}
    }
    ~Operation(){operation.changed();if(owned){operation.cancel();if(!operation.active())operation.parked(false);}}
};
#endif
struct Busy {
    bool acquired;
    Busy():acquired(!busy.exchange(true)){}
    ~Busy(){if(acquired)busy=false;}
};
using Json=std::unique_ptr<cJSON,decltype(&cJSON_Delete)>;
esp_err_t send(httpd_req_t *r,cJSON *o,int status=200){char *text=cJSON_PrintUnformatted(o);httpd_resp_set_type(r,"application/json");httpd_resp_set_hdr(r,"Cache-Control","no-store");if(status!=200)httpd_resp_set_status(r,"400 Bad Request");auto e=httpd_resp_sendstr(r,text?text:"{\"error\":\"oom\"}");cJSON_free(text);return e;}
esp_err_t fail(httpd_req_t *r,const char *text,const char *code=nullptr){Json j(cJSON_CreateObject(),cJSON_Delete);cJSON_AddStringToObject(j.get(),"error",text);if(code)cJSON_AddStringToObject(j.get(),"code",code);return send(r,j.get(),400);}
esp_err_t ca_fail(httpd_req_t *r,const char *text,const char *code=nullptr){
    // ESP-IDF otherwise purges unread request data after a successful handler
    // return. An aborted/slow photo must not extend our upstream deadline.
    httpd_resp_set_hdr(r,"Connection","close");
    const auto result=fail(r,text,code);
    return result==ESP_OK?ESP_FAIL:result;
}
const char *field(const cJSON *j,const char *key){const auto *s=cJSON_GetObjectItemCaseSensitive(j,key);return cJSON_IsString(s)?s->valuestring:nullptr;}
const char *ensure_ca_clock(){
    if(fmo_clock_valid())return nullptr;
    const bool owned=!fmo_clock_running();
    if(owned)fmo_clock_start();
    struct Release {bool owned;~Release(){if(owned)fmo_clock_stop();}} release{owned};
    const int64_t deadline=esp_timer_get_time()+10000000;
    for(;;){
        if(!WifiManager::GetInstance().HasStationIp())return "校时期间网络断开，请重新连接Wi-Fi";
        if(fmo_clock_valid())return nullptr;
        if(esp_timer_get_time()>=deadline)return "设备时间尚未校准，请重连Wi-Fi让手机校时，或检查网络NTP服务后重试";
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
[[maybe_unused]]
const char *download_crl(const char *url,uint8_t *data,size_t capacity,size_t *used){
    *used=0;
    const int64_t deadline=esp_timer_get_time()+20000000;
    esp_http_client_config_t config{};config.url=url;config.method=HTTP_METHOD_GET;
    config.crt_bundle_attach=esp_crt_bundle_attach;config.disable_auto_redirect=true;
    config.timeout_ms=5000;config.buffer_size=512;config.buffer_size_tx=512;
    auto client=esp_http_client_init(&config);if(!client)return "下载连接内存不足";
    struct Close {esp_http_client_handle_t c;~Close(){esp_http_client_cleanup(c);}} close{client};
    if(esp_http_client_open(client,0)!=ESP_OK)return "无法连接吊销服务";
    if(esp_timer_get_time()>=deadline)return "吊销查询超时";
    const auto length=esp_http_client_fetch_headers(client);
    if(length<0||esp_http_client_get_status_code(client)!=200)return "吊销服务暂不可用";
    if(length>32768)return "吊销列表超过32KB上限";
    while(*used<capacity){
        if(!WifiManager::GetInstance().HasStationIp())return "吊销查询期间网络断开";
        if(esp_timer_get_time()>=deadline)return "吊销查询超时";
        const int n=esp_http_client_read(client,reinterpret_cast<char *>(data+*used),std::min<size_t>(512,capacity-*used));
        if(n<0)return "吊销列表读取失败";
        if(!n)return esp_http_client_is_complete_data_received(client)?nullptr:"吊销列表接收不完整";
        *used+=n;
        if(*used>32768)return "吊销列表超过32KB上限";
    }
    return "吊销列表超过32KB上限";
}
#ifdef ESP_PLATFORM
using MallocBuf=std::unique_ptr<uint8_t,decltype(&std::free)>;
const char *download_crl_alloc(const char *url,MallocBuf *out,size_t *used){
    *used=0;out->reset();
    const int64_t deadline=esp_timer_get_time()+20000000;
    esp_http_client_config_t config{};config.url=url;config.method=HTTP_METHOD_GET;
    config.crt_bundle_attach=esp_crt_bundle_attach;config.disable_auto_redirect=true;
    config.timeout_ms=8000;config.buffer_size=512;config.buffer_size_tx=512;
    auto client=esp_http_client_init(&config);if(!client)return "下载连接内存不足";
    MallocBuf buf(nullptr,&std::free);
    constexpr const char *kTmpPath="/storage/fmo-crl-dl.tmp";
    struct TmpGuard {
        bool mounted=false,created=false;
        ~TmpGuard(){if(created)unlink(kTmpPath);if(mounted)fmo_storage_release();}
    } tmp;
    bool staged=false;
    {
        struct Close {esp_http_client_handle_t c;~Close(){esp_http_client_cleanup(c);}} close{client};
        const esp_err_t open_err=esp_http_client_open(client,0);
        if(open_err!=ESP_OK){
            ESP_LOGW("fmo_http","CRL open fail (%s): err=0x%x free=%u largest=%u",url,(unsigned)open_err,(unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),(unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
            return "无法连接吊销服务";
        }
        if(esp_timer_get_time()>=deadline)return "吊销查询超时";
        const auto length=esp_http_client_fetch_headers(client);
        const int status=esp_http_client_get_status_code(client);
        if(length<0||status!=200){
            ESP_LOGW("fmo_http","CRL header fail (%s): status=%d len=%lld free=%u largest=%u",url,status,(long long)length,(unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),(unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
            return "吊销服务暂不可用";
        }
        if(length>32768)return "吊销列表超过32KB上限";
        if(length>0&&length<=4096){
            buf.reset(static_cast<uint8_t *>(std::malloc(static_cast<size_t>(length))));
            if(!buf)return "吊销查询内存不足";
            const size_t cap=static_cast<size_t>(length);
            while(*used<cap){
                if(!WifiManager::GetInstance().HasStationIp())return "吊销查询期间网络断开";
                if(esp_timer_get_time()>=deadline)return "吊销查询超时";
                const int n=esp_http_client_read(client,reinterpret_cast<char *>(buf.get()+*used),std::min<size_t>(512,cap-*used));
                if(n<0)return "吊销列表读取失败";
                if(!n)break;
                *used+=static_cast<size_t>(n);
            }
            if(*used==cap&&!esp_http_client_is_complete_data_received(client)){
                char extra=0;
                const int n=esp_http_client_read(client,&extra,1);
                if(n<0)return "吊销列表读取失败";
                if(n>0)return "吊销列表超过32KB上限";
            }
            if(!esp_http_client_is_complete_data_received(client))return "吊销列表接收不完整";
        }else{
            // Stream larger/chunked CRL payloads to flash while TLS holds its 16KB RX record,
            // then load exact payload into RAM after TLS closes.
            if(fmo_storage_acquire(true)!=ESP_OK)return "吊销查询存储暂不可用";
            tmp.mounted=true;
            FILE *fp=std::fopen(kTmpPath,"wb");
            if(!fp)return "吊销查询临时文件打开失败";
            tmp.created=true;
            char chunk[512];
            const size_t limit=length>0?static_cast<size_t>(length):32769u;
            bool write_ok=true;
            while(*used<limit){
                if(!WifiManager::GetInstance().HasStationIp()){std::fclose(fp);return "吊销查询期间网络断开";}
                if(esp_timer_get_time()>=deadline){std::fclose(fp);return "吊销查询超时";}
                const int n=esp_http_client_read(client,chunk,std::min<size_t>(sizeof(chunk),limit-*used));
                if(n<0){std::fclose(fp);return "吊销列表读取失败";}
                if(!n)break;
                if(*used+static_cast<size_t>(n)>32768){std::fclose(fp);return "吊销列表超过32KB上限";}
                if(std::fwrite(chunk,1,static_cast<size_t>(n),fp)!=static_cast<size_t>(n)){write_ok=false;break;}
                *used+=static_cast<size_t>(n);
            }
            if(std::fclose(fp)!=0||!write_ok)return "吊销列表暂存失败";
            if(length>0&&*used==static_cast<size_t>(length)&&!esp_http_client_is_complete_data_received(client)){
                char extra=0;
                const int n=esp_http_client_read(client,&extra,1);
                if(n<0)return "吊销列表读取失败";
                if(n>0)return "吊销列表超过32KB上限";
            }
            if(!esp_http_client_is_complete_data_received(client))return "吊销列表接收不完整";
            staged=true;
        }
    }
    // TLS is now closed; allocate exact payload buffer with full contiguous SRAM available.
    if(staged){
        buf.reset(static_cast<uint8_t *>(std::malloc(*used?*used:1u)));
        if(!buf){
            ESP_LOGW("fmo_http","CRL post-TLS alloc(%u) fail: free=%u largest=%u",(unsigned)*used,(unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),(unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
            return "吊销查询内存不足";
        }
        if(*used){
            FILE *fp=std::fopen(kTmpPath,"rb");
            if(!fp)return "吊销列表暂存读取失败";
            size_t got=0;
            while(got<*used){
                const size_t n=std::fread(buf.get()+got,1,std::min<size_t>(512,*used-got),fp);
                if(!n)break;
                got+=n;
            }
            std::fclose(fp);
            if(got!=*used)return "吊销列表暂存读取不完整";
        }
    }
    *out=std::move(buf);
    ESP_LOGI("fmo_http","CRL downloaded (%s): used=%u free=%u largest=%u",url,(unsigned)*used,(unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),(unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    return nullptr;
}
#endif
bool provider_crl_url(const char *url){
    constexpr char prefix[]="https://fmo.simy.live/ca/crl/";
    if(!url||std::strlen(url)>=256||std::strncmp(url,prefix,sizeof(prefix)-1))return false;
    const char *name=url+sizeof(prefix)-1;const size_t length=std::strlen(name);
    if(length<6||std::strcmp(name+length-5,".json")||std::strstr(name,".."))return false;
    for(const char *p=name;*p;++p){
        const auto c=static_cast<unsigned char>(*p);
        if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_'||c=='.'))return false;
    }
    return true;
}
Json crl_report(const fmo::Credential &identity,const char **failure,bool background=false){
    *failure=nullptr;
    const size_t min_free=background?57344u:
#ifdef ESP_PLATFORM
        fmo_http_lan_active()?57344u:
#endif
        98304u;
    const size_t min_largest=background?28672u:
#ifdef ESP_PLATFORM
        fmo_http_lan_active()?28672u:
#endif
        32769u;
    if(heap_caps_get_free_size(MALLOC_CAP_8BIT)<min_free||heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)<min_largest){
#ifdef ESP_PLATFORM
        ESP_LOGW("fmo_http","CRL entry low heap: free=%u/%u largest=%u/%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),(unsigned)min_free,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),(unsigned)min_largest);
#endif
        *failure="空闲内存不足，请退出音频应用后重试";
        return Json(nullptr,cJSON_Delete);
    }
    const auto restored=fmo::revocation_restore(identity,fmo_root_start,time(nullptr));
    std::string urls[2];
    {
        Json root(cJSON_Parse(fmo_root_start),cJSON_Delete),inter(cJSON_Parse(identity.intermediate_json.c_str()),cJSON_Delete);
        if(!root||!inter){*failure="吊销查询内存不足";return Json(nullptr,cJSON_Delete);}
        if(const char *u=field(cJSON_GetObjectItemCaseSensitive(root.get(),"extensions"),"crl"))urls[0]=u;
        if(const char *u=field(cJSON_GetObjectItemCaseSensitive(inter.get(),"extensions"),"crl"))urls[1]=u;
    }
    Json report(cJSON_CreateObject(),cJSON_Delete);
    if(!report){*failure="吊销查询内存不足";return report;}
    for(unsigned level=0;level<2;++level){
        const auto kind=level?fmo::CrlLevel::User:fmo::CrlLevel::Root;
        const char *url=urls[level].empty()?nullptr:urls[level].c_str();
        const char *issue=nullptr;bool updated=false,saved=false;size_t used=0;
        std::unique_ptr<uint8_t,decltype(&std::free)> bytes(nullptr,&std::free);std::vector<uint8_t> proof;
        if(!provider_crl_url(url))issue="证书未提供支持的公开吊销地址";
        else {
#ifdef ESP_PLATFORM
            issue=download_crl_alloc(url,&bytes,&used);
#else
            bytes.reset(static_cast<uint8_t *>(std::malloc(32769)));
            issue=bytes?download_crl(url,bytes.get(),32769,&used):"吊销查询内存不足";
#endif
        }
        // TLS is already closed before signature verification allocates CBOR.
        const size_t verify_free=background?24576u:
#ifdef ESP_PLATFORM
            fmo_http_lan_active()?24576u:
#endif
            32768u;
        const size_t verify_largest=background?14336u:
#ifdef ESP_PLATFORM
            fmo_http_lan_active()?14336u:
#endif
            24576u;
        if(!issue&&(heap_caps_get_free_size(MALLOC_CAP_8BIT)<verify_free||heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)<verify_largest)){
#ifdef ESP_PLATFORM
            ESP_LOGW("fmo_http","CRL verify low heap: level=%u used=%u free=%u largest=%u",level,(unsigned)used,(unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),(unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
#endif
            issue="验签空闲内存不足";
        }
        if(!issue){
            fmo::CrlStatus result;const uint32_t now=time(nullptr);
            const bool verified=level?fmo::verify_user_crl(bytes.get(),used,identity,fmo_root_start,now,fmo::revocation_minimum(kind,identity),&result,&proof):
                fmo::verify_root_crl(bytes.get(),used,identity,fmo_root_start,now,fmo::revocation_minimum(kind,identity),&result,&proof);
            if(!verified){
                if(used==2&&bytes&&bytes.get()[0]=='{'&&bytes.get()[1]=='}')issue="服务端尚未发布签名吊销列表（返回 {}）";
                else issue="列表签名、格式、有效期或版本未通过验证";
            }
            else if(!(updated=fmo::revocation_accept(kind,identity,result,now)))issue="列表版本与已有验证结果冲突";
            // Release the download buffer before file readback/crypto.
            bytes.reset();
            if(updated){
                saved=fmo::save_crl_cache(kind,identity,fmo_root_start,time(nullptr),proof.data(),proof.size(),true);
                if(!saved)issue="本次已验证，缓存保存未确认，重启后请再次检查";
            }
#ifdef ESP_PLATFORM
            ESP_LOGI("fmo_http","CRL result: level=%u verified=%d num=%lu updated=%d saved=%d proof=%u free=%u",
                     level,(int)verified,(unsigned long)result.number,(int)updated,(int)saved,(unsigned)proof.size(),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
#endif
        }
        auto *item=cJSON_AddObjectToObject(report.get(),level?"user":"root");
        cJSON_AddBoolToObject(item,"updated",updated);cJSON_AddBoolToObject(item,"saved",saved);
        const auto cache=level?restored.user:restored.root;
        cJSON_AddStringToObject(item,"cache",cache==fmo::CrlRestoreResult::Restored?"restored":cache==fmo::CrlRestoreResult::Missing?"missing":"unavailable");
        cJSON_AddStringToObject(item,"message",issue?issue:"本次列表已验证");
    }
    const auto state=fmo::revocation_state(identity,time(nullptr));
    cJSON_AddStringToObject(report.get(),"state",state==fmo::RevocationState::Revoked?"revoked":state==fmo::RevocationState::Current?"current":"unknown");
    cJSON_AddStringToObject(report.get(),"persistence","signed_banks");cJSON_AddBoolToObject(report.get(),"enforced",true);
    return report;
}
esp_err_t refresh_crls(httpd_req_t *r){
    if(!WifiManager::GetInstance().HasStationIp())return fail(r,"设备尚未连接可上网的Wi-Fi，请先连接路由器后再检查吊销列表","wifi_required");
    if(const char *error=ensure_ca_clock())return fail(r,error);
    std::string pub,error;fmo::Credential identity;
    if(!fmo::public_identity(&pub,&identity,&error))return fail(r,"请先取得有效的本机证书");
    static int64_t next_request=0;
    const int64_t now_us=esp_timer_get_time();
    if(now_us<next_request)return fail(r,"吊销查询请间隔15秒");
    next_request=now_us+15000000;
    const char *failure=nullptr;auto report=crl_report(identity,&failure);
    return report?send(r,report.get()):fail(r,failure?failure:"吊销查询失败");
}
const char *forward_photo(httpd_req_t *r,esp_http_client_handle_t client,int64_t deadline){
    char chunk[512];size_t sent=0;
    while(sent<static_cast<size_t>(r->content_len)){
        if(esp_timer_get_time()>deadline)return "申请上传超时，请重试";
        const int count=httpd_req_recv(r,chunk,std::min(sizeof(chunk),static_cast<size_t>(r->content_len)-sent));
        if(count<=0)return "申请上传中断";
        int written=0;
        while(written<count){
            // A slow upstream may consume only a few bytes per write. Check
            // every partial write, rather than once per 512-byte phone chunk.
            if(esp_timer_get_time()>deadline)return "申请上传超时，请重试";
            const int n=esp_http_client_write(client,chunk+written,count-written);
            if(n<=0)return "签发服务连接中断";
            written+=n;
        }
        sent+=count;
    }
    return nullptr;
}
esp_err_t status(httpd_req_t *r){
    std::string pub,error;fmo::Credential credential;const bool ready=fmo::public_identity(&pub,&credential,&error);
    Json j(cJSON_CreateObject(),cJSON_Delete);cJSON_AddStringToObject(j.get(),"pubkey",pub.c_str());cJSON_AddBoolToObject(j.get(),"ready",ready);cJSON_AddStringToObject(j.get(),"message",error.c_str());
    cJSON_AddBoolToObject(j.get(),"clock_valid",fmo_clock_valid());
    cJSON_AddBoolToObject(j.get(),"sta_connected",WifiManager::GetInstance().HasStationIp());
    if(ready){cJSON_AddStringToObject(j.get(),"callsign",credential.callsign);cJSON_AddNumberToObject(j.get(),"uid",credential.uid);cJSON_AddNumberToObject(j.get(),"expires",credential.expires);}
    {
        std::string legacy_call;uint32_t legacy_uid=0;
        const bool legacy_ok=!ready&&fmo::legacy_identity_available(&legacy_call,&legacy_uid);
        auto *lc=cJSON_AddObjectToObject(j.get(),"legacy_cred");
        cJSON_AddBoolToObject(lc,"available",legacy_ok);
        if(legacy_ok){cJSON_AddStringToObject(lc,"callsign",legacy_call.c_str());cJSON_AddNumberToObject(lc,"uid",legacy_uid);}
    }
    {
        fmo::StampConfig sc{};const auto sl=fmo::load_stamp_config(&sc);
        char hex[8];std::snprintf(hex,sizeof(hex),"#%06lX",static_cast<unsigned long>(sc.color_rgb&0xFFFFFFu));
        auto *st=cJSON_AddObjectToObject(j.get(),"stamp");
        cJSON_AddBoolToObject(st,"available",sl!=fmo::StampLoad::Unavailable);
        cJSON_AddStringToObject(st,"style_id",sc.style_id);
        cJSON_AddStringToObject(st,"color",hex);
        cJSON_AddStringToObject(st,"label",sc.label);
        cJSON_AddBoolToObject(st,"custom_present",sc.custom_present);
    }
    {
        fmo::BeepConfig bc{};const auto bl=fmo::load_beep_config(&bc);
        auto *bp=cJSON_AddObjectToObject(j.get(),"beep");
        cJSON_AddBoolToObject(bp,"available",bl!=fmo::BeepLoad::Unavailable);
        cJSON_AddBoolToObject(bp,"enabled",bc.enabled);
        cJSON_AddBoolToObject(bp,"use_custom",bc.use_custom);
        cJSON_AddBoolToObject(bp,"custom_present",bc.custom_present);
        cJSON_AddNumberToObject(bp,"custom_id",bc.custom_id);
        cJSON_AddNumberToObject(bp,"custom_samples",bc.custom_samples);
    }
    cJSON_AddBoolToObject(j.get(),"sentinel_boot",fmo::sentinel_boot_enabled());
    cJSON_AddBoolToObject(j.get(),"sentinel_wake",fmo::sentinel_wake_enabled());
    cJSON_AddBoolToObject(j.get(),"auto_sync",fmo::auto_sync_enabled());
    cJSON_AddBoolToObject(j.get(),"compat_tx",fmo::compat_tx_enabled());
    char configured_call[13]{};
    if(fmo::load_callsign(configured_call))cJSON_AddStringToObject(j.get(),"configured_callsign",configured_call);
    cJSON_AddBoolToObject(j.get(),"guest_ready",!ready&&!pub.empty()&&fmo::guest_identity_available());
    fmo::Relay relay{};const bool has_saved_relay=fmo::load_relay(&relay);
    if(has_saved_relay){auto *v=cJSON_AddObjectToObject(j.get(),"relay");cJSON_AddStringToObject(v,"host",relay.host);cJSON_AddStringToObject(v,"callsign",relay.callsign);cJSON_AddNumberToObject(v,"uid",relay.uid);cJSON_AddNumberToObject(v,"port",relay.port);cJSON_AddStringToObject(v,"fingerprint",fmo::base64url(relay.fingerprint,32).c_str());}
    {
        auto *br=cJSON_AddObjectToObject(j.get(),"builtin_relay");
        cJSON_AddStringToObject(br,"name",fmo::kBuiltinRelayName);
        cJSON_AddStringToObject(br,"host",fmo::kBuiltinRelayHost);
        cJSON_AddNumberToObject(br,"port",fmo::kBuiltinRelayPort);
        cJSON_AddBoolToObject(br,"active",!has_saved_relay);
    }
    const uint32_t now=time(nullptr);
    std::unique_ptr<fmo::RelayList> list(new(std::nothrow) fmo::RelayList);
    if(list)fmo::load_relay_cache(list.get(),now);
    auto *servers=cJSON_AddArrayToObject(j.get(),"servers");
    if(list)for(unsigned i=0;i<list->count;++i){const auto &r=list->relays[i];const auto &snapshot=list->status[i];auto *v=cJSON_CreateObject();cJSON_AddItemToArray(servers,v);cJSON_AddStringToObject(v,"name",r.name[0]?r.name:r.host);cJSON_AddStringToObject(v,"host",r.host);cJSON_AddStringToObject(v,"callsign",r.callsign);cJSON_AddNumberToObject(v,"uid",r.uid);cJSON_AddNumberToObject(v,"port",r.port);cJSON_AddNumberToObject(v,"valid_until",list->expires[i]);
        const bool known=snapshot.valid_until>now;cJSON_AddBoolToObject(v,"stats_known",known);
        if(known){cJSON_AddNumberToObject(v,"online",snapshot.online);cJSON_AddNumberToObject(v,"peak",snapshot.peak);cJSON_AddNumberToObject(v,"range_km",snapshot.range_km);}
    }
    fmo::BroadcastConfig config;const bool available=fmo::load_broadcast_config(&config);auto *v=cJSON_AddObjectToObject(j.get(),"aprs");
    cJSON_AddBoolToObject(v,"available",available);cJSON_AddBoolToObject(v,"enabled",available&&config.enabled);cJSON_AddBoolToObject(v,"legacy_beacon",config.legacy_beacon);
    cJSON_AddNumberToObject(v,"ssid",config.ssid);cJSON_AddNumberToObject(v,"antenna_height",config.antenna_height);
    cJSON_AddStringToObject(v,"grid",config.grid);cJSON_AddStringToObject(v,"frequency",config.frequency);cJSON_AddStringToObject(v,"rig",config.rig);cJSON_AddStringToObject(v,"antenna",config.antenna);
    return send(r,j.get());
}
esp_err_t contact_status(httpd_req_t *r,unsigned page){
    Json j(cJSON_CreateObject(),cJSON_Delete);
    auto psty=std::make_unique<fmo::PeerStamps>();const bool has_psty=psty&&fmo::load_peer_stamps(psty.get())==fmo::StampLoad::Ready;
    fmo::Contact rows[8];unsigned total=0;
    uint32_t generation=0;bool available=false;
    if(page<=fmo::kContactStorageCapacity/8){
#if defined(ESP_PLATFORM) || defined(FMO_BOOK_FLASH)
        available=fmo::flash_book_page(page*8,rows,8,&total,false,&generation)&&
            total<=fmo::kContactStorageCapacity;
#endif
        if(!available){
            auto book=std::make_unique<fmo::ContactBook>();
            const auto loaded=fmo::load_contact_book(book.get());
            if(loaded!=fmo::BookLoad::Unavailable){
#if defined(ESP_PLATFORM) || defined(FMO_BOOK_FLASH)
                available=fmo::flash_book_page(page*8,rows,8,&total,false,&generation);
#endif
                if(!available){
                    // Missing selector: read the bounded legacy source. A
                    // corrupt selected book was already rejected by load.
                    book->flash_backed=false;
                    available=fmo::contact_book_page(*book,page*8,rows,8,&total,true);
                }
            }
        }
    }
    cJSON_AddBoolToObject(j.get(),"contacts_available",available);
    cJSON_AddNumberToObject(j.get(),"contacts_generation",generation);
    cJSON_AddNumberToObject(j.get(),"contacts_pending",fmo::pending_contact_count());
#if defined(ESP_PLATFORM) || defined(FMO_BOOK_FLASH)
    cJSON_AddNumberToObject(j.get(),"contacts_capacity",fmo::kContactStorageCapacity);
#else
    cJSON_AddNumberToObject(j.get(),"contacts_capacity",fmo::ContactBook::capacity);
#endif
    cJSON_AddNumberToObject(j.get(),"total",available?total:0);
    auto *contacts=cJSON_AddArrayToObject(j.get(),"contacts");
    if(available)for(unsigned i=0;i<8&&page*8+i<total;++i){const auto &c=rows[i];auto *v=cJSON_CreateObject();cJSON_AddItemToArray(contacts,v);
        cJSON_AddStringToObject(v,"callsign",c.callsign);cJSON_AddNumberToObject(v,"uid",c.uid);cJSON_AddNumberToObject(v,"relay_uid",c.relay_uid);
        cJSON_AddNumberToObject(v,"first_seen",c.first_seen);cJSON_AddNumberToObject(v,"last_seen",c.last_seen);cJSON_AddNumberToObject(v,"receptions",c.receptions);
        const char *sty=psty&&(has_psty||psty->count)?psty->find(c.callsign):nullptr;
#ifdef ESP_PLATFORM
        fmo::PeerStampEntry cloud_style;bool found=false;
        if(!sty&&fmo::cloud_style_find(fmo::contact_bare_call(c.callsign),&cloud_style,&found)==fmo::CloudLoad::Ready&&found)
            sty=cloud_style.style_id;
#endif
        cJSON_AddStringToObject(v,"stamp_style",sty?sty:fmo::stamp_builtin_id(fmo::stamp_fallback_index(c.callsign)));
    }
    return send(r,j.get());
}
esp_err_t restore_contacts(httpd_req_t *r,const cJSON *request){
    const auto *version=cJSON_GetObjectItemCaseSensitive(request,"v");
    const auto *entries=cJSON_GetObjectItemCaseSensitive(request,"contacts");
    if(!cJSON_IsNumber(version)||version->valuedouble!=1||!cJSON_IsArray(entries)||
       cJSON_GetArraySize(entries)>static_cast<int>(fmo::ContactBook::capacity))return fail(r,"抄收备份格式无效");
    std::unique_ptr<fmo::ContactBook> book(new(std::nothrow) fmo::ContactBook);
    if(!book||fmo::load_contact_book(book.get())==fmo::BookLoad::Unavailable)return fail(r,"现有抄收册暂不可读");
#if defined(ESP_PLATFORM) || defined(FMO_BOOK_FLASH)
    std::unique_ptr<fmo::ContactBook> additions(new(std::nothrow) fmo::ContactBook);
    if(!additions)return fail(r,"抄收备份导入内存不足");
    additions->flash_backed=true;
    auto &working=*additions;
#else
    auto &working=*book;
#endif
    std::unique_ptr<fmo::PeerStamps> styles(new(std::nothrow) fmo::PeerStamps);
    const bool styles_available=styles&&fmo::load_peer_stamps(styles.get())!=fmo::StampLoad::Unavailable;
    std::unique_ptr<fmo::PeerStamps> style_updates(new(std::nothrow) fmo::PeerStamps);
#if defined(ESP_PLATFORM) || defined(FMO_KEYED_FLASH)
    auto *style_working=style_updates.get();
#else
    auto *style_working=styles.get();
#endif
    auto number=[](const cJSON *entry,const char *key,uint32_t &out){
        const auto *value=cJSON_GetObjectItemCaseSensitive(entry,key);
        if(!cJSON_IsNumber(value)||!(value->valuedouble>=0&&value->valuedouble<=UINT32_MAX))return false;
        out=static_cast<uint32_t>(value->valuedouble);
        return out==value->valuedouble;
    };
    unsigned added=0,skipped=0,styles_added=0,styles_skipped=0;
    const cJSON *entry;
    cJSON_ArrayForEach(entry,entries){
        fmo::Contact c;
        const char *call=field(entry,"callsign");
        if(!call||strnlen(call,13)<2||strnlen(call,13)>12||
           !number(entry,"uid",c.uid)||!number(entry,"relay_uid",c.relay_uid)||bool(c.uid)!=bool(c.relay_uid)||
           !number(entry,"first_seen",c.first_seen)||c.first_seen<1700000000||
           !number(entry,"last_seen",c.last_seen)||c.last_seen<c.first_seen||
           !number(entry,"receptions",c.receptions)||!c.receptions)return fail(r,"抄收记录字段无效");
        for(const char *p=call;*p;++p)
            if(!((*p>='A'&&*p<='Z')||(*p>='0'&&*p<='9')||*p=='/'||*p=='-'))return fail(r,"抄收记录呼号无效");
        const auto *style_field=cJSON_GetObjectItemCaseSensitive(entry,"stamp_style");
        const char *style=field(entry,"stamp_style");
        if(style_field&&!fmo::stamp_style_valid(style))return fail(r,"印章样式编号无效");
        // Older exports carry the UTC receipt time, but no replay cursor.
        c.last_stream=c.uid?c.last_seen*1000u:0;
        std::strcpy(c.callsign,call);
        unsigned slot=0;
        while(slot<working.count&&(working.contacts[slot].uid!=c.uid||std::strcmp(working.contacts[slot].callsign,c.callsign)))++slot;
        bool exists=slot<working.count;
#if defined(ESP_PLATFORM) || defined(FMO_BOOK_FLASH)
        for(unsigned i=0;i<book->count&&!exists;++i)exists=fmo::contact_same(book->contacts[i],c);
        if(!exists){
            fmo::Contact previous;bool found=false;
            if(!fmo::flash_book_find(c.uid,c.callsign,&previous,&found))return fail(r,"现有抄收册暂不可读");
            exists=found;
        }
#endif
        const bool retained=exists||working.count<fmo::ContactBook::capacity;
        if(exists||!retained)++skipped;
        else {working.contacts[working.count++]=c;++added;}
        if(style){
            if(retained&&styles_available&&style_working&&
               style_working->count<fmo::PeerStamps::capacity&&
               !styles->find(call)&&!style_working->find(call)&&style_working->remember(call,style))++styles_added;
            else ++styles_skipped;
        }
    }
    Json result(cJSON_CreateObject(),cJSON_Delete);
    if(!result)return fail(r,"抄收备份导入内存不足");
    if(added&&!fmo::save_contact_book(working))return fail(r,"抄收备份保存失败");
    const bool styles_saved=!styles_added||fmo::save_peer_stamps(*style_working);
    if(!styles_saved){styles_skipped+=styles_added;styles_added=0;}
    cJSON_AddNumberToObject(result.get(),"added",added);
    cJSON_AddNumberToObject(result.get(),"skipped",skipped);
    cJSON_AddNumberToObject(result.get(),"styles_added",styles_added);
    cJSON_AddNumberToObject(result.get(),"styles_skipped",styles_skipped);
    cJSON_AddBoolToObject(result.get(),"styles_saved",styles_saved);
    return send(r,result.get());
}
#ifdef ESP_PLATFORM
const char *cloud_request(const char *url,const char *body,std::string *response,size_t limit,int *http_status=nullptr,fmo::CloudSpool *spool=nullptr,FILE *upload=nullptr,size_t upload_size=0,void *sink=nullptr,bool (*write)(void *,const char *,size_t)=nullptr){
    response->clear();
    if(http_status)*http_status=0;
    esp_http_client_config_t cfg{};cfg.url=url;cfg.method=(body||upload)?HTTP_METHOD_POST:HTTP_METHOD_GET;
    cfg.crt_bundle_attach=esp_crt_bundle_attach;cfg.disable_auto_redirect=true;
    cfg.timeout_ms=5000;cfg.buffer_size=512;cfg.buffer_size_tx=512;
    auto c=esp_http_client_init(&cfg);if(!c)return "云服务连接内存不足";
    struct Close {esp_http_client_handle_t c;~Close(){esp_http_client_cleanup(c);}} close{c};
    if(body||upload)esp_http_client_set_header(c,"Content-Type","application/json");
    const size_t size=body?std::strlen(body):upload_size;const int64_t deadline=esp_timer_get_time()+20000000;
    if(upload&&std::fseek(upload,0,SEEK_SET))return "云备份文件不可读";
    if(esp_http_client_open(c,size)!=ESP_OK)return "云服务连接失败";
    for(size_t p=0;p<size;){
        if(esp_timer_get_time()>=deadline)return "云服务上传超时";
        char chunk[512];const char *data=body?body+p:chunk;
        const size_t amount=std::min<size_t>(512,size-p);
        if(upload&&std::fread(chunk,1,amount,upload)!=amount)return "云备份文件读取失败";
        for(size_t at=0;at<amount;){
            if(esp_timer_get_time()>=deadline)return "云服务上传超时";
            const int n=esp_http_client_write(c,data+at,amount-at);
            if(n<=0)return "云服务上传中断";
            at+=n;
        }
        p+=amount;
    }
    const auto length=esp_http_client_fetch_headers(c);
    const int code=esp_http_client_get_status_code(c);
    if(http_status)*http_status=code;
    if(length<0||code!=200)return "云服务拒绝请求或暂不可用";
    if(static_cast<uint64_t>(length)>limit)return "云服务响应超过上限";
    char chunk[512];size_t received=0;
    for(;;){
        if(esp_timer_get_time()>=deadline)return "云服务下载超时";
        const int n=esp_http_client_read(c,chunk,sizeof(chunk));if(n<0)return "云服务读取失败";
        if(!n)return esp_http_client_is_complete_data_received(c)?nullptr:"云服务响应不完整";
        if(received+n>limit)return "云服务响应超过上限";
        received+=n;
        if(write){if(!write(sink,chunk,n))return "网页下载中断";}
        else if(spool){if(!spool->feed(chunk,n))return "云端备份记录或存储无效";}
        else response->append(chunk,n);
    }
}
#ifndef FMO_CLOUD_JSON_BASE
#define FMO_CLOUD_JSON_BASE "/storage"
#endif
struct CloudSnapshot {
    FILE *file=nullptr;
    bool mounted=false;
    unsigned qso=0,styles=0;
    size_t size=0;
    uint32_t crc=0xffffffffu;
    static constexpr const char *path=FMO_CLOUD_JSON_BASE "/fmo-cloud-json.tmp";
    ~CloudSnapshot(){
        if(file)std::fclose(file);
        if(mounted){std::remove(path);fmo_storage_release();}
    }
    static void crc_add(uint32_t &value,const char *p,size_t n){
        while(n--){value^=uint8_t(*p++);for(unsigned i=0;i<8;++i)value=(value>>1)^(0xedb88320u&(0u-(value&1)));}
    }
    bool append(const char *p){
        const auto n=std::strlen(p);if(std::fwrite(p,1,n,file)!=n)return false;
        size+=n;crc_add(crc,p,n);return true;
    }
    static bool qrow(void *p,const fmo::CloudQso &q){
        auto &out=*static_cast<CloudSnapshot *>(p);char row[160];
        std::snprintf(row,sizeof(row),"%s{\"c\":\"%.12s\",\"f\":%lu,\"l\":%lu,\"n\":%lu}",
            out.qso?",":"",q.callsign,(unsigned long)q.first,(unsigned long)q.last,(unsigned long)q.count);
        if(!out.append(row))return false;
        ++out.qso;return true;
    }
    static bool srow(void *p,const fmo::PeerStampEntry &s){
        auto &out=*static_cast<CloudSnapshot *>(p);char row[80];
        std::snprintf(row,sizeof(row),"%s{\"c\":\"%.12s\",\"id\":\"%.7s\"}",out.styles?",":"",s.callsign,s.style_id);
        if(!out.append(row))return false;
        ++out.styles;return true;
    }
    uint32_t fingerprint(const std::string &url)const{
        auto value=crc;crc_add(value,url.data(),url.size());return ~value;
    }
    bool verify(){
        if(std::fseek(file,0,SEEK_SET))return false;
        uint32_t value=0xffffffffu;size_t read=0;char chunk[512];
        for(;;){
            const auto n=std::fread(chunk,1,sizeof(chunk),file);
            if(!n)break;
            read+=n;crc_add(value,chunk,n);
        }
        return std::feof(file)&&!std::ferror(file)&&read==size&&value==crc&&
            !std::fseek(file,0,SEEK_SET);
    }
};
bool cloud_snapshot(CloudSnapshot *out,const char *what=nullptr,const char *call=nullptr,const char *pk=nullptr){
    // Busy/Operation protects the selector across staging and JSON visits.
    {fmo::CloudSpool spool;if(!spool.ready()||!spool.commit())return false;}
    if(what&&std::strcmp(what,"qso")&&std::strcmp(what,"style"))return false;
    if(call&&*call&&!fmo::cloud_call_valid(call))return false;
    out->mounted=fmo_storage_acquire(true)==ESP_OK;if(!out->mounted)return false;
    out->file=std::fopen(CloudSnapshot::path,"w+b");if(!out->file)return false;
    char row[160];
    if(what){
        std::snprintf(row,sizeof(row),"{\"ok\":true,\"v\":1,\"call\":\"%s\",\"%s\":[",call?call:"",what);
        if(!out->append(row))return false;
    }else if(!out->append("{\"v\":1,\"qso\":["))return false;
    auto rows=[&](bool style){
        unsigned total=0;
        const auto loaded=style?fmo::cloud_style_visit(out,CloudSnapshot::srow,&total):
            fmo::cloud_qso_visit(out,CloudSnapshot::qrow,&total);
        return loaded==fmo::CloudLoad::Ready&&total==(style?out->styles:out->qso);
    };
    if(what){if(!rows(!std::strcmp(what,"style")))return false;}
    else if(!rows(false)||!out->append("],\"style\":[")||!rows(true))return false;
    if(!out->append("]"))return false;
    if(pk&&(!out->append(",\"pk\":\"")||!out->append(pk)||!out->append("\"")))return false;
    return out->append("}")&&!std::fflush(out->file)&&!fsync(fileno(out->file))&&out->verify();
}
struct RestoreState {
    bool active=false,failed=false;
    unsigned total_q=0,total_s=0,done_q=0,done_s=0,skip=0;
    int status=0; // Original /api/restore/status reports the upstream HTTP code.
    std::string message="idle";
};
std::mutex restore_mutex;
std::unique_ptr<RestoreState> restore_state;
void restore_phase(const char *text){
    std::lock_guard<std::mutex> lock(restore_mutex);
    restore_state->message=text;
}
esp_err_t restore_status(httpd_req_t *r){
    Json j(cJSON_CreateObject(),cJSON_Delete);
    if(!j)return fail(r,"恢复状态内存不足");
    {
        std::lock_guard<std::mutex> lock(restore_mutex);
        const RestoreState idle;
        const auto &s=restore_state?*restore_state:idle;
        cJSON_AddBoolToObject(j.get(),"ok",!s.failed);
        cJSON_AddBoolToObject(j.get(),"busy",s.active);
        cJSON_AddNumberToObject(j.get(),"total_q",s.total_q);
        cJSON_AddNumberToObject(j.get(),"total_s",s.total_s);
        cJSON_AddNumberToObject(j.get(),"done_q",s.done_q);
        cJSON_AddNumberToObject(j.get(),"done_s",s.done_s);
        cJSON_AddNumberToObject(j.get(),"skip",s.skip);
        cJSON_AddNumberToObject(j.get(),"status",s.status);
        cJSON_AddStringToObject(j.get(),"message",s.message.c_str());
    }
    return send(r,j.get());
}
const char *cloud_restore_url(std::string *url,std::string *error){
    std::string pk;fmo::Credential identity;
    fmo::public_identity(&pk,&identity,error);
    if(pk.empty())return error->empty()?"设备身份不可读":error->c_str();
    char call[13]{};if(!fmo::load_callsign(call)||!fmo::cloud_call_valid(call))return "请先设置呼号";
    uint8_t key[32];size_t key_size=0;if(!fmo::unbase64(pk.c_str(),key,sizeof(key),&key_size)||key_size!=32)return "设备公钥编码无效";
    std::string encoded;const char hex[]="0123456789abcdef";
    for(unsigned char c:key){encoded+=hex[c>>4];encoded+=hex[c&15];}
    *url="https://fmo.simy.live/stamp/restore?call=";*url+=call;*url+="&pk=";*url+=encoded;
    return nullptr;
}
esp_err_t cloud_export(httpd_req_t *r){
    std::string url,error,response;
    if(const char *failure=cloud_restore_url(&url,&error))return fail(r,failure);
    struct Sink {httpd_req_t *request;bool started=false;} sink{r};
    httpd_resp_set_type(r,"text/plain; charset=utf-8");
    httpd_resp_set_hdr(r,"Cache-Control","no-store");
    const char *failure=cloud_request(url.c_str(),nullptr,&response,97u*(2u*fmo::kKeyedCapacity+1u),
        nullptr,nullptr,nullptr,0,&sink,[](void *ctx,const char *p,size_t n){
            auto &s=*static_cast<Sink *>(ctx);s.started=true;
            return httpd_resp_send_chunk(s.request,p,n)==ESP_OK;
        });
    if(failure)return sink.started?ESP_FAIL:fail(r,failure);
    return httpd_resp_send_chunk(r,nullptr,0);
}
const char *cloud_restore_run(std::string *error){
    restore_phase("校验身份");
    std::string url;
    if(const char *failure=cloud_restore_url(&url,error))return failure;
    fmo::CloudSpool incoming;
    if(!incoming.ready())return "恢复临时存储不可用";
    std::string response;
    restore_phase("下载备份");
    int http_status=0;
    const char *download_error=cloud_request(url.c_str(),nullptr,&response,
        97u*(2u*fmo::kKeyedCapacity+1u),&http_status,&incoming);
    {
        std::lock_guard<std::mutex> lock(restore_mutex);
        restore_state->status=http_status;
    }
    if(download_error)return download_error;
    restore_phase("校验备份");
    if(!incoming.finish_input())return "云端备份不完整或记录无效";
    {
        std::lock_guard<std::mutex> lock(restore_mutex);
        restore_state->total_q=incoming.qso_count();restore_state->total_s=incoming.style_count();
        restore_state->message="合并并保存";
    }
    if(!incoming.commit())return "云备份合并保存失败，容量、重复记录或存储校验未通过";
    {
        std::lock_guard<std::mutex> lock(restore_mutex);
        restore_state->done_q=incoming.retained_qso_count();
        restore_state->done_s=incoming.retained_style_count();
        restore_state->skip=incoming.qso_count()-restore_state->done_q+incoming.style_count()-restore_state->done_s;
    }
    return nullptr;
}
void restore_worker(void *){
    {
        Operation op;
        std::string error;
        const char *failure=!op.ready?"正在通联，请待频道空闲后重试":
            !WifiManager::GetInstance().HasStationIp()?"Wi-Fi未连接":
            heap_caps_get_free_size(MALLOC_CAP_8BIT)<65536u||
            heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)<28672u?"恢复内存不足":
            cloud_restore_run(&error);
        {
            std::lock_guard<std::mutex> lock(restore_mutex);
            restore_state->failed=failure!=nullptr;
            restore_state->message=failure?failure:"done";
            restore_state->active=false;
        }
    }
    // The request transferred its Busy lease; release only after the
    // foreground operation has resumed and all snapshot/TLS buffers are gone.
    busy=false;
    --maintenance_active;
    vTaskDelete(nullptr);
}
esp_err_t start_restore(httpd_req_t *r,Busy &scope){
    std::unique_lock<std::mutex> lock(restore_mutex);
    if(heap_caps_get_free_size(MALLOC_CAP_8BIT)<32768u||
       heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)<8192u)return fail(r,"恢复内存不足");
    if(!restore_state)restore_state.reset(new(std::nothrow) RestoreState);
    if(!restore_state)return fail(r,"恢复内存不足");
    *restore_state={};restore_state->active=true;restore_state->message="queued";
    ++maintenance_active;
    if(xTaskCreate(restore_worker,"fmo_restore",6144,nullptr,2,nullptr)!=pdPASS){
        --maintenance_active;
        restore_state->active=false;restore_state->failed=true;restore_state->message="恢复任务创建失败";
        return fail(r,"恢复任务创建失败");
    }
    scope.acquired=false;
    lock.unlock();
    return restore_status(r);
}
esp_err_t cloud_action(httpd_req_t *r){
    std::string pk,error;fmo::Credential identity;
    fmo::public_identity(&pk,&identity,&error);
    if(pk.empty())return fail(r,error.c_str());
    char call[13]{};if(!fmo::load_callsign(call)||!fmo::cloud_call_valid(call))return fail(r,"请先设置呼号");
    uint8_t key[32];size_t key_size=0;if(!fmo::unbase64(pk.c_str(),key,sizeof(key),&key_size)||key_size!=32)return fail(r,"设备公钥编码无效");
    std::string url="https://fmo.simy.live/stamp/backup?call=";url+=call;url+="&pk=";
    const char hex[]="0123456789abcdef";
    for(auto c:key){url+=hex[c>>4];url+=hex[c&15];}
    CloudSnapshot archive;
    if(!cloud_snapshot(&archive))return fail(r,"现有章册不可读或临时存储不足");
    std::string response;
    if(const char *e=cloud_request(url.c_str(),nullptr,&response,4096,nullptr,nullptr,archive.file,archive.size))return fail(r,e);
    Json j(cJSON_CreateObject(),cJSON_Delete);cJSON_AddBoolToObject(j.get(),"ok",true);cJSON_AddNumberToObject(j.get(),"qso",archive.qso);cJSON_AddNumberToObject(j.get(),"style",archive.styles);return send(r,j.get());
}
#endif
}
bool fmo_http_busy(){return busy.load()||maintenance_active.load()!=0;}
#ifdef ESP_PLATFORM
void fmo_http_foreground(bool active){operation.active(active);}
bool fmo_http_pause_requested(){return operation.requested();}
void fmo_http_paused(bool value){operation.parked(value);}
unsigned fmo_http_revision(){return operation.revision();}
void fmo_http_refresh_guest_secret(){
    static std::atomic<int64_t> next_refresh{0};
    const int64_t now=esp_timer_get_time();
    int64_t expected=next_refresh.load();
    if(now<expected||!WifiManager::GetInstance().HasStationIp()||
       heap_caps_get_free_size(MALLOC_CAP_8BIT)<65536||
       !next_refresh.compare_exchange_strong(expected,now+60000000))return;
    esp_http_client_config_t config{};
    config.url="https://fmo.simy.live/fw/notice.txt";config.crt_bundle_attach=esp_crt_bundle_attach;
    config.timeout_ms=3000;config.buffer_size=512;config.buffer_size_tx=512;config.disable_auto_redirect=true;
    auto client=esp_http_client_init(&config);if(!client)return;
    struct Close {esp_http_client_handle_t c;~Close(){esp_http_client_cleanup(c);}} close{client};
    if(esp_http_client_open(client,0)!=ESP_OK||esp_http_client_fetch_headers(client)<0||
       esp_http_client_get_status_code(client)!=200)return;
    std::unique_ptr<char[]> text(new(std::nothrow) char[4097]);if(!text)return;
    size_t used=0;
    while(used<4097&&esp_timer_get_time()-now<6000000){
        const int n=esp_http_client_read(client,text.get()+used,4097-used);
        if(n<0)return;
        if(!n)break;
        used+=n;
    }
    if(used>4096||!esp_http_client_is_complete_data_received(client))return;
    if(fmo::guest_secret_from_notice(text.get(),used))next_refresh=esp_timer_get_time()+3600000000LL;
}
#endif
// The host system-state hook only schedules; TLS and crypto never run on its
// small monitoring stack. Busy serializes this job with phone writes.
#ifdef ESP_PLATFORM
namespace {
std::mutex crl_schedule_mutex;
fmo::RefreshSchedule crl_schedule;
bool crl_task_active=false;
void automatic_crls(void *){
    bool success=false;
    {
        Busy scope;
        if(scope.acquired&&WifiManager::GetInstance().HasStationIp()&&fmo_clock_valid()){
            std::string pub,error;fmo::Credential identity;
            if(fmo::public_identity(&pub,&identity,&error)){
                const char *failure=nullptr;auto report=crl_report(identity,&failure,true);
                if(report){
                    const auto *root=cJSON_GetObjectItemCaseSensitive(report.get(),"root");
                    const auto *user=cJSON_GetObjectItemCaseSensitive(report.get(),"user");
                    success=cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root,"saved"))&&
                            cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(user,"saved"));
                }
                if(failure)ESP_LOGW("fmo_http","Automatic CRL refresh: %s",failure);
            }else{
                // Guests have no signed identity and no CRL chain.
                success=true;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(crl_schedule_mutex);
        crl_schedule.finish(esp_timer_get_time(),success);crl_task_active=false;
    }
    --maintenance_active;
    vTaskDelete(nullptr);
}
}
void fmo_http_poll_crls(bool wifi_connected){
    if(!wifi_connected||!fmo_clock_valid()||busy.load())return;
    std::unique_lock<std::mutex> lock(crl_schedule_mutex,std::try_to_lock);
    const auto now=esp_timer_get_time();
    if(!lock.owns_lock()||crl_task_active||!crl_schedule.due(now))return;
    if(heap_caps_get_free_size(MALLOC_CAP_8BIT)<65536u||
       heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)<28672u){
        crl_schedule.defer(now);return;
    }
    crl_task_active=true;
    ++maintenance_active;
    if(xTaskCreate(automatic_crls,"fmo_crl",6144,nullptr,2,nullptr)!=pdPASS){
        --maintenance_active;
        crl_task_active=false;crl_schedule.defer(now);
    }
}
namespace {
std::mutex sync_mutex;
fmo::SyncSchedule sync_schedule;
bool sync_task_active=false;
int64_t local_retry_next=0;
int64_t gallery_next=0;
unsigned gallery_cursor=0;
uint32_t backup_crc=0;
bool backup_known=false;
bool automatic_backup(std::string *error){
    std::string pk;fmo::Credential identity;
    fmo::public_identity(&pk,&identity,error);
    char call[13]{};uint8_t key[32];size_t size=0;
    if(pk.empty()||!fmo::load_callsign(call)||!fmo::cloud_call_valid(call)||
       !fmo::unbase64(pk.c_str(),key,32,&size)||size!=32)return false;
    CloudSnapshot archive;
    if(!cloud_snapshot(&archive))return false;
    std::string url="https://fmo.simy.live/stamp/backup?call=";url+=call;url+="&pk=";
    const char hex[]="0123456789abcdef";
    for(auto c:key){url+=hex[c>>4];url+=hex[c&15];}
    // Include destination identity: switching calls must never skip its backup.
    const auto crc=archive.fingerprint(url);
    if(backup_known&&backup_crc==crc)return true;
    std::string response;
    if(const char *e=cloud_request(url.c_str(),nullptr,&response,4096,nullptr,nullptr,archive.file,archive.size)){*error=e;return false;}
    backup_crc=crc;backup_known=true;return true;
}
void automatic_sync(void *){
    bool success=false,more=false;unsigned generation;
    {std::lock_guard<std::mutex> lock(sync_mutex);generation=sync_schedule.generation();}
    {
        Busy scope;
        if(scope.acquired){
            Operation op;
            if(op.ready){
                success=fmo::retry_contact_book();
                if(success)success=fmo::sync_cloud_contact_book();
                if(!success)ESP_LOGW("fmo_http","Local history maintenance pending");
            }
            if(op.ready&&fmo::auto_sync_enabled()&&WifiManager::GetInstance().HasStationIp()&&fmo_clock_valid()&&
               heap_caps_get_free_size(MALLOC_CAP_8BIT)>=65536&&
               heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)>=28672){
                std::string error;
                success=automatic_backup(&error);
                char call[13]{};
                if(success&&esp_timer_get_time()>=gallery_next){
                    success=fmo::load_callsign(call)&&fmo::gallery_sync(call,&error);
                    if(success){gallery_next=esp_timer_get_time()+3600000000LL;gallery_cursor=0;}
                }
                if(success&&fmo::auto_sync_enabled()&&WifiManager::GetInstance().HasStationIp())
                    success=fmo::gallery_prefetch(&gallery_cursor,&more,&error);
                if(!success&&!error.empty())ESP_LOGW("fmo_http","Automatic sync: %s",error.c_str());
            }
        }
    }
    {std::lock_guard<std::mutex> lock(sync_mutex);
     sync_schedule.finish(esp_timer_get_time(),generation,success,more);sync_task_active=false;}
    --maintenance_active;
    vTaskDelete(nullptr);
}
}
void fmo_http_sync_changed(){
    std::lock_guard<std::mutex> lock(sync_mutex);
    sync_schedule.changed(esp_timer_get_time());
}
void fmo_http_poll_sync(bool wifi_connected,bool idle){
    if(!idle||busy.load())return;
    std::unique_lock<std::mutex> lock(sync_mutex,std::try_to_lock);
    const auto now=esp_timer_get_time();
    if(!lock.owns_lock()||sync_task_active)return;
    const bool local=(fmo::pending_contact_count()||fmo::cloud_contact_sync_pending())&&now>=local_retry_next;
    if(!local){
        if(!wifi_connected||!fmo_clock_valid()||!sync_schedule.due(now))return;
        if(!fmo::auto_sync_enabled()){sync_schedule.defer(now);return;}
    }
    // Foreground can park and release its reloadable buffers. Background
    // maintenance must fit alongside the host application without preemption.
    if(heap_caps_get_free_size(MALLOC_CAP_8BIT)<(operation.active()?32768u:73728u)||
       heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)<16384u){
        sync_schedule.defer(now);return;
    }
    sync_task_active=true;
    local_retry_next=now+60000000;
    ++maintenance_active;
    if(xTaskCreate(automatic_sync,"fmo_sync",6144,nullptr,2,nullptr)!=pdPASS){
        --maintenance_active;
        sync_task_active=false;sync_schedule.defer(now);
    }
}
#endif
esp_err_t fmo_http_settings(httpd_req_t *r){
    if(r->method==HTTP_GET){
        char query[256]{},page[4]{};
#ifdef ESP_PLATFORM
        if(httpd_req_get_url_query_str(r,query,sizeof(query))==ESP_OK&&httpd_query_key_value(query,"cloud_export",page,sizeof(page))==ESP_OK){
            Busy scope;
            if(!scope.acquired)return fail(r,"FMO后台任务进行中，请稍后重试");
            Operation op;
            if(!op.ready)return fail(r,"正在通联，请待频道空闲后重试");
            if(!WifiManager::GetInstance().HasStationIp())return fail(r,"Wi-Fi未连接");
            return cloud_export(r);
        }
        if(httpd_req_get_url_query_str(r,query,sizeof(query))==ESP_OK&&httpd_query_key_value(query,"restore",page,sizeof(page))==ESP_OK)
            return restore_status(r);
        if(httpd_req_get_url_query_str(r,query,sizeof(query))==ESP_OK&&httpd_query_key_value(query,"gallery",page,sizeof(page))==ESP_OK){
            auto list=std::make_unique<fmo::GalleryList>();Json j(cJSON_CreateObject(),cJSON_Delete);
            const bool known=list&&fmo::gallery_load_list(list.get());cJSON_AddBoolToObject(j.get(),"known",known);
            auto *entries=cJSON_AddArrayToObject(j.get(),"entries");
            if(known)for(unsigned i=0;i<list->count;++i){const auto &e=list->entries[i];auto *v=cJSON_CreateObject();cJSON_AddItemToArray(entries,v);cJSON_AddStringToObject(v,"id",e.id);cJSON_AddNumberToObject(v,"revision",e.revision);cJSON_AddBoolToObject(v,"mine",e.mine);cJSON_AddBoolToObject(v,"public",e.pub);cJSON_AddBoolToObject(v,"ever",e.ever);}
            return send(r,j.get());
        }
#endif
        if(httpd_req_get_url_query_str(r,query,sizeof(query))==ESP_OK&&httpd_query_key_value(query,"book",page,sizeof(page))==ESP_OK){
            unsigned number=0;
            if(!page[0])return fail(r,"抄收册页码无效");
            for(const char *p=page;*p;++p){
                if(*p<'0'||*p>'9')return fail(r,"抄收册页码无效");
                number=number*10+unsigned(*p-'0');
            }
            if(number>fmo::kContactStorageCapacity/8)return fail(r,"抄收册页码无效");
            return contact_status(r,number);
        }
        return status(r);
    }
    Busy scope;
    if(!scope.acquired)return fail(r,"FMO后台任务进行中，请稍后重试");
    if(r->content_len<=0||r->content_len>18000)return fail(r,"FMO配置数据过大");
    std::vector<char> body(r->content_len+1,0);size_t at=0;
    while(at<static_cast<size_t>(r->content_len)){int n=httpd_req_recv(r,body.data()+at,r->content_len-at);if(n<=0)return fail(r,"FMO配置接收中断");at+=n;}
    // Bound parser recursion before accepting a phone request.
    unsigned depth=0;bool quoted=false,escaped=false;
    for(size_t i=0;i<at;++i){char c=body[i];if(quoted){if(escaped)escaped=false;else if(c=='\\')escaped=true;else if(c=='"')quoted=false;}else if(c=='"')quoted=true;else if(c=='{'||c=='['){if(++depth>16)return fail(r,"FMO配置嵌套过深");}else if(c=='}'||c==']'){if(!depth)return fail(r,"FMO配置格式无效");--depth;}}
    Json j(cJSON_Parse(body.data()),cJSON_Delete);const char *action=field(j.get(),"action");std::string error;
    if(!action)return fail(r,"FMO操作无效");
#ifdef ESP_PLATFORM
    if(!std::strcmp(action,"cloud_restore")){
        fmo_http_sync_changed();
        return start_restore(r,scope);
    }
    const bool light=!std::strcmp(action,"sentinel")||!std::strcmp(action,"sentinel_wake")||
                     !std::strcmp(action,"auto_sync")||
                     !std::strcmp(action,"compat")||!std::strcmp(action,"aprs")||
                     !std::strcmp(action,"stamp")||!std::strcmp(action,"beep");
    Operation op(!light);
    if(!op.ready)return fail(r,"正在通联，请待频道空闲后重试");
    fmo_http_sync_changed();
    if(!std::strcmp(action,"cloud_backup"))return cloud_action(r);
    if(!std::strcmp(action,"gallery_sync")){
        char call[13]{};if(!fmo::load_callsign(call)||!fmo::gallery_sync(call,&error))return fail(r,error.empty()?"请先设置呼号":error.c_str());
        Json result(cJSON_CreateObject(),cJSON_Delete);cJSON_AddBoolToObject(result.get(),"ok",true);return send(r,result.get());
    }
    if(!std::strcmp(action,"gallery_pull")){
        if(!fmo::gallery_pull(field(j.get(),"id"),&error))return fail(r,error.c_str());
        Json result(cJSON_CreateObject(),cJSON_Delete);cJSON_AddBoolToObject(result.get(),"ok",true);return send(r,result.get());
    }
    if(!std::strcmp(action,"gallery_clear")){
        if(!fmo::gallery_clear())return fail(r,"图鉴缓存清理失败");
        Json result(cJSON_CreateObject(),cJSON_Delete);cJSON_AddBoolToObject(result.get(),"ok",true);return send(r,result.get());
    }
#endif
    if(!std::strcmp(action,"restore_contacts"))return restore_contacts(r,j.get());
    if(!std::strcmp(action,"callsign")){
        if(!fmo::save_callsign(field(j.get(),"callsign"),&error))return fail(r,error.c_str());
        return status(r);
    }
    if(!std::strcmp(action,"check_crl"))return refresh_crls(r);
    if(!std::strcmp(action,"sentinel")){
        const auto *be=cJSON_GetObjectItemCaseSensitive(j.get(),"boot_enabled");
        if(!cJSON_IsBool(be))return fail(r,"后台守听参数无效");
        if(!fmo::set_sentinel_boot_enabled(cJSON_IsTrue(be)))return fail(r,"后台守听设置保存失败");
        return status(r);
    }
    if(!std::strcmp(action,"sentinel_wake")){
        const auto *en=cJSON_GetObjectItemCaseSensitive(j.get(),"enabled");
        if(!cJSON_IsBool(en)||!fmo::set_sentinel_wake_enabled(cJSON_IsTrue(en)))return fail(r,"守听亮屏设置保存失败");
        return status(r);
    }
    if(!std::strcmp(action,"auto_sync")){
        const auto *en=cJSON_GetObjectItemCaseSensitive(j.get(),"enabled");
        if(!cJSON_IsBool(en)||!fmo::set_auto_sync_enabled(cJSON_IsTrue(en)))return fail(r,"自动同步设置保存失败");
        return status(r);
    }
    if(!std::strcmp(action,"compat")){
        const auto *en=cJSON_GetObjectItemCaseSensitive(j.get(),"enabled");
        if(!cJSON_IsBool(en))return fail(r,"兼容模式参数无效");
        if(!fmo::set_compat_tx_enabled(cJSON_IsTrue(en)))return fail(r,"兼容模式设置保存失败");
        return status(r);
    }
    if(!std::strcmp(action,"aprs")){
        fmo::BroadcastConfig c;const auto *enabled=cJSON_GetObjectItemCaseSensitive(j.get(),"enabled"),*legacy=cJSON_GetObjectItemCaseSensitive(j.get(),"legacy_beacon"),*ssid=cJSON_GetObjectItemCaseSensitive(j.get(),"ssid"),*height=cJSON_GetObjectItemCaseSensitive(j.get(),"antenna_height");
        const char *grid=field(j.get(),"grid"),*freq=field(j.get(),"frequency"),*rig=field(j.get(),"rig"),*ant=field(j.get(),"antenna");
        if(!cJSON_IsBool(enabled)||!cJSON_IsBool(legacy)||!cJSON_IsNumber(ssid)||ssid->valuedouble<0||ssid->valuedouble>15||ssid->valuedouble!=ssid->valueint||!cJSON_IsNumber(height)||height->valuedouble<0||height->valuedouble>999||height->valuedouble!=height->valueint||!grid||std::strlen(grid)>8||!freq||std::strlen(freq)>15||!rig||std::strlen(rig)>24||!ant||std::strlen(ant)>24)return fail(r,"APRS参数无效");
        c.enabled=cJSON_IsTrue(enabled);c.legacy_beacon=cJSON_IsTrue(legacy);c.ssid=ssid->valueint;c.antenna_height=height->valueint;
        std::strcpy(c.grid,grid);std::strcpy(c.frequency,freq);std::strcpy(c.rig,rig);std::strcpy(c.antenna,ant);
        if(!fmo::broadcast_config_valid(c))return fail(r,"请检查4/6/8位网格、100至1300MHz频率及无逗号的设备/天线信息");
        if(!fmo::save_broadcast_config(c))return fail(r,"APRS设置保存失败，原设置未确认更改");
    }else if(!std::strcmp(action,"init")){if(!fmo::create_identity(&error))return fail(r,error.c_str());}
    else if(!std::strcmp(action,"import_legacy")){
        if(!fmo::import_legacy_identity(&error))return fail(r,error.c_str());
    }else if(!std::strcmp(action,"stamp")){
        const char *style_id=field(j.get(),"style_id"),*color=field(j.get(),"color"),*label=field(j.get(),"label");
        if(!style_id||!fmo::stamp_style_valid(style_id)||!color||std::strlen(color)!=7||color[0]!='#'||!label||!fmo::stamp_label_valid(label))return fail(r,"印章样式、颜色或铭文参数无效");
        uint32_t rgb=0;
        for(unsigned i=1;i<7;++i){
            const char c=color[i];
            unsigned v=(c>='0'&&c<='9')?c-'0':(c>='A'&&c<='F')?10+c-'A':(c>='a'&&c<='f')?10+c-'a':16;
            if(v>=16)return fail(r,"印章颜色格式应为 #RRGGBB");
            rgb=(rgb<<4)|v;
        }
        fmo::StampConfig cfg{};
        if(fmo::load_stamp_config(&cfg)==fmo::StampLoad::Unavailable)return fail(r,"印章配置暂不可读，未覆盖原配置");
        if(fmo::stamp_is_custom_style(style_id)&&!cfg.custom_present)return fail(r,"尚未上传定制印章图案，请先上传图片");
        std::strcpy(cfg.style_id,style_id);cfg.color_rgb=rgb;std::strcpy(cfg.label,label);
        if(!fmo::save_stamp_config(cfg))return fail(r,"印章配置保存失败，请重试");
    }else if(!std::strcmp(action,"import")){
        const char *cert=field(j.get(),"certificate");if(!cert||std::strlen(cert)>16384)return fail(r,"证书数据无效");
        std::vector<uint8_t> bytes(12288);size_t n;
        if(!fmo::unbase64(cert,bytes.data(),bytes.size(),&n))return fail(r,"证书编码无效");
        if(!fmo::import_certificate(bytes.data(),n,&error))return fail(r,error.c_str());
    }else if(!std::strcmp(action,"beep")){
        const auto *en=cJSON_GetObjectItemCaseSensitive(j.get(),"enabled"),*uc=cJSON_GetObjectItemCaseSensitive(j.get(),"use_custom");
        if(!cJSON_IsBool(en)||(uc&&!cJSON_IsBool(uc)))return fail(r,"结束信令音参数无效");
        fmo::BeepConfig cfg{};
        if(fmo::load_beep_config(&cfg)==fmo::BeepLoad::Unavailable)return fail(r,"信令音配置暂不可读，未覆盖原配置");
        cfg.enabled=cJSON_IsTrue(en);
        if(uc){
            const bool want_custom=cJSON_IsTrue(uc);
            if(want_custom&&!cfg.custom_present)return fail(r,"尚未下载自定义信令音，请先下载");
            cfg.use_custom=want_custom;
        }
        if(!fmo::save_beep_config(cfg))return fail(r,"信令音配置保存失败，请重试");
    }else if(!std::strcmp(action,"select_builtin_relay")){
        if(!fmo::clear_relay(&error))return fail(r,error.c_str());
    }else if(!std::strcmp(action,"select_relay")){
        const auto *uid=cJSON_GetObjectItemCaseSensitive(j.get(),"uid");
        if(!cJSON_IsNumber(uid)||uid->valuedouble<1||uid->valuedouble>UINT32_MAX||uid->valuedouble!=static_cast<uint32_t>(uid->valuedouble))return fail(r,"服务器选择无效");
        fmo::RelayList list;fmo::load_relay_cache(&list,time(nullptr));const int index=list.find(uid->valuedouble);
        if(index<0)return fail(r,"服务器信息已过期，请回到设备FMO重新获取");
        if(!fmo::save_relay(list.relays[index],&error))return fail(r,error.c_str());
    }else if(!std::strcmp(action,"relay")){
        fmo::Relay relay{};const char *host=field(j.get(),"host"),*call=field(j.get(),"callsign"),*fp=field(j.get(),"fingerprint");
        const auto *uid=cJSON_GetObjectItemCaseSensitive(j.get(),"uid"),*port=cJSON_GetObjectItemCaseSensitive(j.get(),"port");size_t n;
        if(!host||!call||!fp||std::strlen(host)>=sizeof(relay.host)||std::strlen(call)>12||!cJSON_IsNumber(uid)||uid->valuedouble<1||uid->valuedouble>UINT32_MAX||uid->valuedouble!=static_cast<uint32_t>(uid->valuedouble)||!cJSON_IsNumber(port)||port->valuedouble<1||port->valuedouble>65535||port->valuedouble!=port->valueint||!fmo::unbase64(fp,relay.fingerprint,32,&n)||n!=32)return fail(r,"中继参数无效");
        std::strcpy(relay.host,host);std::strcpy(relay.callsign,call);relay.uid=uid->valuedouble;relay.port=port->valueint;
        if(!fmo::save_relay(relay,&error))return fail(r,error.c_str());
    }else return fail(r,"不支持的FMO操作");
    return status(r);
}
esp_err_t fmo_http_ca(httpd_req_t *r){
    Busy scope;
    if(!scope.acquired)return ca_fail(r,"FMO后台任务进行中，请稍后重试");
#ifdef ESP_PLATFORM
    Operation op;if(!op.ready)return ca_fail(r,"正在通联，请待频道空闲后重试");
#endif
    // Includes the optional 10-second clock bootstrap. Individual network
    // calls time out after 12 seconds, within the phone's 90-second budget.
    const int64_t deadline=esp_timer_get_time()+70000000;
    if(!WifiManager::GetInstance().HasStationIp())return ca_fail(r,"设备尚未连接可上网的Wi-Fi，请先连接路由器后再申请证书","wifi_required");
    const bool apply=r->method==HTTP_POST;
    if(apply&&(r->content_len<=0||r->content_len>196608))return ca_fail(r,"申请图片或数据过大，请重新压缩");
    if(const char *clock_error=ensure_ca_clock())return ca_fail(r,clock_error);
    // Read validity/fingerprint only after time is ready, including a clock
    // update that raced with this request's arrival.
    std::string pub,error;fmo::Credential credential;fmo::public_identity(&pub,&credential,&error);
    if(pub.empty())return ca_fail(r,"请先初始化FMO身份");
    std::string url="https://fmo.simy.live/ca/";
    url+=apply?"apply":"status?pk="+pub;
    if(!apply&&credential.uid)url+="&fp="+fmo::base64url(credential.fingerprint,32);
    if(!apply){char call[13]{};if(fmo::load_callsign(call))url+="&call="+std::string(call);}
    esp_http_client_config_t config{};config.url=url.c_str();config.method=apply?HTTP_METHOD_POST:HTTP_METHOD_GET;config.crt_bundle_attach=esp_crt_bundle_attach;config.timeout_ms=12000;config.buffer_size=512;config.buffer_size_tx=512;config.disable_auto_redirect=true;
    auto client=esp_http_client_init(&config);if(!client)return ca_fail(r,"签发连接内存不足，请稍后再试");
    struct Close {esp_http_client_handle_t c;~Close(){esp_http_client_cleanup(c);}} close{client};
    esp_http_client_set_header(client,"Content-Type","application/json");
    if(esp_http_client_open(client,apply?r->content_len:0)!=ESP_OK)return ca_fail(r,"无法连接签发服务，请检查网络和设备时间");
    if(apply)if(const char *upload_error=forward_photo(r,client,deadline))return ca_fail(r,upload_error);
    if(esp_timer_get_time()>deadline)return ca_fail(r,"签发请求超时，请重试");
    if(esp_http_client_fetch_headers(client)<0)return ca_fail(r,"签发服务没有返回有效响应");
    std::vector<char> response(17000,0);size_t used=0;
    for(;;){if(esp_timer_get_time()>deadline)return ca_fail(r,"签发服务响应超时");int n=esp_http_client_read(client,response.data()+used,response.size()-1-used);if(n<0)return ca_fail(r,"签发服务响应中断");if(!n)break;used+=n;if(used==response.size()-1)return ca_fail(r,"证书服务响应过大，未导入");}
    if(!esp_http_client_is_complete_data_received(client))return ca_fail(r,"签发服务响应不完整");
    const int code=esp_http_client_get_status_code(client);
    // Forward JSON as data. Never execute remote text or follow redirects to another service.
    if(code<200||code>=300)return ca_fail(r,"签发服务拒绝或暂不可用，请稍后查询申请状态");
    httpd_resp_set_type(r,"application/json");httpd_resp_set_hdr(r,"Cache-Control","no-store");return httpd_resp_send(r,response.data(),used);
}
esp_err_t fmo_http_stamp(httpd_req_t *r){
    if(r->method==HTTP_GET){
        fmo::StampConfig cfg{};const auto loaded=fmo::load_stamp_config(&cfg);
        char query[96]{},raw_flag[8]{};
        if(httpd_req_get_url_query_str(r,query,sizeof(query))==ESP_OK&&httpd_query_key_value(query,"raw",raw_flag,sizeof(raw_flag))==ESP_OK&&!std::strcmp(raw_flag,"1")){
            if(loaded!=fmo::StampLoad::Ready||!cfg.custom_present)return fail(r,"尚未保存定制印章图案");
            std::unique_ptr<uint8_t[]> pixels(new(std::nothrow) uint8_t[fmo::kStampPixelBytes]);
            if(!pixels)return fail(r,"读取印章内存不足");
            if(fmo::load_custom_stamp_image(cfg,pixels.get())!=fmo::StampLoad::Ready)return fail(r,"定制印章文件不可读");
            httpd_resp_set_type(r,"application/octet-stream");httpd_resp_set_hdr(r,"Cache-Control","no-store");
            return httpd_resp_send(r,reinterpret_cast<const char *>(pixels.get()),fmo::kStampPixelBytes);
        }
        Json j(cJSON_CreateObject(),cJSON_Delete);
        char hex[8];std::snprintf(hex,sizeof(hex),"#%06lX",static_cast<unsigned long>(cfg.color_rgb&0xFFFFFFu));
        cJSON_AddBoolToObject(j.get(),"available",loaded!=fmo::StampLoad::Unavailable);
        cJSON_AddStringToObject(j.get(),"style_id",cfg.style_id);
        cJSON_AddStringToObject(j.get(),"color",hex);
        cJSON_AddStringToObject(j.get(),"label",cfg.label);
        cJSON_AddBoolToObject(j.get(),"custom_present",cfg.custom_present);
        cJSON_AddNumberToObject(j.get(),"width",fmo::kStampWidth);
        cJSON_AddNumberToObject(j.get(),"height",fmo::kStampHeight);
        cJSON_AddNumberToObject(j.get(),"bytes",fmo::kStampPixelBytes);
        return send(r,j.get());
    }
    Busy scope;
    if(!scope.acquired)return fail(r,"FMO后台任务进行中，请稍后重试");
#ifdef ESP_PLATFORM
    Operation op;if(!op.ready)return fail(r,"正在通联，请待频道空闲后重试");
#endif
    if(r->method==HTTP_DELETE){
        fmo::StampConfig cfg{};
        if(!fmo::clear_custom_stamp_image(&cfg))return fail(r,"清除定制印章失败，原数据未确认改动");
        return status(r);
    }
    if(r->content_len!=static_cast<int>(fmo::kStampPixelBytes))return fail(r,"定制印章点阵长度无效（应为 96×96 4位灰度 4608 字节）");
    std::unique_ptr<uint8_t[]> pixels(new(std::nothrow) uint8_t[fmo::kStampPixelBytes]);
    if(!pixels)return fail(r,"印章上传内存不足");
    size_t received=0;
    const int64_t deadline=esp_timer_get_time()+60000000;
    while(received<fmo::kStampPixelBytes){
        if(esp_timer_get_time()>deadline)return fail(r,"定制印章上传超时，请重试");
        const int n=httpd_req_recv(r,reinterpret_cast<char *>(pixels.get()+received),std::min<size_t>(512,fmo::kStampPixelBytes-received));
        if(n<=0)return fail(r,"定制印章上传中断，请重试");
        received+=n;
    }
    if(!fmo::stamp_pixels_nonempty(pixels.get()))return fail(r,"印章图案几乎为空白，请调整去底阈值或更换高对比度图案");
    fmo::StampConfig cfg{};
    if(fmo::load_stamp_config(&cfg)==fmo::StampLoad::Unavailable)return fail(r,"印章配置不可读，未覆盖原数据");
    if(!fmo::save_custom_stamp_image(pixels.get(),&cfg,true))return fail(r,"定制印章保存未确认，请检查存储后重试");
    return status(r);
}
esp_err_t fmo_http_beep(httpd_req_t *r){
    if(r->method==HTTP_GET){
        fmo::BeepConfig cfg{};const auto loaded=fmo::load_beep_config(&cfg);
        Json j(cJSON_CreateObject(),cJSON_Delete);
        cJSON_AddBoolToObject(j.get(),"available",loaded!=fmo::BeepLoad::Unavailable);
        cJSON_AddBoolToObject(j.get(),"enabled",cfg.enabled);
        cJSON_AddBoolToObject(j.get(),"use_custom",cfg.use_custom);
        cJSON_AddBoolToObject(j.get(),"custom_present",cfg.custom_present);
        cJSON_AddNumberToObject(j.get(),"custom_id",cfg.custom_id);
        cJSON_AddNumberToObject(j.get(),"custom_samples",cfg.custom_samples);
        cJSON_AddNumberToObject(j.get(),"max_bytes",fmo::kBeepMaxFileBytes);
        return send(r,j.get());
    }
    Busy scope;
    if(!scope.acquired)return fail(r,"FMO后台任务进行中，请稍后重试");
#ifdef ESP_PLATFORM
    Operation op;if(!op.ready)return fail(r,"正在通联，请待频道空闲后重试");
#endif
    if(r->method==HTTP_DELETE){
        fmo::BeepConfig cfg{};
        if(!fmo::clear_custom_beep(&cfg))return fail(r,"清除自定义信令音失败，原数据未确认改动");
        return status(r);
    }
    if(r->content_len<=0||static_cast<size_t>(r->content_len)>fmo::kBeepMaxFileBytes){
        return fail(r,"信令音文件过大或为空（上限 3 秒 / 48 KB）");
    }
    // Small JSON command: {"action":"catalog"} or {"download_id": N}.
    char ctype[64]{};
    const bool is_json=(httpd_req_get_hdr_value_str(r,"Content-Type",ctype,sizeof(ctype))==ESP_OK&&std::strstr(ctype,"application/json")!=nullptr);
    if(is_json&&r->content_len<=256){
        char body[257]{};size_t at=0;
        while(at<static_cast<size_t>(r->content_len)){
            const int n=httpd_req_recv(r,body+at,r->content_len-at);
            if(n<=0)return fail(r,"信令音请求接收中断");
            at+=n;
        }
        Json j(cJSON_Parse(body),cJSON_Delete);
        const char *act=field(j.get(),"action");
        if(act&&std::strcmp(act,"catalog")==0){
            if(!WifiManager::GetInstance().HasStationIp()){
                return fail(r,"设备尚未连接可上网的Wi-Fi，请先连接路由器后再刷新清单","wifi_required");
            }
            if(heap_caps_get_free_size(MALLOC_CAP_8BIT)<40960){
                return fail(r,"空闲内存不足，请稍后重试");
            }
            esp_http_client_config_t config{};
            config.url="https://fmo.simy.live/fw/beep/list.json";
            config.method=HTTP_METHOD_GET;
            config.crt_bundle_attach=esp_crt_bundle_attach;
            config.disable_auto_redirect=true;
            config.timeout_ms=10000;config.buffer_size=512;config.buffer_size_tx=512;
            auto client=esp_http_client_init(&config);
            if(!client)return fail(r,"清单下载连接内存不足");
            struct Close {esp_http_client_handle_t c;~Close(){if(c)esp_http_client_cleanup(c);}} close{client};
            const int64_t deadline=esp_timer_get_time()+15000000;
            if(esp_http_client_open(client,0)!=ESP_OK)return fail(r,"无法连接云端信令音清单服务");
            const auto length=esp_http_client_fetch_headers(client);
            if(length<0||esp_http_client_get_status_code(client)!=200)return fail(r,"云端信令音清单暂不可用");
            if(length>8192)return fail(r,"云端信令音清单体积异常");
            std::string raw;
            char chunk[512];
            for(;;){
                if(!WifiManager::GetInstance().HasStationIp())return fail(r,"读取清单期间网络断开");
                if(esp_timer_get_time()>deadline)return fail(r,"读取清单超时，请重试");
                const int n=esp_http_client_read(client,chunk,sizeof(chunk));
                if(n<0)return fail(r,"读取清单中断");
                if(n==0)break;
                if(raw.size()+static_cast<size_t>(n)>8192)return fail(r,"云端信令音清单超限");
                raw.append(chunk,static_cast<size_t>(n));
            }
            Json parsed(cJSON_Parse(raw.c_str()),cJSON_Delete);
            if(!cJSON_IsObject(parsed.get()))return fail(r,"云端信令音清单格式异常");
            return send(r,parsed.get());
        }
        const auto *did=cJSON_GetObjectItemCaseSensitive(j.get(),"download_id");
        if(!cJSON_IsNumber(did)||did->valuedouble<1||did->valuedouble>255||did->valuedouble!=did->valueint){
            return fail(r,"云端信令音编号无效");
        }
        if(!WifiManager::GetInstance().HasStationIp()){
            return fail(r,"设备尚未连接可上网的Wi-Fi，请先连接路由器后再下载云端信令音","wifi_required");
        }
        if(heap_caps_get_free_size(MALLOC_CAP_8BIT)<45056){
            return fail(r,"空闲内存不足，请稍后重试");
        }
        char url[96];
        std::snprintf(url,sizeof(url),"https://fmo.simy.live/fw/beep/%u.bin",static_cast<unsigned>(did->valueint));
        esp_http_client_config_t config{};
        config.url=url;config.method=HTTP_METHOD_GET;
        config.crt_bundle_attach=esp_crt_bundle_attach;config.disable_auto_redirect=true;
        config.timeout_ms=10000;config.buffer_size=512;config.buffer_size_tx=512;
        auto client=esp_http_client_init(&config);
        if(!client)return fail(r,"信令音下载连接内存不足");
        struct Close {esp_http_client_handle_t c;~Close(){if(c)esp_http_client_cleanup(c);}} close{client};
        const int64_t deadline=esp_timer_get_time()+25000000;
        if(esp_http_client_open(client,0)!=ESP_OK)return fail(r,"无法连接信令音服务器");
        const auto length=esp_http_client_fetch_headers(client);
        if(length<=0||esp_http_client_get_status_code(client)!=200)return fail(r,"云端信令音不存在或暂不可用");
        if(static_cast<size_t>(length)>fmo::kBeepMaxFileBytes)return fail(r,"云端信令音超过3秒上限");
        struct HttpReadCtx {
            esp_http_client_handle_t c;
            int64_t deadline;
            const char *err;
        } ctx{client,deadline,nullptr};
        auto read_http=[](void *p,uint8_t *buf,size_t max_len)->int{
            auto *x=static_cast<HttpReadCtx *>(p);
            if(!WifiManager::GetInstance().HasStationIp()){x->err="下载期间网络断开";return -1;}
            if(esp_timer_get_time()>x->deadline){x->err="信令音下载超时，请重试";return -1;}
            const int n=esp_http_client_read(x->c,reinterpret_cast<char *>(buf),max_len);
            if(n<=0){x->err="信令音下载中断";return -1;}
            return n;
        };
        fmo::BeepConfig cfg{};
        const bool saved=fmo::save_custom_beep_stream(static_cast<size_t>(length),
                                                      static_cast<uint8_t>(did->valueint),
                                                      read_http,&ctx,&cfg,true);
        const bool complete=saved&&esp_http_client_is_complete_data_received(client);
        esp_http_client_cleanup(client);
        close.c=nullptr;
        if(!saved)return fail(r,ctx.err?ctx.err:"云端信令音校验或写入失败，请重试");
        if(!complete)return fail(r,"信令音下载不完整");
        return status(r);
    }
    // Raw FBEP binary upload directly from phone browser (512B streaming, zero 48KB heap peak).
    struct ReqReadCtx {
        httpd_req_t *req;
        int64_t deadline;
        const char *err;
    } ctx{r,esp_timer_get_time()+60000000,nullptr};
    auto read_req=[](void *p,uint8_t *buf,size_t max_len)->int{
        auto *x=static_cast<ReqReadCtx *>(p);
        if(esp_timer_get_time()>x->deadline){x->err="信令音上传超时，请重试";return -1;}
        const int n=httpd_req_recv(x->req,reinterpret_cast<char *>(buf),max_len);
        if(n<=0){x->err="信令音上传中断，请重试";return -1;}
        return n;
    };
    fmo::BeepConfig cfg{};
    if(!fmo::save_custom_beep_stream(static_cast<size_t>(r->content_len),0,read_req,&ctx,&cfg,true)){
        return fail(r,ctx.err?ctx.err:"信令音格式(FBEP)校验失败或写入未确认");
    }
    return status(r);
}

#ifdef ESP_PLATFORM
extern const char fmo_setup_page_start[] asm("_binary_fmo_setup_html_gz_start");
extern const char fmo_setup_page_end[] asm("_binary_fmo_setup_html_gz_end");

namespace {
httpd_handle_t s_lan_server = nullptr;
std::atomic<uint32_t> s_lan_token{0};
bool s_lan_roll=false;

bool lan_token_ok(httpd_req_t *req) {
    const uint32_t expected = s_lan_token.load(std::memory_order_acquire);
    if (!expected || !req) return false;
    char expect_str[16];
    std::snprintf(expect_str, sizeof(expect_str), "%lu", static_cast<unsigned long>(expected));
    char query[128]{};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[24]{};
        if (httpd_query_key_value(query, "t", val, sizeof(val)) == ESP_OK &&
            std::strcmp(val, expect_str) == 0) {
            return true;
        }
    }
    char cookie[192]{};
    if (httpd_req_get_hdr_value_str(req, "Cookie", cookie, sizeof(cookie)) == ESP_OK) {
        const char *p = std::strstr(cookie, "pt=");
        if (p) {
            p += 3;
            size_t len = 0;
            while (p[len] >= '0' && p[len] <= '9' && len < 15) ++len;
            if (len == std::strlen(expect_str) && std::memcmp(p, expect_str, len) == 0) {
                return true;
            }
        }
    }
    return false;
}

bool token_ok_any(httpd_req_t *req) {
    if (s_lan_server) return lan_token_ok(req);
    return fmo_http_token_ok(req);
}

esp_err_t send_unauthorized(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, max-age=0");
    httpd_resp_set_status(req, "401 Unauthorized");
    return httpd_resp_sendstr(req, "{\"error\":\"unauthorized\"}");
}
esp_err_t handler_fmo_page(httpd_req_t *req) {
    char cookie_hdr[64]{};
    if (s_lan_server) {
        if (!lan_token_ok(req)) {
            httpd_resp_set_type(req, "text/plain; charset=utf-8");
            httpd_resp_set_status(req, "403 Forbidden");
            return httpd_resp_sendstr(req, "请扫描设备屏幕上的二维码打开 FMO 配置页。");
        }
        std::snprintf(cookie_hdr, sizeof(cookie_hdr), "pt=%lu; Path=/; SameSite=Strict",
                      static_cast<unsigned long>(s_lan_token.load(std::memory_order_acquire)));
        httpd_resp_set_hdr(req, "Set-Cookie", cookie_hdr);
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, max-age=0");
    return httpd_resp_send(req, fmo_setup_page_start, fmo_setup_page_end - fmo_setup_page_start);
}
esp_err_t handler_lan_setup(httpd_req_t *req) {
    if (!lan_token_ok(req)) return send_unauthorized(req);
    auto &wifi = WifiManager::GetInstance();
    const bool online = wifi.HasStationIp();
    const std::string ip = wifi.GetIpAddress();
    const std::string ssid = wifi.GetSsid();
    Json j(cJSON_CreateObject(), cJSON_Delete);
    cJSON_AddBoolToObject(j.get(), "lan_mode", true);
    cJSON_AddBoolToObject(j.get(), "saved_network", true);
    cJSON_AddBoolToObject(j.get(), "sta_connected", online);
    cJSON_AddStringToObject(j.get(), "state", online ? "connected" : "disconnected");
    cJSON_AddStringToObject(j.get(), "sta_ssid", ssid.c_str());
    cJSON_AddStringToObject(j.get(), "ip", ip.c_str());
    return send(req, j.get());
}
esp_err_t handler_lan_time(httpd_req_t *req) {
    if (!lan_token_ok(req)) return send_unauthorized(req);
    if (req->content_len <= 0 || req->content_len > 256) return fail(req, "invalid_time");
    char body[257]{};
    size_t at = 0;
    while (at < static_cast<size_t>(req->content_len)) {
        const int n = httpd_req_recv(req, body + at, req->content_len - at);
        if (n <= 0) return fail(req, "read_failed");
        at += static_cast<size_t>(n);
    }
    Json j(cJSON_Parse(body), cJSON_Delete);
    const auto *ep = cJSON_GetObjectItemCaseSensitive(j.get(), "epoch");
    if (cJSON_IsNumber(ep) && ep->valuedouble >= 1700000000.0 && ep->valuedouble < 4102444800.0) {
        if (!fmo_clock_valid()) {
            timeval tv{};
            tv.tv_sec = static_cast<time_t>(ep->valuedouble);
            settimeofday(&tv, nullptr);
        }
    }
    Json ok(cJSON_CreateObject(), cJSON_Delete);
    cJSON_AddBoolToObject(ok.get(), "ok", true);
    return send(req, ok.get());
}
esp_err_t auth_fmo_settings(httpd_req_t *req) {
    if (!token_ok_any(req)) return send_unauthorized(req);
    const auto err = fmo_http_settings(req);
    ESP_LOGI("fmo_http", "/api/fmo done (err=%d stack_hwm=%u free=%u)",
             (int)err, (unsigned)uxTaskGetStackHighWaterMark(nullptr), (unsigned)esp_get_free_heap_size());
    return err;
}
esp_err_t auth_restore_status(httpd_req_t *req){
    return token_ok_any(req)?restore_status(req):send_unauthorized(req);
}
esp_err_t auth_fmo_ca(httpd_req_t *req) {
    return token_ok_any(req) ? fmo_http_ca(req) : send_unauthorized(req);
}
esp_err_t auth_fmo_stamp(httpd_req_t *req) {
    return token_ok_any(req) ? fmo_http_stamp(req) : send_unauthorized(req);
}
esp_err_t auth_fmo_beep(httpd_req_t *req) {
    return token_ok_any(req) ? fmo_http_beep(req) : send_unauthorized(req);
}
esp_err_t handler_dump(httpd_req_t *req){
    if(!token_ok_any(req))return send_unauthorized(req);
    Busy scope;if(!scope.acquired)return fail(req,"设备正在处理另一项操作");
    Operation op;if(!op.ready)return fail(req,"正在通联，请待频道空闲后重试");
    char query[256]{},what[8]{},call[13]{};
    if(httpd_req_get_url_query_str(req,query,sizeof(query))!=ESP_OK||
       httpd_query_key_value(query,"what",what,sizeof(what))!=ESP_OK||
       (std::strcmp(what,"qso")&&std::strcmp(what,"style")))return fail(req,"what 必须为 qso 或 style");
    fmo::load_callsign(call);
    std::string pk,error;fmo::Credential identity;uint8_t key[32];size_t n=0;
    fmo::public_identity(&pk,&identity,&error);
    std::string encoded;
    if(!pk.empty()&&fmo::unbase64(pk.c_str(),key,sizeof(key),&n)&&n==32){
        const char hex[]="0123456789abcdef";
        for(unsigned char c:key){encoded+=hex[c>>4];encoded+=hex[c&15];}
    }
    CloudSnapshot archive;
    if(!cloud_snapshot(&archive,what,call,encoded.empty()?nullptr:encoded.c_str()))return fail(req,"章册不可读或临时存储不足");
    httpd_resp_set_type(req,"application/json");httpd_resp_set_hdr(req,"Cache-Control","no-store");
    char chunk[512];
    for(size_t sent=0;sent<archive.size;){
        const size_t amount=std::min(sizeof(chunk),archive.size-sent);
        if(std::fread(chunk,1,amount,archive.file)!=amount)return ESP_FAIL;
        const auto result=httpd_resp_send_chunk(req,chunk,amount);if(result!=ESP_OK)return result;
        sent+=amount;
    }
    return httpd_resp_send_chunk(req,nullptr,0);
}
esp_err_t handler_admin_ticket(httpd_req_t *req){
    if(!token_ok_any(req))return send_unauthorized(req);
    Busy scope;if(!scope.acquired)return fail(req,"FMO后台任务进行中");
    std::string pk,ticket,error;fmo::Credential identity;
    const uint32_t now=time(nullptr);
    if(fmo::public_identity(&pk,&identity,&error)&&fmo::revocation_state(identity,now)==fmo::RevocationState::Revoked)return fail(req,"设备证书已吊销");
    if(!fmo::make_roll_ticket(now,&ticket,&error))return fail(req,error.c_str());
    Json j(cJSON_CreateObject(),cJSON_Delete);cJSON_AddStringToObject(j.get(),"ticket",ticket.c_str());return send(req,j.get());
}
esp_err_t handler_mute(httpd_req_t *req){
    if(!token_ok_any(req))return send_unauthorized(req);
    if(req->method==HTTP_POST){
        if(req->content_len<=0||req->content_len>128)return fail(req,"静音操作长度无效");
        char body[129]{};size_t p=0;while(p<static_cast<size_t>(req->content_len)){int n=httpd_req_recv(req,body+p,req->content_len-p);if(n<=0)return fail(req,"静音操作接收中断");p+=n;}
        Json j(cJSON_Parse(body),cJSON_Delete);const char *call=field(j.get(),"call"),*op=field(j.get(),"op");
        if(!fmo::cloud_call_valid(call)||!op||(std::strcmp(op,"add")&&std::strcmp(op,"del")))return fail(req,"静音呼号或操作无效");
        if(!fmo::roll_mute_request(call,!std::strcmp(op,"del")))return fail(req,"通联未连接或管理操作正在进行");
        Json reply(cJSON_CreateObject(),cJSON_Delete);cJSON_AddBoolToObject(reply.get(),"ok",true);cJSON_AddStringToObject(reply.get(),"status","pending");return send(req,reply.get());
    }
    char calls[32][13]{};int state=0;const unsigned count=fmo::roll_mutes(calls,&state);
    Json j(cJSON_CreateObject(),cJSON_Delete);auto *items=cJSON_AddArrayToObject(j.get(),"items");
    for(unsigned i=0;i<count;++i){auto *v=cJSON_CreateObject();cJSON_AddItemToArray(items,v);cJSON_AddStringToObject(v,"call",calls[i]);}
    cJSON_AddStringToObject(j.get(),"status",state==1?"pending":state==2?"queued":state==3?"confirmed":state==-2?"timeout":state<0?"failed":"idle");return send(req,j.get());
}
esp_err_t handler_roll_page(httpd_req_t *req){
    if(!token_ok_any(req))return send_unauthorized(req);
    if(s_lan_server){
        char cookie[64]{};
        std::snprintf(cookie,sizeof(cookie),"pt=%lu; Path=/; SameSite=Strict",
                      static_cast<unsigned long>(s_lan_token.load()));
        httpd_resp_set_hdr(req,"Set-Cookie",cookie);
    }
    httpd_resp_set_type(req,"text/html; charset=utf-8");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    return httpd_resp_sendstr(req,R"HTML(<!doctype html><html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>FMO 点名</title><style>body{font:16px system-ui;margin:24px;background:#151c24;color:#e7edf3}button{padding:10px;border:0;border-radius:8px}table{width:100%;border-collapse:collapse;margin-top:20px}td,th{padding:12px 6px;text-align:left;border-bottom:1px solid #364452}small{color:#aec0d2}</style><h1>FMO 实时点名</h1><p id="state">连接设备…</p><small>记录设备实际播放的语音。呼号和设备资料来自频道广播。</small><p><button id="clear">清空当前列表</button> <button id="export">导出 CSV</button></p><table><thead><tr><th>呼号</th><th>最后抄收</th><th>次数</th><th>频率 / 设备 / 天线</th></tr></thead><tbody id="rows"></tbody></table><script>
(()=>{let seq=0,records=new Map();const $=x=>document.getElementById(x);
const controls=document.createElement('p'),call=document.createElement('input'),info=document.createElement('small');call.placeholder='管理呼号';call.maxLength=12;controls.append(call);
for(const [text,op] of [['静音','add'],['解除静音','del']]){const b=document.createElement('button');b.textContent=text;b.onclick=async()=>{try{const c=call.value.trim().toUpperCase();if(!/^[A-Z0-9/-]{2,12}$/.test(c))throw Error('请输入有效呼号');const r=await fetch('/api/mute',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({call:c,op})});const j=await r.json();if(!r.ok)throw Error(j.error||'管理操作失败');info.textContent='管理操作待发送；服务器权限决定是否生效'}catch(e){info.textContent=e.message}};controls.append(b)}
const ticket=document.createElement('button');ticket.textContent='生成管理票据';ticket.onclick=async()=>{try{const r=await fetch('/api/admin_ticket',{cache:'no-store'}),j=await r.json();if(!r.ok)throw Error(j.error||'签名失败');const box=document.createElement('textarea');box.readOnly=true;box.value=j.ticket;box.style.width='100%';controls.append(box);ticket.disabled=true;info.textContent='已生成当前设备签名票据'}catch(e){info.textContent=e.message}};controls.append(ticket,info);$('rows').closest('table').before(controls);
function paint(){const body=$('rows');body.replaceChildren();for(const v of [...records.values()].sort((a,b)=>b.t-a.t)){const row=document.createElement('tr');for(const text of [v.c,new Date(v.t*1000).toLocaleTimeString(),String(v.n),[v.f,v.r,v.a].filter(Boolean).join(' / ')]){const cell=document.createElement('td');cell.textContent=text;row.appendChild(cell)}body.appendChild(row)}}
let pollTimer=0,polling=false,pollDelay=1000;
async function poll(){if(document.hidden||polling)return;polling=true;try{const r=await fetch('/api/roll?since='+seq,{cache:'no-store'});if(!r.ok)throw Error('HTTP '+r.status);const j=await r.json();if(j.lost)$('state').textContent='事件缓存已更新，部分旧记录未抄收';else $('state').textContent='正在监听 · '+new Date(j.now*1000).toLocaleTimeString();for(const e of j.evt||[]){const v=records.get(e.c)||{c:e.c,n:0};Object.assign(v,e,{n:v.n+1});records.set(e.c,v)}seq=j.seq;pollDelay=(j.evt||[]).length?1000:Math.min(5000,pollDelay+1000);paint()}catch(e){$('state').textContent='设备连接中断，正在重试';pollDelay=Math.min(15000,pollDelay*2)}finally{polling=false;if(!document.hidden)pollTimer=setTimeout(poll,pollDelay)}}
document.addEventListener('visibilitychange',()=>{clearTimeout(pollTimer);if(!document.hidden){pollDelay=1000;poll()}});
$('clear').onclick=()=>{records.clear();paint()};$('export').onclick=()=>{const quote=x=>'"'+String(x||'').replaceAll('"','""')+'"';const text='\ufeff呼号,最后抄收,次数,频率,设备,天线\n'+[...records.values()].map(v=>[v.c,new Date(v.t*1000).toISOString(),v.n,v.f,v.r,v.a].map(quote).join(',')).join('\n');const u=URL.createObjectURL(new Blob([text],{type:'text/csv;charset=utf-8'}));const a=document.createElement('a');a.href=u;a.download='fmo-roll.csv';a.click();setTimeout(()=>URL.revokeObjectURL(u),1000)};poll()})();
</script></html>)HTML");
}
esp_err_t handler_roll_events(httpd_req_t *req){
    if(!token_ok_any(req))return send_unauthorized(req);
    char query[128]{},value[16]{};uint32_t since=0;
    if(httpd_req_get_url_query_str(req,query,sizeof(query))==ESP_OK&&
       httpd_query_key_value(query,"since",value,sizeof(value))==ESP_OK){
        char *end=nullptr;const auto n=std::strtoull(value,&end,10);
        if(!*value||*end||n>UINT32_MAX)return fail(req,"无效的点名游标");
        since=static_cast<uint32_t>(n);
    }
    std::unique_ptr<fmo::RollEvent[]> events(new(std::nothrow) fmo::RollEvent[24]);
    if(!events)return fail(req,"点名内存不足");
    uint32_t sequence=0;bool lost=false;
    const unsigned count=fmo::roll_snapshot(since,events.get(),24,&sequence,&lost);
    Json j(cJSON_CreateObject(),cJSON_Delete);if(!j)return fail(req,"点名内存不足");
    cJSON_AddNumberToObject(j.get(),"now",time(nullptr));cJSON_AddNumberToObject(j.get(),"seq",sequence);
    cJSON_AddBoolToObject(j.get(),"lost",lost);auto *list=cJSON_AddArrayToObject(j.get(),"evt");
    for(unsigned i=0;i<count;++i){
        const auto &e=events[i];auto *item=cJSON_CreateObject();cJSON_AddItemToArray(list,item);
        cJSON_AddNumberToObject(item,"s",e.sequence);cJSON_AddStringToObject(item,"c",e.callsign);
        cJSON_AddNumberToObject(item,"t",e.utc);cJSON_AddStringToObject(item,"f",e.frequency);
        cJSON_AddStringToObject(item,"r",e.rig);cJSON_AddStringToObject(item,"a",e.antenna);
    }
    return send(req,j.get());
}
} // namespace

bool fmo_http_register(httpd_handle_t server) {
    if (!server) return false;
    const httpd_uri_t routes[] = {
        {"/fmo", HTTP_GET, handler_fmo_page, nullptr},
        {"/api/fmo", HTTP_GET, auth_fmo_settings, nullptr},
        {"/api/fmo", HTTP_POST, auth_fmo_settings, nullptr},
        {"/api/restore/status", HTTP_GET, auth_restore_status, nullptr},
        {"/api/fmo/ca", HTTP_GET, auth_fmo_ca, nullptr},
        {"/api/fmo/ca", HTTP_POST, auth_fmo_ca, nullptr},
        {"/api/fmo/stamp", HTTP_GET, auth_fmo_stamp, nullptr},
        {"/api/fmo/stamp", HTTP_POST, auth_fmo_stamp, nullptr},
        {"/api/fmo/stamp", HTTP_DELETE, auth_fmo_stamp, nullptr},
        {"/api/fmo/beep", HTTP_GET, auth_fmo_beep, nullptr},
        {"/api/fmo/beep", HTTP_POST, auth_fmo_beep, nullptr},
        {"/api/fmo/beep", HTTP_DELETE, auth_fmo_beep, nullptr},
        {"/roll", HTTP_GET, handler_roll_page, nullptr},
        {"/api/roll", HTTP_GET, handler_roll_events, nullptr},
        {"/api/dump", HTTP_GET, handler_dump, nullptr},
        {"/api/admin_ticket",HTTP_GET,handler_admin_ticket,nullptr},
        {"/api/mute",HTTP_GET,handler_mute,nullptr},
        {"/api/mute",HTTP_POST,handler_mute,nullptr},
    };
    for (const auto &r : routes) {
        if (httpd_register_uri_handler(server, &r) != ESP_OK) return false;
    }
    return true;
}

bool fmo_http_start_lan(char *url_out, size_t url_cap,bool roll_only) {
    if (s_lan_server) {
        if(s_lan_roll!=roll_only)return false;
        const std::string ip = WifiManager::GetInstance().GetIpAddress();
        if (url_out && url_cap && !ip.empty()) {
            std::snprintf(url_out, url_cap, "http://%s/%s?t=%lu", ip.c_str(),roll_only?"roll":"fmo",
                          static_cast<unsigned long>(s_lan_token.load(std::memory_order_acquire)));
        }
        return true;
    }
    auto &wifi = WifiManager::GetInstance();
    if (!wifi.IsConnected() || !wifi.HasStationIp()) return false;
    const std::string ip = wifi.GetIpAddress();
    if (ip.empty()) return false;

    uint32_t tok = 0;
    esp_fill_random(&tok, sizeof(tok));
    tok &= 0x7fffffffu;
    if (tok == 0) tok = 1;
    s_lan_token.store(tok, std::memory_order_release);

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    // Both servers expose certificate verification and Ed25519 ticket signing.
    config.stack_size = 12288;
    config.max_uri_handlers = 24;
    config.max_open_sockets = 3;
    config.recv_wait_timeout = 5;
    config.send_wait_timeout = 5;
    config.lru_purge_enable = true;

    httpd_handle_t srv = nullptr;
    if (httpd_start(&srv, &config) != ESP_OK || !srv) {
        ESP_LOGW("fmo_http", "LAN httpd_start failed (free=%u)", (unsigned)esp_get_free_heap_size());
        s_lan_token.store(0, std::memory_order_release);
        return false;
    }
    s_lan_server = srv;
    s_lan_roll=roll_only;
    const httpd_uri_t extra_routes[] = {
        {"/", HTTP_GET, handler_fmo_page, nullptr},
        {"/api/setup", HTTP_GET, handler_lan_setup, nullptr},
        {"/api/time", HTTP_POST, handler_lan_time, nullptr},
    };
    bool ok=true;
    if(roll_only){
        const httpd_uri_t routes[]={
            {"/roll",HTTP_GET,handler_roll_page,nullptr},
            {"/api/roll",HTTP_GET,handler_roll_events,nullptr},
            {"/api/admin_ticket",HTTP_GET,handler_admin_ticket,nullptr},
            {"/api/mute",HTTP_GET,handler_mute,nullptr},
            {"/api/mute",HTTP_POST,handler_mute,nullptr}};
        for(const auto &rt:routes)if(httpd_register_uri_handler(srv,&rt)!=ESP_OK)ok=false;
    }else{
        ok=fmo_http_register(srv);
        for (const auto &rt : extra_routes) {
            if (ok && httpd_register_uri_handler(srv, &rt) != ESP_OK) ok = false;
        }
    }
    if (!ok) {
        fmo_http_stop_lan();
        return false;
    }
    if (url_out && url_cap) {
        std::snprintf(url_out, url_cap, "http://%s/%s?t=%lu", ip.c_str(),roll_only?"roll":"fmo",static_cast<unsigned long>(tok));
    }
    if(roll_only)fmo::roll_enable(true);
    ESP_LOGI("fmo_http", "FMO standalone LAN web server started on http://%s/fmo (free=%u)",
             ip.c_str(), (unsigned)esp_get_free_heap_size());
    return true;
}

void fmo_http_stop_lan() {
    if (s_lan_server) {
        httpd_stop(s_lan_server);
        s_lan_server = nullptr;
        ESP_LOGI("fmo_http", "FMO standalone LAN web server stopped (free=%u)", (unsigned)esp_get_free_heap_size());
    }
    s_lan_token.store(0, std::memory_order_release);
    s_lan_roll=false;fmo::roll_enable(false);
}

bool fmo_http_lan_active() {
    return s_lan_server != nullptr;
}
#endif
