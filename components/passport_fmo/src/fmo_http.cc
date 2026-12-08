#include "fmo_http.h"
#include "fmo_store.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "wifi_manager.h"
#include <cJSON.h>
#include <sodium.h>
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
#include "fmo_link_card.h"
#include "fmo_stamp.h"
#include "fmo_beep.h"
#include "fmo_aprs.h"
#include "fmo_roll.h"
#include "fmo_revocation.h"
#include "fmo_crl_store.h"
#include "esp_heap_caps.h"
#include <new>
#include "fmo_host_bridge.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_random.h"
#include "esp_mac.h"
#include <sys/time.h>
#endif
extern const char fmo_root_start[] asm("_binary_passport_root_json_start");
namespace {
std::atomic<bool> busy{false};
struct Busy { Busy(){busy=true;} ~Busy(){busy=false;} };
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
const char *download_fmo_resource(const char *url,uint8_t *data,size_t capacity,size_t *used){
    *used=0;
    const int64_t deadline=esp_timer_get_time()+20000000;
    esp_http_client_config_t config{};config.url=url;config.method=HTTP_METHOD_GET;
    config.crt_bundle_attach=esp_crt_bundle_attach;config.disable_auto_redirect=true;
    config.timeout_ms=5000;config.buffer_size=512;config.buffer_size_tx=512;
    auto client=esp_http_client_init(&config);if(!client)return "下载连接内存不足";
    struct Close {esp_http_client_handle_t c;~Close(){esp_http_client_cleanup(c);}} close{client};
    if(esp_http_client_open(client,0)!=ESP_OK)return "无法连接 FMO 服务";
    if(esp_timer_get_time()>=deadline)return "FMO 下载超时";
    const auto length=esp_http_client_fetch_headers(client);
    if(length<0||esp_http_client_get_status_code(client)!=200)return "FMO 下载服务暂不可用";
    if(length>0&&static_cast<size_t>(length)>=capacity)return "FMO 下载超过大小上限";
    while(*used<capacity){
        if(!WifiManager::GetInstance().HasStationIp())return "FMO 下载期间网络断开";
        if(esp_timer_get_time()>=deadline)return "FMO 下载超时";
        const int n=esp_http_client_read(client,reinterpret_cast<char *>(data+*used),std::min<size_t>(512,capacity-*used));
        if(n<0)return "FMO 下载读取失败";
        if(!n)return esp_http_client_is_complete_data_received(client)?nullptr:"FMO 下载接收不完整";
        *used+=n;
    }
    return "FMO 下载超过大小上限";
}
std::unique_ptr<uint8_t[]> read_cloud_stamp_catalog(){
    std::string url="https://fmo.simy.live/stamp/ids";
    fmo::Credential credential;
    if(fmo::public_identity(nullptr,&credential,nullptr)){
        const char *call=fmo::bare_callsign(credential.callsign);
        const size_t len=std::strlen(call);
        if(len>=3&&len<=8&&std::all_of(call,call+len,[](char c){return (c>='A'&&c<='Z')||(c>='0'&&c<='9');})){
            url+="?call=";
            url+=call;
        }
    }
    constexpr size_t limit=8192;
    std::unique_ptr<uint8_t[]> body(new(std::nothrow) uint8_t[limit+1]);
    if(!body)return {};
    size_t size=0;
    if(download_fmo_resource(url.c_str(),body.get(),limit+1,&size)||!size||size>limit||std::memchr(body.get(),0,size))
        return {};
    body[size]=0;
    return body;
}
bool download_cloud_stamp(const char *id,uint32_t revision,const char *protected_id){
    std::string url="https://fmo.simy.live/stamp/raw/";
    url+=id;
    url+=".bin?v="+std::to_string(revision);
    esp_http_client_config_t config{};
    config.url=url.c_str();config.method=HTTP_METHOD_GET;
    config.crt_bundle_attach=esp_crt_bundle_attach;config.disable_auto_redirect=true;
    config.timeout_ms=5000;config.buffer_size=512;config.buffer_size_tx=512;
    struct Download {esp_http_client_handle_t client;int64_t deadline;};
    Download source{esp_http_client_init(&config),esp_timer_get_time()+20000000};
    if(!source.client)return false;
    struct Close {esp_http_client_handle_t c;~Close(){esp_http_client_cleanup(c);}} close{source.client};
    if(esp_http_client_open(source.client,0)!=ESP_OK)return false;
    const auto length=esp_http_client_fetch_headers(source.client);
    if(length<0||esp_http_client_get_status_code(source.client)!=200)return false;
    const auto size=static_cast<size_t>(length);
    if(size&&size!=fmo::kCloudStampColorBytes&&size!=fmo::kCloudStampMaskBytes)return false;
    const auto read=[](void *ctx,uint8_t *data,size_t capacity){
        const auto &source=*static_cast<const Download *>(ctx);
        if(esp_timer_get_time()>=source.deadline||!WifiManager::GetInstance().HasStationIp())return -1;
        const int n=esp_http_client_read(source.client,reinterpret_cast<char *>(data),capacity);
        return n==0&&!esp_http_client_is_complete_data_received(source.client)?-1:n;
    };
    return fmo::cache_cloud_stamp(id,revision,protected_id,read,&source);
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
esp_err_t refresh_crls(httpd_req_t *r){
    if(!WifiManager::GetInstance().HasStationIp())return fail(r,"设备尚未连接可上网的Wi-Fi，请先连接路由器后再检查吊销列表","wifi_required");
    if(const char *error=ensure_ca_clock())return fail(r,error);
    std::string pub,error;fmo::Credential identity;
    if(!fmo::public_identity(&pub,&identity,&error))return fail(r,"请先取得有效的本机证书");
    static int64_t next_request=0;
    const int64_t now_us=esp_timer_get_time();
    if(now_us<next_request)return fail(r,"吊销查询请间隔15秒");
    next_request=now_us+15000000;
    const size_t min_free=
#ifdef ESP_PLATFORM
        fmo_http_lan_active()?57344u:
#endif
        98304u;
    const size_t min_largest=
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
        return fail(r,"空闲内存不足，请退出音频应用后重试");
    }
    const auto restored=fmo::revocation_restore(identity,fmo_root_start,time(nullptr));
    std::string urls[2];
    {
        Json root(cJSON_Parse(fmo_root_start),cJSON_Delete),inter(cJSON_Parse(identity.intermediate_json.c_str()),cJSON_Delete);
        if(!root||!inter)return fail(r,"吊销查询内存不足");
        if(const char *u=field(cJSON_GetObjectItemCaseSensitive(root.get(),"extensions"),"crl"))urls[0]=u;
        if(const char *u=field(cJSON_GetObjectItemCaseSensitive(inter.get(),"extensions"),"crl"))urls[1]=u;
    }
    Json report(cJSON_CreateObject(),cJSON_Delete);
    if(!report)return fail(r,"吊销查询内存不足");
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
            issue=bytes?download_fmo_resource(url,bytes.get(),32769,&used):"吊销查询内存不足";
#endif
        }
        // TLS is already closed before signature verification allocates CBOR.
        const size_t verify_free=
#ifdef ESP_PLATFORM
            fmo_http_lan_active()?24576u:
#endif
            32768u;
        const size_t verify_largest=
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
    return send(r,report.get());
}
const char *forward_photo(httpd_req_t *r,esp_http_client_handle_t client,int64_t deadline){
    char chunk[1024];size_t sent=0;
    while(sent<static_cast<size_t>(r->content_len)){
        if(esp_timer_get_time()>deadline)return "申请上传超时，请重试";
        const int count=httpd_req_recv(r,chunk,std::min(sizeof(chunk),static_cast<size_t>(r->content_len)-sent));
#ifdef ESP_PLATFORM
        if(count==HTTPD_SOCK_ERR_TIMEOUT)continue;
#endif
        if(count<=0)return "申请上传中断";
        int written=0;
        while(written<count){
            // A slow upstream may consume only a few bytes per write. Check
            // every partial write, rather than once per chunk.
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
    std::string pub,error,expired_fp;fmo::Credential credential;
    const bool ready=fmo::public_identity(&pub,&credential,&error,&expired_fp);
    Json j(cJSON_CreateObject(),cJSON_Delete);cJSON_AddStringToObject(j.get(),"pubkey",pub.c_str());cJSON_AddBoolToObject(j.get(),"ready",ready);cJSON_AddStringToObject(j.get(),"message",error.c_str());
    cJSON_AddBoolToObject(j.get(),"clock_valid",fmo_clock_valid());
    cJSON_AddBoolToObject(j.get(),"sta_connected",WifiManager::GetInstance().HasStationIp());
    if(ready){cJSON_AddStringToObject(j.get(),"callsign",credential.callsign);cJSON_AddNumberToObject(j.get(),"uid",credential.uid);cJSON_AddNumberToObject(j.get(),"expires",credential.expires);}
    if(ready||!expired_fp.empty()){
        const auto fp=ready?fmo::base64url(credential.fingerprint,sizeof(credential.fingerprint)):expired_fp;
        cJSON_AddStringToObject(j.get(),"certificate_fp",fp.c_str());
        cJSON_AddBoolToObject(j.get(),"certificate_expired",!ready);
    }
    {
        std::string legacy_call;uint32_t legacy_uid=0;
        bool public_only=false;
        const bool legacy_ok=!ready&&fmo::legacy_identity_available(&legacy_call,&legacy_uid,&public_only);
        auto *lc=cJSON_AddObjectToObject(j.get(),"legacy_cred");
        cJSON_AddBoolToObject(lc,"available",legacy_ok&&!public_only);
        cJSON_AddBoolToObject(lc,"public_only",legacy_ok&&public_only);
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
#ifdef ESP_PLATFORM
    cJSON_AddBoolToObject(j.get(),"cloud_backup",fmo::cloud_backup_enabled());
    cJSON_AddBoolToObject(j.get(),"link_qso",fmo::link_qso_enabled());
#endif
    cJSON_AddBoolToObject(j.get(),"compat_tx",fmo::compat_tx_enabled());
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
esp_err_t contact_status(httpd_req_t *r,unsigned page,bool include_styles=false){
    Json j(cJSON_CreateObject(),cJSON_Delete);
    auto book=std::make_unique<fmo::ContactBook>();const auto loaded=fmo::load_contact_book(book.get());
    std::unique_ptr<fmo::PeerStamps> psty(new(std::nothrow) fmo::PeerStamps);
    const auto style_state=psty?fmo::load_peer_stamps(psty.get()):fmo::StampLoad::Unavailable;
    const bool has_psty=style_state==fmo::StampLoad::Ready;
    cJSON_AddBoolToObject(j.get(),"contacts_available",loaded!=fmo::BookLoad::Unavailable);
    cJSON_AddNumberToObject(j.get(),"contacts_capacity",fmo::ContactBook::capacity);
    cJSON_AddNumberToObject(j.get(),"total",loaded==fmo::BookLoad::Ready?book->count:0);
    auto *contacts=cJSON_AddArrayToObject(j.get(),"contacts");
    if(loaded==fmo::BookLoad::Ready)for(unsigned i=page*8;i<book->count&&i<(page+1)*8;++i){const auto &c=book->contacts[i];auto *v=cJSON_CreateObject();cJSON_AddItemToArray(contacts,v);
        cJSON_AddStringToObject(v,"callsign",c.callsign);cJSON_AddNumberToObject(v,"uid",c.uid);cJSON_AddNumberToObject(v,"relay_uid",c.relay_uid);
        cJSON_AddNumberToObject(v,"first_seen",c.first_seen);cJSON_AddNumberToObject(v,"last_seen",c.last_seen);cJSON_AddNumberToObject(v,"receptions",c.receptions);
        const char *sty=has_psty?psty->find(c.callsign):nullptr;
        cJSON_AddStringToObject(v,"stamp_style",sty?sty:fmo::stamp_builtin_id(fmo::stamp_fallback_index(c.callsign)));
    }
    if(include_styles){
        cJSON_AddBoolToObject(j.get(),"styles_available",style_state!=fmo::StampLoad::Unavailable);
        cJSON_AddNumberToObject(j.get(),"styles_total",has_psty?psty->count:0);
        auto *styles=cJSON_AddArrayToObject(j.get(),"styles");
        if(has_psty)for(unsigned i=page*8;i<psty->count&&i<(page+1)*8;++i){
            auto *row=cJSON_CreateObject();
            cJSON_AddStringToObject(row,"callsign",psty->entries[i].callsign);
            cJSON_AddStringToObject(row,"stamp_style",psty->entries[i].style_id);
            cJSON_AddItemToArray(styles,row);
        }
    }
    return send(r,j.get());
}
esp_err_t link_qso_status(httpd_req_t *r,unsigned page){
    std::unique_ptr<fmo::LinkQsoLog> log(new(std::nothrow) fmo::LinkQsoLog);
    if(!log||fmo::load_link_qso_log(log.get())==fmo::BookLoad::Unavailable)return fail(r,"QSO记录暂不可读");
    Json result(cJSON_CreateObject(),cJSON_Delete);
    if(!result)return fail(r,"读取QSO记录时内存不足");
    cJSON_AddNumberToObject(result.get(),"total",log->count);
    auto *records=cJSON_AddArrayToObject(result.get(),"records");
    if(!records)return fail(r,"读取QSO记录时内存不足");
    for(unsigned i=page*8;i<log->count&&i<(page+1)*8;++i){
        const auto &entry=log->entries[log->count-i-1];
        auto *record=cJSON_CreateObject();
        if(!record)return fail(r,"读取QSO记录时内存不足");
        cJSON_AddItemToArray(records,record);
        cJSON_AddNumberToObject(record,"local_uid",entry.local_uid);
        cJSON_AddNumberToObject(record,"peer_uid",entry.peer_uid);
        cJSON_AddNumberToObject(record,"relay_uid",entry.relay_uid);
        cJSON_AddNumberToObject(record,"utc",entry.utc);
        cJSON_AddNumberToObject(record,"request_utc",entry.request_utc);
        cJSON_AddStringToObject(record,"callsign",entry.callsign);
        cJSON_AddStringToObject(record,"result",entry.kind==fmo::LinkQsoLogKind::PeerConfirmed?
                               "peer_confirmed":"reply_broker_ack");
    }
    return send(r,result.get());
}
esp_err_t restore_contacts(httpd_req_t *r,const cJSON *request){
    const auto *version=cJSON_GetObjectItemCaseSensitive(request,"v");
    const auto *entries=cJSON_GetObjectItemCaseSensitive(request,"contacts");
    const auto *style_entries=cJSON_GetObjectItemCaseSensitive(request,"styles");
    if(!cJSON_IsNumber(version)||version->valuedouble!=1||!cJSON_IsArray(entries)||
       cJSON_GetArraySize(entries)>static_cast<int>(fmo::ContactBook::capacity)||
       (style_entries&&(!cJSON_IsArray(style_entries)||
        cJSON_GetArraySize(style_entries)>static_cast<int>(fmo::PeerStamps::capacity))))return fail(r,"抄收备份格式无效");
    std::unique_ptr<fmo::ContactBook> book(new(std::nothrow) fmo::ContactBook);
    if(!book||fmo::load_contact_book(book.get())==fmo::BookLoad::Unavailable)return fail(r,"现有抄收册暂不可读");
    std::unique_ptr<fmo::PeerStamps> styles(new(std::nothrow) fmo::PeerStamps);
    const bool styles_available=styles&&fmo::load_peer_stamps(styles.get())!=fmo::StampLoad::Unavailable;
    auto number=[](const cJSON *entry,const char *key,uint32_t &out){
        const auto *value=cJSON_GetObjectItemCaseSensitive(entry,key);
        if(!cJSON_IsNumber(value)||!(value->valuedouble>=0&&value->valuedouble<=UINT32_MAX))return false;
        out=static_cast<uint32_t>(value->valuedouble);
        return out==value->valuedouble;
    };
    unsigned added=0,skipped=0,styles_added=0,styles_skipped=0;
    auto valid_call=[](const char *call){
        if(!call||strnlen(call,13)<2||strnlen(call,13)>12)return false;
        for(const char *p=call;*p;++p)
            if(!((*p>='A'&&*p<='Z')||(*p>='0'&&*p<='9')||*p=='/'||*p=='-'))return false;
        return true;
    };
    auto remember_style=[&](const char *call,const char *style,bool retained){
        if(retained&&styles_available&&styles->count<fmo::PeerStamps::capacity&&
           !styles->find(call)&&styles->remember(call,style))++styles_added;
        else ++styles_skipped;
    };
    const cJSON *entry;
    cJSON_ArrayForEach(entry,entries){
        fmo::Contact c;
        const char *call=field(entry,"callsign");
        if(!valid_call(call)||
           !number(entry,"uid",c.uid)||!number(entry,"relay_uid",c.relay_uid)||(!c.uid!=!c.relay_uid)||
           !number(entry,"first_seen",c.first_seen)||c.first_seen<1700000000||
           !number(entry,"last_seen",c.last_seen)||c.last_seen<c.first_seen||
           !number(entry,"receptions",c.receptions)||!c.receptions)return fail(r,"抄收记录字段无效");
        const auto *style_field=cJSON_GetObjectItemCaseSensitive(entry,"stamp_style");
        const char *style=field(entry,"stamp_style");
        if(style_field&&!fmo::stamp_style_valid(style))return fail(r,"印章样式编号无效");
        // Older exports carry the UTC receipt time, but no replay cursor.
        if(c.uid)c.last_stream=c.last_seen*1000u;
        std::strcpy(c.callsign,call);
        unsigned slot=0;
        while(slot<book->count){
            const auto &existing=book->contacts[slot];
            if((!c.uid||!existing.uid||existing.uid==c.uid)&&!std::strcmp(existing.callsign,c.callsign))break;
            ++slot;
        }
        const bool retained=slot<book->count||book->count<fmo::ContactBook::capacity;
        if(slot<book->count||!retained)++skipped;
        else {book->contacts[book->count++]=c;++added;}
        if(style)remember_style(call,style,retained);
    }
    cJSON_ArrayForEach(entry,style_entries){
        const char *call=field(entry,"callsign"),*style=field(entry,"stamp_style");
        if(!valid_call(call)||!fmo::stamp_style_valid(style))return fail(r,"友台印章备份格式无效");
        remember_style(call,style,true);
    }
    Json result(cJSON_CreateObject(),cJSON_Delete);
    if(!result)return fail(r,"抄收备份导入内存不足");
    if(added&&!fmo::save_contact_book(*book))return fail(r,"抄收备份保存失败");
    const bool styles_saved=!styles_added||fmo::save_peer_stamps(*styles);
    if(!styles_saved){styles_skipped+=styles_added;styles_added=0;}
    cJSON_AddNumberToObject(result.get(),"added",added);
    cJSON_AddNumberToObject(result.get(),"skipped",skipped);
    cJSON_AddNumberToObject(result.get(),"styles_added",styles_added);
    cJSON_AddNumberToObject(result.get(),"styles_skipped",styles_skipped);
    cJSON_AddBoolToObject(result.get(),"styles_saved",styles_saved);
    return send(r,result.get());
}
}
bool fmo_http_busy(){return busy.load();}
namespace {
const char *post_ca_json(const char *url,const char *body,std::string *response,int *status_code){
    esp_http_client_config_t config{};
    config.url=url;
    config.method=HTTP_METHOD_POST;
    config.crt_bundle_attach=esp_crt_bundle_attach;
    config.timeout_ms=15000;
    config.buffer_size=512;
    config.buffer_size_tx=512;
    config.disable_auto_redirect=true;
    auto client=esp_http_client_init(&config);
    if(!client)return "无法初始化签发服务连接";
    struct Close {esp_http_client_handle_t client;~Close(){esp_http_client_cleanup(client);}} close{client};
    const int length=std::strlen(body);
    if(esp_http_client_set_header(client,"Content-Type","application/json")!=ESP_OK||
       esp_http_client_open(client,length)!=ESP_OK)return "无法连接签发服务";
    const int64_t deadline=esp_timer_get_time()+25000000;
    for(int at=0;at<length;){
        if(esp_timer_get_time()>deadline)return "签发请求超时";
        const int n=esp_http_client_write(client,body+at,length-at);
        if(n<=0)return "签发请求中断";
        at+=n;
    }
    if(esp_http_client_fetch_headers(client)<0)return "签发服务未返回有效响应";
    *status_code=esp_http_client_get_status_code(client);
    response->clear();response->reserve(4096);
    char rbuf[512];
    for(;;){
        if(esp_timer_get_time()>deadline)return "签发服务响应超时";
        const int n=esp_http_client_read(client,rbuf,std::min<size_t>(sizeof(rbuf),16999-response->size()));
        if(n<0)return "签发服务响应中断";
        if(!n)break;
        response->append(rbuf,static_cast<size_t>(n));
        if(response->size()>=16999)return "签发服务响应过大";
    }
    return esp_http_client_is_complete_data_received(client)?nullptr:"签发服务响应不完整";
}
esp_err_t migrate_legacy_certificate(httpd_req_t *req){
    if(!WifiManager::GetInstance().HasStationIp())return fail(req,"请先连接可上网的 Wi-Fi","wifi_required");
    if(const char *error=ensure_ca_clock())return fail(req,error);
    if(!fmo::legacy_identity_available(nullptr,nullptr))return fail(req,"未找到可验证的原 FMO 证书");
    fmo::MigrationProof proof;
    std::string error;
    if(!fmo::create_identity(&error)||!fmo::prepare_legacy_migration(&proof,&error))return fail(req,error.c_str());
    char body[512]{};
    const int blen=std::snprintf(body,sizeof(body),
        "{\"old_pk\":\"%s\",\"new_pk\":\"%s\",\"call\":\"%s\",\"ts\":\"%s\",\"sig\":\"%s\"}",
        proof.old_pk.c_str(),proof.new_pk.c_str(),proof.call.c_str(),proof.timestamp.c_str(),proof.signature.c_str());
    if(blen<=0||static_cast<size_t>(blen)>=sizeof(body))return fail(req,"准备迁移请求失败");
    std::string response;int code=0;
    if(const char *e=post_ca_json("https://fmo.simy.live/ca/cert/migrate",body,&response,&code))return fail(req,e);
    if(code<200||code>=300)return fail(req,"签发服务暂不可用或拒绝迁移");
    Json result(cJSON_ParseWithLengthOpts(response.data(),response.size()+1,nullptr,true),cJSON_Delete);
    const char *state=field(result.get(),"state"),*cert=field(result.get(),"cert");
    if(!state||std::strcmp(state,"ready")||!cert||!*cert||std::strlen(cert)>16384)
        return fail(req,"签发服务未返回换发证书，请查询本机签发状态");
    std::vector<uint8_t> decoded(12288);size_t count=0;
    if(!fmo::unbase64(cert,decoded.data(),decoded.size(),&count))return fail(req,"换发证书编码无效");
    if(!fmo::import_migrated_certificate(decoded.data(),count,proof,&error))return fail(req,error.c_str());
    return status(req);
}
esp_err_t renew_certificate(httpd_req_t *req){
    if(!WifiManager::GetInstance().HasStationIp())return fail(req,"请先连接可上网的 Wi-Fi","wifi_required");
    if(const char *error=ensure_ca_clock())return fail(req,error);
    uint8_t old_sk[64]{};
    std::string old_pk,bare_call,error;
    if(!fmo::load_renewal_source(old_sk,&old_pk,&bare_call,&error))return fail(req,error.c_str());
    struct WipeSk { uint8_t *p; ~WipeSk(){sodium_memzero(p,64);} } wipe_sk{old_sk};
    char nonce_url[128]{};
    std::snprintf(nonce_url,sizeof(nonce_url),"https://fmo.simy.live/ca/cert/renew/nonce?pk=%s",old_pk.c_str());
    uint8_t nbuf[512]{};size_t nused=0;
    if(const char *e=download_fmo_resource(nonce_url,nbuf,sizeof(nbuf)-1,&nused))return fail(req,e);
    nbuf[nused]=0;
    Json nj(cJSON_ParseWithLengthOpts(reinterpret_cast<const char *>(nbuf),nused+1,nullptr,true),cJSON_Delete);
    const char *nonce=field(nj.get(),"nonce");
    if(!nonce||!nonce[0]||std::strlen(nonce)>128)return fail(req,"续期挑战响应异常，请重试");
    uint8_t new_seed[32]{},new_pk[32]{},tmp_sk[64]{},sig[64]{},mac[6]{};
    esp_fill_random(new_seed,sizeof(new_seed));
    struct WipeSeed { uint8_t *p; ~WipeSeed(){sodium_memzero(p,32);} } wipe_seed{new_seed};
    crypto_sign_seed_keypair(new_pk,tmp_sk,new_seed);
    sodium_memzero(tmp_sk,sizeof(tmp_sk));
    const std::string new_pk_b64=fmo::base64url(new_pk,sizeof(new_pk));
#ifdef ESP_PLATFORM
    esp_efuse_mac_get_default(mac);
#endif
    char mac_s[18]{},msg[320]{},body[640]{};
    std::snprintf(mac_s,sizeof(mac_s),"%02x:%02x:%02x:%02x:%02x:%02x",mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
    const long long ts=static_cast<long long>(time(nullptr));
    const int mlen=std::snprintf(msg,sizeof(msg),"FMO-CERT-RENEW-V1|%s|%s|%s|%s|%s|%lld",
                                 old_pk.c_str(),new_pk_b64.c_str(),bare_call.c_str(),mac_s,nonce,ts);
    if(mlen<=0||static_cast<size_t>(mlen)>=sizeof(msg)||
       crypto_sign_detached(sig,nullptr,reinterpret_cast<const uint8_t *>(msg),static_cast<size_t>(mlen),old_sk)!=0)
        return fail(req,"续期签名失败");
    sodium_memzero(old_sk,sizeof(old_sk));
    const int blen=std::snprintf(body,sizeof(body),
        "{\"old_pk\":\"%s\",\"new_pk\":\"%s\",\"call\":\"%s\",\"mac\":\"%s\",\"nonce\":\"%s\",\"ts\":\"%lld\",\"sig\":\"%s\"}",
        old_pk.c_str(),new_pk_b64.c_str(),bare_call.c_str(),mac_s,nonce,ts,fmo::base64url(sig,sizeof(sig)).c_str());
    if(blen<=0||static_cast<size_t>(blen)>=sizeof(body))return fail(req,"准备续期请求失败");
    std::string response;int code=0;
    if(const char *e=post_ca_json("https://fmo.simy.live/ca/cert/renew",body,&response,&code))return fail(req,e);
    Json result(cJSON_ParseWithLengthOpts(response.data(),response.size()+1,nullptr,true),cJSON_Delete);
    const char *state=field(result.get(),"state"),*cert=field(result.get(),"cert");
    if(code<200||code>=300||!state||std::strcmp(state,"ready")){
        const char *detail=field(result.get(),"message");
        if(!detail||!detail[0])detail=field(result.get(),"error");
        if(detail&&detail[0]&&std::strlen(detail)<=240)return fail(req,detail);
        if(state&&!std::strcmp(state,"revoked"))return fail(req,"证书已被吊销，请重置身份后重新申请");
        if(state&&!std::strcmp(state,"conflict"))return fail(req,"新公钥已被占用，请重试续期");
        if(state&&!std::strcmp(state,"mac_changed"))return fail(req,"设备 MAC 变更，需人工处理或重新申请");
        return fail(req,"签发服务拒绝或暂不支持续期");
    }
    if(!cert||!*cert||std::strlen(cert)>16384)return fail(req,"续期证书字段缺失");
    std::vector<uint8_t> decoded(12288);size_t count=0;
    if(!fmo::unbase64(cert,decoded.data(),decoded.size(),&count))return fail(req,"续期证书编码无效");
    if(!fmo::commit_renewed_identity(new_seed,decoded.data(),count,&error))return fail(req,error.c_str());
    fmo::clear_crl_cache();
    fmo::Credential imported;
    if(fmo::public_identity(nullptr,&imported,nullptr))fmo::revocation_bind(imported);
    return status(req);
}
}
esp_err_t fmo_http_settings(httpd_req_t *r){
    if(r->method==HTTP_GET){
        char query[256]{},page[4]{},styles[4]{};
        if(httpd_req_get_url_query_str(r,query,sizeof(query))==ESP_OK){
            if(httpd_query_key_value(query,"book",page,sizeof(page))==ESP_OK){
                if(page[0]<'0'||page[0]>'7'||page[1])return fail(r,"抄收册页码无效");
                const bool include_styles=httpd_query_key_value(query,"styles",styles,sizeof(styles))==ESP_OK&&
                                          std::strcmp(styles,"1")==0;
                return contact_status(r,page[0]-'0',include_styles);
            }
            if(httpd_query_key_value(query,"qso",page,sizeof(page))==ESP_OK){
                if(page[0]<'0'||page[0]>'3'||page[1])return fail(r,"QSO记录页码无效");
                return link_qso_status(r,page[0]-'0');
            }
        }
        return status(r);
    }
    Busy scope;
    if(r->content_len<=0||r->content_len>18000)return fail(r,"FMO配置数据过大");
    std::vector<char> body(r->content_len+1,0);size_t at=0;
    while(at<static_cast<size_t>(r->content_len)){int n=httpd_req_recv(r,body.data()+at,r->content_len-at);if(n<=0)return fail(r,"FMO配置接收中断");at+=n;}
    // Bound parser recursion before accepting a phone request.
    unsigned depth=0;bool quoted=false,escaped=false;
    for(size_t i=0;i<at;++i){char c=body[i];if(quoted){if(escaped)escaped=false;else if(c=='\\')escaped=true;else if(c=='"')quoted=false;}else if(c=='"')quoted=true;else if(c=='{'||c=='['){if(++depth>16)return fail(r,"FMO配置嵌套过深");}else if(c=='}'||c==']'){if(!depth)return fail(r,"FMO配置格式无效");--depth;}}
    Json j(cJSON_Parse(body.data()),cJSON_Delete);const char *action=field(j.get(),"action");std::string error;
    if(!action)return fail(r,"FMO操作无效");
    if(!std::strcmp(action,"restore_contacts"))return restore_contacts(r,j.get());
    if(!std::strcmp(action,"cloud_backup")){
        const auto *enabled=cJSON_GetObjectItemCaseSensitive(j.get(),"enabled");
        if(!cJSON_IsBool(enabled)||!fmo::set_cloud_backup_enabled(cJSON_IsTrue(enabled)))
            return fail(r,"自动备份设置保存失败");
        return status(r);
    }
    if(!std::strcmp(action,"link_qso")){
        const auto *enabled=cJSON_GetObjectItemCaseSensitive(j.get(),"enabled");
        if(!cJSON_IsBool(enabled)||!fmo::set_link_qso_enabled(cJSON_IsTrue(enabled)))
            return fail(r,"中继QSO设置保存失败");
        return status(r);
    }
    if(!std::strcmp(action,"check_crl"))return refresh_crls(r);
    if(!std::strcmp(action,"migrate_legacy"))return migrate_legacy_certificate(r);
    if(!std::strcmp(action,"renew_cert"))return renew_certificate(r);
    if(!std::strcmp(action,"sentinel")){
        const auto *be=cJSON_GetObjectItemCaseSensitive(j.get(),"boot_enabled");
        if(!cJSON_IsBool(be))return fail(r,"后台守听参数无效");
        if(!fmo::set_sentinel_boot_enabled(cJSON_IsTrue(be)))return fail(r,"后台守听设置保存失败");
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
    else if(!std::strcmp(action,"reset_identity")){
        if(!fmo::reset_identity(&error))return fail(r,error.c_str());
        fmo::clear_crl_cache();
    }else if(!std::strcmp(action,"export_backup")){
        const char *pass=field(j.get(),"passphrase");
        std::string backup;
        const bool ok=fmo::export_identity_backup(pass,&backup,&error);
        sodium_memzero(body.data(),body.size());
        if(!ok)return fail(r,error.c_str());
        httpd_resp_set_type(r,"application/json");
        httpd_resp_set_hdr(r,"Cache-Control","no-store");
        return httpd_resp_send(r,backup.data(),backup.size());
    }else if(!std::strcmp(action,"restore_backup")){
        const char *pass=field(j.get(),"passphrase"),*backup=field(j.get(),"backup");
        const auto *ow=cJSON_GetObjectItemCaseSensitive(j.get(),"overwrite");
        const bool overwrite=cJSON_IsTrue(ow);
        const bool ok=backup&&fmo::import_identity_backup(backup,std::strlen(backup),pass,overwrite,&error);
        sodium_memzero(body.data(),body.size());
        if(!ok)return fail(r,backup?error.c_str():"请选择有效的身份备份文件");
        fmo::clear_crl_cache();
        fmo::Credential imported;
        if(fmo::public_identity(nullptr,&imported,nullptr))fmo::revocation_bind(imported);
    }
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
        if(fmo::cloud_stamp_id(style_id)&&std::strcmp(style_id,cfg.style_id))return fail(r,"请先在云端印章图库下载并启用");
        std::strcpy(cfg.style_id,style_id);cfg.color_rgb=rgb;std::strcpy(cfg.label,label);
        if(!fmo::save_stamp_config(cfg))return fail(r,"印章配置保存失败，请重试");
    }else if(!std::strcmp(action,"import")){
        const char *cert=field(j.get(),"certificate");if(!cert||std::strlen(cert)>16384)return fail(r,"证书数据无效");
        std::vector<uint8_t> bytes(12288);size_t n;
        if(!fmo::unbase64(cert,bytes.data(),bytes.size(),&n))return fail(r,"证书编码无效");
        if(!fmo::import_certificate(bytes.data(),n,&error))return fail(r,error.c_str());
        fmo::clear_crl_cache();
        fmo::Credential imported;
        if(fmo::public_identity(nullptr,&imported,nullptr))fmo::revocation_bind(imported);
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
    }else if(!std::strcmp(action,"refresh_servers")){
        fmo::RelayList list;
        const uint32_t now=time(nullptr);
        fmo::load_relay_cache(&list,now);
        fmo::Credential cred;
        fmo::public_identity(nullptr,&cred,nullptr);
        if(fmo_http_refresh_stations(&list,cred.callsign,true))fmo::save_relay_cache(list,now);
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
void sync_direct_call_entitlement(const fmo::Credential &identity,const char *response,size_t size){
    Json status(cJSON_ParseWithLengthOpts(response,size+1,nullptr,true),cJSON_Delete);
    if(!cJSON_IsObject(status.get()))return;
    const char *token=field(status.get(),"ent");
    const bool revoked=cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(status.get(),"entRevoked"));
    if(revoked||token)fmo::store_direct_call_entitlement(identity,revoked?nullptr:token,time(nullptr));
}
esp_err_t fmo_http_ca(httpd_req_t *r){
    Busy scope;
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
    if(!apply){
        char query[96]{},flag[8]{},call_param[16]{};
        const bool has_q=httpd_req_get_url_query_str(r,query,sizeof(query))==ESP_OK;
        const bool is_health=has_q&&httpd_query_key_value(query,"health",flag,sizeof(flag))==ESP_OK&&!std::strcmp(flag,"1");
        if(is_health&&credential.uid)url+="&fp="+fmo::base64url(credential.fingerprint,32);
        const char *call_src=nullptr;
        if(has_q&&httpd_query_key_value(query,"call",call_param,sizeof(call_param))==ESP_OK&&call_param[0]){
            const size_t len=std::strlen(call_param);
            bool ok=len>=3&&len<=7;
            for(size_t i=0;ok&&i<len;++i){
                const char c=call_param[i];
                if(c>='a'&&c<='z')call_param[i]=static_cast<char>(c-'a'+'A');
                else if(!((c>='A'&&c<='Z')||(c>='0'&&c<='9')))ok=false;
            }
            if(ok)call_src=call_param;
        }
        if(!call_src&&credential.uid)call_src=fmo::bare_callsign(credential.callsign);
        if(call_src&&call_src[0]){url+="&call=";url+=call_src;}
    }
    esp_http_client_config_t config{};config.url=url.c_str();config.method=apply?HTTP_METHOD_POST:HTTP_METHOD_GET;config.crt_bundle_attach=esp_crt_bundle_attach;config.timeout_ms=apply?30000:12000;config.buffer_size=512;config.buffer_size_tx=apply?1024:512;config.disable_auto_redirect=true;
    auto client=esp_http_client_init(&config);if(!client)return ca_fail(r,"签发连接内存不足，请稍后再试");
    struct Close {esp_http_client_handle_t c;~Close(){esp_http_client_cleanup(c);}} close{client};
    esp_http_client_set_header(client,"Content-Type","application/json");
#ifdef ESP_PLATFORM
    const int64_t t_start=esp_timer_get_time();
    ESP_LOGI("fmo_http","CA %s start len=%d free=%u largest=%u",apply?"POST":"GET",(int)r->content_len,(unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),(unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
#endif
    const esp_err_t open_err=esp_http_client_open(client,apply?r->content_len:0);
    if(open_err!=ESP_OK){
#ifdef ESP_PLATFORM
        ESP_LOGW("fmo_http","CA %s open failed: err=0x%x elapsed=%lldms",apply?"POST":"GET",(unsigned)open_err,(long long)((esp_timer_get_time()-t_start)/1000));
#endif
        return ca_fail(r,"无法连接签发服务，请检查网络和设备时间");
    }
    if(apply)if(const char *upload_error=forward_photo(r,client,deadline)){
#ifdef ESP_PLATFORM
        ESP_LOGW("fmo_http","CA POST forward failed: %s elapsed=%lldms",upload_error,(long long)((esp_timer_get_time()-t_start)/1000));
#endif
        return ca_fail(r,upload_error);
    }
    if(esp_timer_get_time()>deadline)return ca_fail(r,"签发请求超时，请重试");
    if(esp_http_client_fetch_headers(client)<0){
#ifdef ESP_PLATFORM
        ESP_LOGW("fmo_http","CA %s fetch_headers failed elapsed=%lldms",apply?"POST":"GET",(long long)((esp_timer_get_time()-t_start)/1000));
#endif
        return ca_fail(r,"签发服务没有返回有效响应");
    }
    std::string response;response.reserve(apply?1024:4096);
    char rbuf[512];
    for(;;){
        if(esp_timer_get_time()>deadline)return ca_fail(r,"签发服务响应超时");
        int n=esp_http_client_read(client,rbuf,std::min<size_t>(sizeof(rbuf),16999-response.size()));
        if(n<0)return ca_fail(r,"签发服务响应中断");
        if(!n)break;
        response.append(rbuf,static_cast<size_t>(n));
        if(response.size()>=16999)return ca_fail(r,"证书服务响应过大，未导入");
    }
    if(!esp_http_client_is_complete_data_received(client))return ca_fail(r,"签发服务响应不完整");
    const int code=esp_http_client_get_status_code(client);
#ifdef ESP_PLATFORM
    ESP_LOGI("fmo_http","CA %s done: status=%d bytes=%u elapsed=%lldms",apply?"POST":"GET",code,(unsigned)response.size(),(long long)((esp_timer_get_time()-t_start)/1000));
#endif
    // Only this TLS-verified status response can clear an entitlement.
    if(code<200||code>=300){
        if(!response.empty()){
            Json err_json(cJSON_ParseWithLengthOpts(response.data(),response.size()+1,nullptr,true),cJSON_Delete);
            const char *detail=field(err_json.get(),"message");
            if(!detail||!detail[0])detail=field(err_json.get(),"error");
            if(detail&&detail[0]&&std::strlen(detail)<=240)return ca_fail(r,detail);
        }
        return ca_fail(r,"签发服务拒绝或暂不可用，请稍后查询申请状态");
    }
    if(!apply&&credential.uid)sync_direct_call_entitlement(credential,response.data(),response.size());
    httpd_resp_set_type(r,"application/json");httpd_resp_set_hdr(r,"Cache-Control","no-store");return httpd_resp_send(r,response.data(),response.size());
}
esp_err_t cloud_stamp_request(httpd_req_t *r){
    Busy scope;
    char id[5]{};
    if(r->method==HTTP_POST){
        if(r->content_len!=4)return fail(r,"云端印章编号无效");
        size_t at=0;
        while(at<4){
            const int n=httpd_req_recv(r,id+at,4-at);
            if(n<=0)return fail(r,"云端印章编号接收中断");
            at+=n;
        }
        if(!fmo::cloud_stamp_id(id))return fail(r,"云端印章编号无效");
    }
    if(!WifiManager::GetInstance().HasStationIp())
        return fail(r,"设备尚未连接可上网的 Wi-Fi，请联网后刷新印章图库","wifi_required");
    if(!fmo_clock_valid())return fail(r,"请校准设备时间后重试","clock_required");
    if(heap_caps_get_free_size(MALLOC_CAP_8BIT)<40960)return fail(r,"空闲内存不足，请稍后刷新图库","oom");
    auto body=read_cloud_stamp_catalog();
    if(!body)return fail(r,"云端印章清单不可用或超过 8 KiB，请稍后刷新");
    const auto *catalog=reinterpret_cast<const char *>(body.get());
    if(r->method==HTTP_GET){
        Json result(cJSON_CreateObject(),cJSON_Delete);
        if(!result||!cJSON_AddStringToObject(result.get(),"catalog",catalog))return fail(r,"印章清单内存不足","oom");
        body.reset();
        return send(r,result.get());
    }
    uint32_t revision=0;
    if(!fmo::cloud_stamp_revision(catalog,id,true,revision))return fail(r,"这枚印章已不在本机可选清单，请刷新图库");
    body.reset();
    fmo::StampConfig cfg{};
    if(fmo::load_stamp_config(&cfg)==fmo::StampLoad::Unavailable)return fail(r,"印章配置暂不可读，未覆盖原配置");
    if(!download_cloud_stamp(id,revision,cfg.style_id))return fail(r,"云端印章下载或校验失败，原印章已保留");
    std::strcpy(cfg.style_id,id);
    if(!fmo::save_stamp_config(cfg))return fail(r,"下载已完成，设备未确认启用，请重试");
    return status(r);
}
esp_err_t fmo_http_stamp(httpd_req_t *r){
    char query[96]{},flag[8]{};
    const bool has_query=httpd_req_get_url_query_str(r,query,sizeof(query))==ESP_OK;
    if(has_query&&(r->method==HTTP_GET||r->method==HTTP_POST)&&
       httpd_query_key_value(query,"cloud",flag,sizeof(flag))==ESP_OK&&!std::strcmp(flag,"1"))
        return cloud_stamp_request(r);
    if(r->method==HTTP_GET){
        fmo::StampConfig cfg{};const auto loaded=fmo::load_stamp_config(&cfg);
        if(has_query&&httpd_query_key_value(query,"raw",flag,sizeof(flag))==ESP_OK&&!std::strcmp(flag,"1")){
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
extern const char fmo_roll_page_start[] asm("_binary_fmo_roll_html_gz_start");
extern const char fmo_roll_page_end[] asm("_binary_fmo_roll_html_gz_end");

namespace {
httpd_handle_t s_lan_server = nullptr;
std::atomic<uint32_t> s_lan_token{0};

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
portMUX_TYPE s_roll_lock=portMUX_INITIALIZER_UNLOCKED;
std::unique_ptr<fmo::RollEvents> s_roll;

esp_err_t handler_roll(httpd_req_t *req){
    if(!lan_token_ok(req))return send_unauthorized(req);
    uint32_t since=0;
    char query[48]{},cursor[11]{};
    if(httpd_req_get_url_query_str(req,query,sizeof(query))==ESP_OK&&
       httpd_query_key_value(query,"since",cursor,sizeof(cursor))==ESP_OK){
        uint64_t value=0;
        for(const char *digit=cursor;*digit;++digit){
            if(*digit<'0'||*digit>'9')return fail(req,"点名游标无效");
            value=value*10+unsigned(*digit-'0');
        }
        if(value>UINT32_MAX)return fail(req,"点名游标无效");
        since=static_cast<uint32_t>(value);
    }
    std::unique_ptr<fmo::RollEvents> snapshot(new(std::nothrow) fmo::RollEvents);
    if(!snapshot)return fail(req,"暂时无法读取点名记录");
    portENTER_CRITICAL(&s_roll_lock);
    *snapshot=*s_roll;
    portEXIT_CRITICAL(&s_roll_lock);
    if(since>snapshot->seq)since=0;
    Json json(cJSON_CreateObject(),cJSON_Delete);
    cJSON_AddNumberToObject(json.get(),"now",time(nullptr));
    cJSON_AddNumberToObject(json.get(),"seq",snapshot->seq);
    auto *events=cJSON_AddArrayToObject(json.get(),"evt");
    for(unsigned i=0;i<snapshot->capacity;++i){
        const auto &event=snapshot->events[(snapshot->next+i)%snapshot->capacity];
        if(event.seq<=since)continue;
        auto *row=cJSON_CreateObject();
        cJSON_AddItemToArray(events,row);
        cJSON_AddNumberToObject(row,"s",event.seq);
        cJSON_AddStringToObject(row,"c",event.call);
        cJSON_AddNumberToObject(row,"t",event.utc);
        if(event.frequency[0]||event.rig[0]||event.antenna[0]){
            cJSON_AddStringToObject(row,"f",event.frequency);
            cJSON_AddStringToObject(row,"r",event.rig);
            cJSON_AddStringToObject(row,"a",event.antenna);
        }
    }
    return send(req,json.get());
}

esp_err_t handler_admin_ticket(httpd_req_t *req){
    if(!lan_token_ok(req))return send_unauthorized(req);
    if(!fmo_clock_valid())return fail(req,"请先校准设备时间");
    const uint32_t now=time(nullptr);
    fmo::Credential identity;
    uint8_t secret[64]{};
    std::string ticket;
    const bool ready=fmo::load_identity(&identity,secret,nullptr)&&
                     fmo::revocation_state(identity,now)!=fmo::RevocationState::Revoked&&
                     fmo::make_admin_ticket(identity,secret,now,&ticket);
    sodium_memzero(secret,sizeof(secret));
    if(!ready)return fail(req,"本机身份不可用于签发管理票据");
    Json result(cJSON_CreateObject(),cJSON_Delete);
    if(!result||!cJSON_AddStringToObject(result.get(),"ticket",ticket.c_str()))
        return fail(req,"生成管理票据时内存不足，请重试");
    return send(req,result.get());
}

esp_err_t handler_roll_mute(httpd_req_t *req){
    if(!lan_token_ok(req))return send_unauthorized(req);
    if(req->method==HTTP_GET){
        char calls[32][13]{};
        unsigned count=0,session=0;
        bool known=false;
        if(!fmo_app_get_mutes(calls,&count,&known,&session))return fail(req,"中继未连接");
        Json result(cJSON_CreateObject(),cJSON_Delete);
        cJSON_AddBoolToObject(result.get(),"known",known);
        cJSON_AddNumberToObject(result.get(),"session",session);
        auto *items=cJSON_AddArrayToObject(result.get(),"items");
        for(unsigned i=0;i<count;++i){
            auto *entry=cJSON_CreateObject();
            cJSON_AddItemToArray(items,entry);
            cJSON_AddStringToObject(entry,"call",calls[i]);
        }
        return send(req,result.get());
    }
    char raw[128]{};
    if(!req->content_len||req->content_len>=sizeof(raw))return fail(req,"禁言请求大小无效");
    size_t used=0;
    while(used<req->content_len){
        const int n=httpd_req_recv(req,raw+used,req->content_len-used);
        if(n<=0)return fail(req,"禁言请求读取失败");
        used+=n;
    }
    Json request(cJSON_ParseWithLengthOpts(raw,used+1,nullptr,true),cJSON_Delete);
    const char *call=field(request.get(),"call"),*op=field(request.get(),"op");
    const auto *session=cJSON_GetObjectItemCaseSensitive(request.get(),"session");
    if(!call||!op||!cJSON_IsNumber(session)||session->valuedouble<1||session->valuedouble>UINT32_MAX||
       session->valuedouble!=static_cast<uint32_t>(session->valuedouble))return fail(req,"禁言请求无效");
    const bool add=!std::strcmp(op,"add");
    if(!add&&std::strcmp(op,"del"))return fail(req,"禁言操作无效");
    const size_t length=std::strlen(call);
    if(length<3||length>12)return fail(req,"呼号格式无效");
    for(const char *p=call;*p;++p)
        if(!((*p>='A'&&*p<='Z')||(*p>='0'&&*p<='9')))return fail(req,"呼号格式无效");

    // CA adjudication and MQTT authorization are separate. Only the active
    // broker may accept a change; a local queue result is never confirmation.
    const auto result=fmo_app_change_mute(call,add,static_cast<unsigned>(session->valuedouble));
    switch(result){
    case FmoMuteResult::Offline:return fail(req,"中继未连接");
    case FmoMuteResult::RelayChanged:return fail(req,"当前中继已切换，请重新读取禁言名单");
    case FmoMuteResult::NoSnapshot:return fail(req,"尚未收到中继的完整禁言名单");
    case FmoMuteResult::Pending:return fail(req,"名单已更新或正在等待确认，请稍后重试");
    case FmoMuteResult::Full:return fail(req,"禁言名单已满");
    case FmoMuteResult::Failed:return fail(req,"禁言请求未能送入中继连接");
    case FmoMuteResult::Submitted:
    case FmoMuteResult::Unchanged:break;
    }
    Json reply(cJSON_CreateObject(),cJSON_Delete);
    cJSON_AddBoolToObject(reply.get(),"ok",true);
    cJSON_AddBoolToObject(reply.get(),"submitted",result==FmoMuteResult::Submitted);
    cJSON_AddStringToObject(reply.get(),"call",call);
    cJSON_AddStringToObject(reply.get(),"op",op);
    return send(req,reply.get());
}

esp_err_t handler_roll_page(httpd_req_t *req){
    if(!lan_token_ok(req))return send_unauthorized(req);
    char cookie[80]{};
    std::snprintf(cookie,sizeof(cookie),"pt=%lu; Path=/; SameSite=Strict; HttpOnly",
                  static_cast<unsigned long>(s_lan_token.load(std::memory_order_acquire)));
    httpd_resp_set_hdr(req,"Set-Cookie",cookie);
    httpd_resp_set_hdr(req,"Referrer-Policy","no-referrer");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    httpd_resp_set_hdr(req,"Content-Encoding","gzip");
    httpd_resp_set_type(req,"text/html; charset=utf-8");
    return httpd_resp_send(req,fmo_roll_page_start,fmo_roll_page_end-fmo_roll_page_start);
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
esp_err_t auth_fmo_ca(httpd_req_t *req) {
    return token_ok_any(req) ? fmo_http_ca(req) : send_unauthorized(req);
}
esp_err_t auth_fmo_stamp(httpd_req_t *req) {
    return token_ok_any(req) ? fmo_http_stamp(req) : send_unauthorized(req);
}
esp_err_t auth_fmo_beep(httpd_req_t *req) {
    return token_ok_any(req) ? fmo_http_beep(req) : send_unauthorized(req);
}
esp_err_t auth_link_card(httpd_req_t *req){
    if(!token_ok_any(req))return send_unauthorized(req);
    if(req->method==HTTP_POST){
        Busy scope;
        const auto read=[](void *context,char *data,size_t size){
            return httpd_req_recv(static_cast<httpd_req_t *>(context),data,size);
        };
        if(req->content_len<=0||static_cast<size_t>(req->content_len)>fmo::kLocalLinkCardMax||
           !fmo::save_local_link_card(req->content_len,read,req))return ca_fail(req,"本机JPEG卡片保存失败");
        Json result(cJSON_CreateObject(),cJSON_Delete);
        cJSON_AddBoolToObject(result.get(),"saved",true);
        return send(req,result.get());
    }
    if(fmo_storage_acquire(false)!=ESP_OK)return httpd_resp_send_err(req,HTTPD_404_NOT_FOUND,"No Link card");
    struct Release {~Release(){fmo_storage_release();}} release;
    uint32_t remaining=0;
    std::unique_ptr<FILE,decltype(&std::fclose)> file(fmo::open_last_link_card(remaining),std::fclose);
    if(!file)return httpd_resp_send_err(req,HTTPD_404_NOT_FOUND,"No Link card");
    httpd_resp_set_type(req,"image/jpeg");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    httpd_resp_set_hdr(req,"X-Content-Type-Options","nosniff");
    char block[768];
    while(remaining){
        const size_t length=std::min<size_t>(remaining,sizeof(block));
        if(std::fread(block,1,length,file.get())!=length)return ESP_FAIL;
        const auto result=httpd_resp_send_chunk(req,block,length);
        if(result!=ESP_OK)return result;
        remaining-=length;
    }
    return httpd_resp_send_chunk(req,nullptr,0);
}
} // namespace

bool fmo_http_register(httpd_handle_t server) {
    if (!server) return false;
    const httpd_uri_t routes[] = {
        {"/fmo", HTTP_GET, handler_fmo_page, nullptr},
        {"/api/fmo", HTTP_GET, auth_fmo_settings, nullptr},
        {"/api/fmo", HTTP_POST, auth_fmo_settings, nullptr},
        {"/api/fmo/ca", HTTP_GET, auth_fmo_ca, nullptr},
        {"/api/fmo/ca", HTTP_POST, auth_fmo_ca, nullptr},
        {"/api/fmo/stamp", HTTP_GET, auth_fmo_stamp, nullptr},
        {"/api/fmo/stamp", HTTP_POST, auth_fmo_stamp, nullptr},
        {"/api/fmo/stamp", HTTP_DELETE, auth_fmo_stamp, nullptr},
        {"/api/fmo/beep", HTTP_GET, auth_fmo_beep, nullptr},
        {"/api/fmo/beep", HTTP_POST, auth_fmo_beep, nullptr},
        {"/api/fmo/beep", HTTP_DELETE, auth_fmo_beep, nullptr},
        {"/api/fmo/link-card", HTTP_GET, auth_link_card, nullptr},
        {"/api/fmo/link-card", HTTP_POST, auth_link_card, nullptr},
    };
    for (const auto &r : routes) {
        if (httpd_register_uri_handler(server, &r) != ESP_OK) return false;
    }
    return true;
}

void fmo_http_roll_heard(unsigned uid,unsigned stream,unsigned utc,const char *call,
                         const char *frequency,const char *rig,const char *antenna){
    if(!s_roll)return; // Only the FMO worker starts, stops and appends.
    if(s_roll->seq&&s_roll->uid==uid&&s_roll->stream==stream)return;
    fmo::RollEvent event{};
    event.utc=utc;
    std::snprintf(event.call,sizeof(event.call),"%s",call);
    std::snprintf(event.frequency,sizeof(event.frequency),"%s",frequency);
    std::snprintf(event.rig,sizeof(event.rig),"%s",rig);
    std::snprintf(event.antenna,sizeof(event.antenna),"%s",antenna);
    portENTER_CRITICAL(&s_roll_lock);
    s_roll->heard(uid,stream,event);
    portEXIT_CRITICAL(&s_roll_lock);
}

bool fmo_http_start_lan(char *url_out, size_t url_cap, bool roll_only) {
    const char *page=roll_only?"roll":"fmo";
    if (s_lan_server) {
        if(bool(s_roll)!=roll_only)return false;
        const std::string ip = WifiManager::GetInstance().GetIpAddress();
        if (url_out && url_cap && !ip.empty()) {
            std::snprintf(url_out, url_cap, "http://%s/%s?t=%lu", ip.c_str(), page,
                          static_cast<unsigned long>(s_lan_token.load(std::memory_order_acquire)));
        }
        return true;
    }
    auto &wifi = WifiManager::GetInstance();
    if (!wifi.IsConnected() || !wifi.HasStationIp()) return false;
    const std::string ip = wifi.GetIpAddress();
    if (ip.empty()) return false;

    if(roll_only){
        s_roll.reset(new(std::nothrow) fmo::RollEvents);
        if(!s_roll)return false;
        s_roll->active=true;
    }

    uint32_t tok = 0;
    esp_fill_random(&tok, sizeof(tok));
    tok &= 0x7fffffffu;
    if (tok == 0) tok = 1;
    s_lan_token.store(tok, std::memory_order_release);

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 12288;
    config.max_uri_handlers = 16;
    config.max_open_sockets = 3;
    config.recv_wait_timeout = 5;
    config.send_wait_timeout = 5;
    config.lru_purge_enable = true;

    httpd_handle_t srv = nullptr;
    if (httpd_start(&srv, &config) != ESP_OK || !srv) {
        ESP_LOGW("fmo_http", "LAN httpd_start failed (free=%u)", (unsigned)esp_get_free_heap_size());
        s_roll.reset();
        s_lan_token.store(0, std::memory_order_release);
        return false;
    }
    s_lan_server = srv;
    const httpd_uri_t extra_routes[] = {
        {"/", HTTP_GET, handler_fmo_page, nullptr},
        {"/api/setup", HTTP_GET, handler_lan_setup, nullptr},
        {"/api/time", HTTP_POST, handler_lan_time, nullptr},
    };
    const httpd_uri_t roll_routes[] = {
        {"/roll", HTTP_GET, handler_roll_page, nullptr},
        {"/api/roll", HTTP_GET, handler_roll, nullptr},
        {"/api/mute", HTTP_GET, handler_roll_mute, nullptr},
        {"/api/mute", HTTP_POST, handler_roll_mute, nullptr},
        {"/api/admin_ticket", HTTP_GET, handler_admin_ticket, nullptr},
    };
    bool ok=true;
    if(roll_only){
        for(const auto &route:roll_routes)
            if(httpd_register_uri_handler(srv,&route)!=ESP_OK){ok=false;break;}
    }else{
        ok=fmo_http_register(srv);
        for(const auto &route:extra_routes)
            if(ok&&httpd_register_uri_handler(srv,&route)!=ESP_OK)ok=false;
    }
    if (!ok) {
        fmo_http_stop_lan();
        return false;
    }
    if (url_out && url_cap) {
        std::snprintf(url_out, url_cap, "http://%s/%s?t=%lu", ip.c_str(), page, static_cast<unsigned long>(tok));
    }
    ESP_LOGI("fmo_http", "FMO standalone LAN web server started on http://%s/%s (free=%u)",
             ip.c_str(), page, (unsigned)esp_get_free_heap_size());
    return true;
}

void fmo_http_stop_lan() {
    if (s_lan_server) {
        httpd_stop(s_lan_server);
        s_lan_server = nullptr;
        ESP_LOGI("fmo_http", "FMO standalone LAN web server stopped (free=%u)", (unsigned)esp_get_free_heap_size());
    }
    s_lan_token.store(0, std::memory_order_release);
    s_roll.reset();
}

bool fmo_http_lan_active() {
    return s_lan_server != nullptr;
}

bool fmo_http_refresh_guest_secret() {
    static int64_t s_next_try_us = 0;
    const int64_t now = esp_timer_get_time();
    if (now < s_next_try_us) return false;
    if (!WifiManager::GetInstance().HasStationIp()) return false;
    if (heap_caps_get_free_size(MALLOC_CAP_8BIT) < 40960) return false;
    std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[4096]);
    if (!buf) return false;
    size_t used = 0;
    const char *err = download_fmo_resource("https://fmo.simy.live/fw/notice.txt", buf.get(), 4096, &used);
    if (!err && used > 0) {
        char secret[65]{};
        if (fmo::parse_notice_jwt_secret(reinterpret_cast<const char *>(buf.get()), used, secret) &&
            fmo::set_guest_jwt_secret(secret)) {
            s_next_try_us = now + 600'000'000LL;
            ESP_LOGI("fmo_http", "Guest JWT secret refreshed from notice.txt (%u B)", static_cast<unsigned>(used));
            return true;
        }
        ESP_LOGW("fmo_http", "notice.txt had no valid #JWT secret (%u B)", static_cast<unsigned>(used));
    } else {
        ESP_LOGW("fmo_http", "Guest JWT secret refresh skipped: %s", err ? err : "empty");
    }
    s_next_try_us = now + 60'000'000LL;
    return false;
}

static bool hex64_to_bytes(const char *hex, uint8_t out[32]) {
    if (!hex || std::strlen(hex) != 64) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (unsigned i = 0; i < 32; ++i) {
        const int hi = nib(hex[2 * i]), lo = nib(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

bool fmo_http_refresh_stations(fmo::RelayList *list, const char *own_callsign, bool force) {
    if (!list) return false;
    static int64_t s_next_try_us = 0;
    const int64_t now_us = esp_timer_get_time();
    if (!force && now_us < s_next_try_us) return false;
    const uint32_t utc = time(nullptr);
    if (utc < 1700000000u || !WifiManager::GetInstance().HasStationIp()) return false;
    if (heap_caps_get_free_size(MALLOC_CAP_8BIT) < 45056) return false;
    constexpr size_t kCap = 12288;
    std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[kCap]);
    if (!buf) return false;
    size_t used = 0;
    const char *err = download_fmo_resource("https://fmo.simy.live/fw/station/active.json", buf.get(), kCap - 1, &used);
    if (err || !used) {
        ESP_LOGW("fmo_http", "active.json fetch skipped: %s", err ? err : "empty");
        s_next_try_us = now_us + 60'000'000LL;
        return false;
    }
    buf[used] = 0;
    Json root(cJSON_ParseWithLengthOpts(reinterpret_cast<const char *>(buf.get()), used + 1, nullptr, true), cJSON_Delete);
    buf.reset();
    const auto *stations = cJSON_GetObjectItemCaseSensitive(root.get(), "stations");
    if (!cJSON_IsArray(stations)) {
        s_next_try_us = now_us + 60'000'000LL;
        return false;
    }
    const uint32_t until = utc + 900u;
    bool changed = false;
    for (int pass = 0; pass < 2; ++pass) {
        const cJSON *st = nullptr;
        cJSON_ArrayForEach(st, stations) {
            if (list->count >= fmo::RelayList::capacity) break;
            if (!cJSON_IsObject(st)) continue;
            if (cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(st, "connectable"))) continue;
            const char *call = field(st, "call");
            const char *host = field(st, "url");
            const char *fp_hex = field(st, "fp");
            const char *name = field(st, "name");
            const char *eco = field(st, "ecosystem");
            const auto *uid_v = cJSON_GetObjectItemCaseSensitive(st, "uid");
            const auto *port_v = cJSON_GetObjectItemCaseSensitive(st, "port");
            if (!call || !host || !fp_hex || !cJSON_IsNumber(uid_v) || !cJSON_IsNumber(port_v)) continue;
            const bool preferred = (eco && std::strcmp(eco, "official") != 0) ||
                                   fmo::is_official_interop_relay(call) ||
                                   (own_callsign && own_callsign[0] && fmo::is_own_relay(call, own_callsign));
            if ((pass == 0) != preferred) continue;
            fmo::Relay r{};
            if (uid_v->valuedouble < 1 || uid_v->valuedouble > UINT32_MAX ||
                port_v->valuedouble < 1 || port_v->valuedouble > 65535 ||
                std::strlen(host) >= sizeof(r.host) || std::strlen(call) >= sizeof(r.callsign) ||
                !hex64_to_bytes(fp_hex, r.fingerprint)) continue;
            r.uid = static_cast<uint32_t>(uid_v->valuedouble);
            r.port = static_cast<uint16_t>(port_v->valuedouble);
            std::strcpy(r.host, host);
            std::strcpy(r.callsign, call);
            if (name && name[0]) std::snprintf(r.name, sizeof(r.name), "%s", name);
            fmo::StationStatus ss{};
            ss.valid_until = until;
            const auto *on_v = cJSON_GetObjectItemCaseSensitive(st, "online");
            const auto *pk_v = cJSON_GetObjectItemCaseSensitive(st, "peak");
            if (cJSON_IsNumber(on_v) && on_v->valuedouble >= 0) ss.online = static_cast<uint32_t>(on_v->valuedouble);
            if (cJSON_IsNumber(pk_v) && pk_v->valuedouble >= 0) ss.peak = static_cast<uint32_t>(pk_v->valuedouble);
            if (list->add(r, until, utc, &ss)) changed = true;
        }
    }
    s_next_try_us = now_us + 300'000'000LL;
    ESP_LOGI("fmo_http", "active.json synced: count=%u changed=%d", static_cast<unsigned>(list->count), changed ? 1 : 0);
    return changed;
}
#endif
