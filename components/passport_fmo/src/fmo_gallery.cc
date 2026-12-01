#include "fmo_gallery.h"
#include "fmo_cloud.h"
#include "fmo_wire.h"
#include "fmo_host_bridge.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "esp_spiffs.h"
#include "nvs.h"
#include <mutex>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <algorithm>
#include <climits>
#include <dirent.h>
#include <unistd.h>
#include "lvgl.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#ifdef ESP_PLATFORM
#include "esp_rom_crc.h"
#endif
namespace fmo {
namespace {
std::mutex mutex;
std::atomic<unsigned> native_readers{0};
constexpr unsigned side=104,pixels=side*side;
constexpr const char *tmp_path="/storage/fmo-gallery.tmp";
struct Mount {bool ok;Mount(bool init=false):ok(fmo_storage_acquire(init)==ESP_OK){}~Mount(){if(ok)fmo_storage_release();}};
uint32_t update_crc(uint32_t crc,const uint8_t *p,size_t n){
#ifdef ESP_PLATFORM
    // Keep file verification on every open without bitwise CRC work on each
    // display stripe. The ROM API complements both its input and output.
    return ~esp_rom_crc32_le(~crc,p,n);
#else
    for(size_t i=0;i<n;++i){crc^=p[i];for(unsigned j=0;j<8;++j)crc=(crc>>1)^((crc&1)?0xedb88320u:0);}
    return crc;
#endif
}
bool file_crc(FILE *f,size_t *size,uint32_t *crc){
    if(std::fseek(f,0,SEEK_SET))return false;
    uint8_t b[512];*size=0;uint32_t c=0xffffffffu;
    for(;;){const size_t n=std::fread(b,1,sizeof(b),f);if(!n)break;*size+=n;if(*size>pixels*3)return false;c=update_crc(c,b,n);}
    *crc=~c;return !std::ferror(f);
}
struct NativeFile {
    Mount mount;
    FILE *file=nullptr;
    lv_image_header_t header{};
    uint32_t position=0;
    bool color=false;
    ~NativeFile(){if(file)std::fclose(file);}
};
void *native_open(lv_fs_drv_t *,const char *path,lv_fs_mode_t mode){
    if(path&&path[0]=='/')++path;
    if(mode!=LV_FS_MODE_RD||!path||std::strlen(path)!=23||
       std::strncmp(path,"fmo-g-",6)||path[10]!='-'||std::strcmp(path+19,".bin"))return nullptr;
    char id[5]{};std::memcpy(id,path+6,4);if(!gallery_id_valid(id))return nullptr;
    uint32_t revision=0;
    for(unsigned i=11;i<19;++i){
        const char c=path[i];const unsigned n=c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:16;
        if(n>15)return nullptr;
        revision=(revision<<4)|n;
    }
    if(!revision)return nullptr;
    std::unique_lock<std::mutex> lock(mutex,std::try_to_lock);
    if(!lock.owns_lock())return nullptr;
    auto f=std::unique_ptr<NativeFile>(new(std::nothrow) NativeFile);
    if(!f||!f->mount.ok)return nullptr;
    const auto disk_path=std::string("/storage/")+path;
    f->file=std::fopen(disk_path.c_str(),"rb");if(!f->file)return nullptr;
    size_t size=0;uint32_t crc=0;
    if(!file_crc(f->file,&size,&crc)||crc!=revision||(size!=pixels&&size!=pixels*3))return nullptr;
    f->color=size==pixels*3;
    f->header.magic=LV_IMAGE_HEADER_MAGIC;f->header.cf=LV_COLOR_FORMAT_RGB565A8;
    f->header.w=side;f->header.h=side;f->header.stride=side*2;
    ++native_readers;return f.release();
}
lv_fs_res_t native_close(lv_fs_drv_t *,void *p){
    // Publish the reader's departure only after fclose and mount release.
    // A directory sync may hold mutex across TLS; closing a draw must not wait
    // for that network request. New opens and all removals still take mutex.
    delete static_cast<NativeFile *>(p);--native_readers;return LV_FS_RES_OK;
}
lv_fs_res_t native_read(lv_fs_drv_t *,void *p,void *buffer,uint32_t requested,uint32_t *read){
    auto &f=*static_cast<NativeFile *>(p);auto *out=static_cast<uint8_t *>(buffer);
    constexpr uint32_t header_size=sizeof(lv_image_header_t),end=header_size+pixels*3;
    *read=0;
    while(requested&&f.position<end){
        uint32_t n=0;
        if(f.position<header_size){
            n=std::min(requested,header_size-f.position);
            std::memcpy(out,reinterpret_cast<const uint8_t *>(&f.header)+f.position,n);
        }else if(!f.color&&f.position<header_size+pixels*2){
            n=std::min(requested,header_size+pixels*2-f.position);std::memset(out,255,n);
        }else{
            n=std::min(requested,end-f.position);
            const uint32_t offset=f.position-header_size-(f.color?0:pixels*2);
            if(std::fseek(f.file,offset,SEEK_SET))return LV_FS_RES_FS_ERR;
            const size_t got=std::fread(out,1,n,f.file);
            if(got!=n)return LV_FS_RES_FS_ERR;
        }
        requested-=n;f.position+=n;out+=n;*read+=n;
    }
    return LV_FS_RES_OK;
}
lv_fs_res_t native_seek(lv_fs_drv_t *,void *p,uint32_t position,lv_fs_whence_t whence){
    auto &f=*static_cast<NativeFile *>(p);constexpr uint32_t end=sizeof(lv_image_header_t)+pixels*3;
    uint64_t next=position;
    if(whence==LV_FS_SEEK_CUR)next+=f.position;
    else if(whence==LV_FS_SEEK_END)next+=end;
    else if(whence!=LV_FS_SEEK_SET)return LV_FS_RES_INV_PARAM;
    if(next>end)return LV_FS_RES_INV_PARAM;
    f.position=static_cast<uint32_t>(next);return LV_FS_RES_OK;
}
lv_fs_res_t native_tell(lv_fs_drv_t *,void *p,uint32_t *position){
    *position=static_cast<NativeFile *>(p)->position;return LV_FS_RES_OK;
}
std::string image_path(const char *id,uint32_t revision){char suffix[16];std::snprintf(suffix,sizeof(suffix),"-%08lx.bin",(unsigned long)revision);return std::string("/storage/fmo-g-")+id+suffix;}
std::string display_path(const char *id,uint32_t revision){
    auto path=image_path(id,revision);path[path.find("fmo-g-")+4]='d';return path;
}
bool display_read(const std::string &path,uint32_t revision,uint8_t *image){
    FILE *f=std::fopen(path.c_str(),"rb");if(!f)return false;
    struct Close {FILE *f;~Close(){std::fclose(f);}} close{f};
    uint32_t header[3]{};
    if(std::fread(header,1,sizeof(header),f)!=sizeof(header)||
       header[0]!=0x31444746u||header[1]!=revision)return false; // FGD1
    uint8_t chunk[512];uint32_t crc=0xffffffffu;size_t size=0;
    for(;;){
        const auto n=std::fread(chunk,1,sizeof(chunk),f);if(!n)break;
        size+=n;if(size>kStampImageBytes)return false;crc=update_crc(crc,chunk,n);
    }
    if(std::ferror(f)||size!=kStampImageBytes||~crc!=header[2]||
       std::fseek(f,sizeof(header),SEEK_SET))return false;
    return std::fread(image,1,kStampImageBytes,f)==kStampImageBytes;
}
void display_write(const std::string &path,uint32_t revision,const uint8_t *image){
    size_t total=0,used=0;
    if(esp_spiffs_info("storage",&total,&used)!=ESP_OK||used>total||total-used<65536+kStampImageBytes)return;
    const uint32_t header[3]={0x31444746u,revision,crc32(image,kStampImageBytes)};
    const auto tmp=path+".tmp";FILE *f=std::fopen(tmp.c_str(),"wb");if(!f)return;
    bool ok=std::fwrite(header,1,sizeof(header),f)==sizeof(header)&&
            std::fwrite(image,1,kStampImageBytes,f)==kStampImageBytes&&std::fflush(f)==0;
    if(std::fclose(f))ok=false;
    if(ok){std::remove(path.c_str());ok=std::rename(tmp.c_str(),path.c_str())==0;}
    if(!ok)std::remove(tmp.c_str());
}
const char *bank_path(unsigned bank){return bank?"/storage/fmo-gallery1.txt":"/storage/fmo-gallery0.txt";}
int read_selector(uint8_t metadata[12]){
    nvs_handle_t h;auto e=nvs_open("fmo_os",NVS_READONLY,&h);if(e==ESP_ERR_NVS_NOT_FOUND)return 0;if(e!=ESP_OK)return -1;
    size_t n=12;e=nvs_get_blob(h,"gal_idx",metadata,&n);nvs_close(h);
    if(e==ESP_ERR_NVS_NOT_FOUND)return 0;
    return e==ESP_OK&&n==12&&!std::memcmp(metadata,"FGI1",4)&&metadata[4]<=1&&!metadata[5]&&!metadata[6]&&!metadata[7]?1:-1;
}
bool load_locked(GalleryList *out){
    uint8_t metadata[12];if(read_selector(metadata)!=1)return false;
    FILE *f=std::fopen(bank_path(metadata[4]),"rb");if(!f)return false;std::string s;char b[512];
    for(;;){size_t n=std::fread(b,1,sizeof(b),f);if(!n)break;if(s.size()+n>16384){std::fclose(f);return false;}s.append(b,n);}
    bool ok=!std::ferror(f);std::fclose(f);
    uint32_t expected=0;for(unsigned i=0;i<4;++i)expected|=uint32_t(metadata[8+i])<<(8*i);
    return ok&&expected==crc32(reinterpret_cast<const uint8_t *>(s.data()),s.size())&&parse_gallery_ids(s.data(),s.size(),out);
}
bool download(const char *url,const char *path,size_t limit,std::string *error){
    auto fail=[&](const char *s){if(error)*error=s;std::remove(path);return false;};
    esp_http_client_config_t cfg{};cfg.url=url;cfg.crt_bundle_attach=esp_crt_bundle_attach;cfg.disable_auto_redirect=true;
    cfg.timeout_ms=5000;cfg.buffer_size=512;cfg.buffer_size_tx=512;
    auto c=esp_http_client_init(&cfg);if(!c)return fail("图鉴连接内存不足");
    struct Close {esp_http_client_handle_t c;~Close(){esp_http_client_cleanup(c);}} close{c};
    const int64_t deadline=esp_timer_get_time()+20000000;
    if(esp_http_client_open(c,0)!=ESP_OK)return fail("图鉴服务连接失败");
    const auto len=esp_http_client_fetch_headers(c);
    if(len<0||esp_http_client_get_status_code(c)!=200||static_cast<uint64_t>(len)>limit)return fail("图鉴响应状态或长度无效");
    FILE *f=std::fopen(path,"wb");if(!f)return fail("图鉴暂存失败");
    size_t got=0;uint8_t b[512];bool ok=true;
    for(;;){
        if(esp_timer_get_time()>=deadline){ok=false;break;}
        const int n=esp_http_client_read(c,reinterpret_cast<char *>(b),sizeof(b));
        if(n<0){ok=false;break;}if(!n){ok=esp_http_client_is_complete_data_received(c);break;}
        got+=n;if(got>limit||std::fwrite(b,1,n,f)!=static_cast<size_t>(n)){ok=false;break;}
    }
    if(std::fclose(f))ok=false;
    return ok?true:fail("图鉴下载不完整、超时或存储不足");
}
bool row(FILE *f,unsigned y,bool color,uint8_t rgb[side*2],uint8_t alpha[side]){
    if(color){if(std::fseek(f,y*side*2,SEEK_SET)||std::fread(rgb,1,side*2,f)!=side*2)return false;}
    if(std::fseek(f,(color?pixels*2:0)+y*side,SEEK_SET)||std::fread(alpha,1,side,f)!=side)return false;
    return true;
}
unsigned bucket(const uint8_t *rgb,unsigned x,bool color){
    if(!color)return 255;
    uint16_t v=uint16_t(rgb[x*2])|uint16_t(rgb[x*2+1])<<8;
    return ((v>>13)<<5)|(((v>>8)&7)<<2)|((v>>3)&3);
}
void bucket_rgb(unsigned b,int &r,int &g,int &blue){r=((b>>5)&7)*255/7;g=((b>>2)&7)*255/7;blue=(b&3)*255/3;}
}
int GalleryList::find(const char *id)const{if(!id)return -1;for(unsigned i=0;i<count&&i<capacity;++i)if(!std::strcmp(entries[i].id,id))return i;return -1;}
bool gallery_id_valid(const char *id){return id&&std::strlen(id)==4&&(id[0]=='C'||id[0]=='P'||id[0]=='G')&&id[1]>='0'&&id[1]<='9'&&id[2]>='0'&&id[2]<='9'&&id[3]>='0'&&id[3]<='9'&&std::strcmp(id+1,"000");}
bool parse_gallery_ids(const char *text,size_t size,GalleryList *out){
    if(!text||!out||size>16384||std::memchr(text,0,size))return false;
    GalleryList a;bool all=false,mine=false;std::string owned,pub,ever,rev;
    size_t at=0;
    while(at<size){
        size_t start=at;while(at<size&&text[at]!='\n')++at;std::string s(text+start,at-start);if(at<size)++at;if(!s.empty()&&s.back()=='\r')s.pop_back();
        auto eq=s.find('=');if(eq==std::string::npos){if(s.empty())continue;return false;}
        const auto key=s.substr(0,eq),value=s.substr(eq+1);
        if(key=="all"){if(all)return false;all=true;size_t p=0;while(p<value.size()){size_t z=value.find(',',p);if(z==std::string::npos)z=value.size();auto id=value.substr(p,z-p);if(!gallery_id_valid(id.c_str())||a.find(id.c_str())>=0||a.count==a.capacity)return false;std::strcpy(a.entries[a.count++].id,id.c_str());p=z+1;}}
        else if(key=="mine"){if(mine)return false;mine=true;owned=value;}
        else if(key=="pub")pub=value;else if(key=="ever")ever=value;else if(key=="rev")rev=value;
        else if(key!="bk")return false;
    }
    if(!all||!mine)return false;
    auto flags=[&](const std::string &s,unsigned mode){
        size_t p=0;while(p<s.size()){size_t z=s.find(',',p);if(z==std::string::npos)z=s.size();auto id=s.substr(p,z-p);int i=a.find(id.c_str());if(i<0){if(mode==2&&gallery_id_valid(id.c_str())){p=z+1;continue;}return false;}auto &e=a.entries[i];if(mode==0)e.mine=true;else if(mode==1)e.pub=true;else e.ever=true;p=z+1;}return true;
    };
    if(!flags(owned,0)||!flags(pub,1)||!flags(ever,2))return false;
    size_t p=0;while(p<rev.size()){
        size_t z=rev.find(',',p);if(z==std::string::npos)z=rev.size();auto item=rev.substr(p,z-p);auto colon=item.find(':');if(colon!=4)return false;
        int i=a.find(item.substr(0,4).c_str());auto hex=item.substr(5);if(i<0||hex.empty()||hex.size()>8||a.entries[i].revision)return false;
        uint32_t v=0;for(char c:hex){unsigned n=c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:c>='A'&&c<='F'?c-'A'+10:16;if(n>15)return false;v=(v<<4)|n;}if(!v)return false;a.entries[i].revision=v;p=z+1;
    }
    for(unsigned i=0;i<a.count;++i)if(!a.entries[i].revision)return false;
    *out=a;return true;
}
bool gallery_load_list(GalleryList *out){std::lock_guard<std::mutex> lock(mutex);Mount m;return m.ok&&load_locked(out);}
bool gallery_sync(const char *call,std::string *error){
    if(!cloud_call_valid(call)){if(error)*error="请先设置呼号";return false;}
    std::lock_guard<std::mutex> lock(mutex);Mount m(true);if(!m.ok){if(error)*error="图鉴存储不可用";return false;}
    uint8_t metadata[12]{};const int previous=read_selector(metadata);if(previous<0){if(error)*error="现有图鉴索引不可读，未覆盖原数据";return false;}
    std::string url="https://fmo.simy.live/stamp/ids?call=";url+=call;
    if(!download(url.c_str(),tmp_path,16384,error))return false;
    FILE *f=std::fopen(tmp_path,"rb");if(!f)return false;std::string text;char b[512];for(;;){size_t n=std::fread(b,1,sizeof(b),f);if(!n)break;text.append(b,n);}bool ok=!std::ferror(f);std::fclose(f);
    auto list=std::make_unique<GalleryList>();ok=ok&&parse_gallery_ids(text.data(),text.size(),list.get());
    if(!ok){std::remove(tmp_path);if(error)*error="图鉴列表不完整，保留原列表";return false;}
    const uint32_t crc=crc32(reinterpret_cast<const uint8_t *>(text.data()),text.size());
    uint32_t old_crc=0;for(unsigned i=0;i<4;++i)old_crc|=uint32_t(metadata[8+i])<<(8*i);
    if(previous&&old_crc==crc){
        auto old=std::make_unique<GalleryList>();
        if(old&&load_locked(old.get())){std::remove(tmp_path);return true;}
    }
    const unsigned bank=previous?(metadata[4]^1u):0;
    std::remove(bank_path(bank));
    if(std::rename(tmp_path,bank_path(bank))){std::remove(tmp_path);if(error)*error="图鉴列表保存失败";return false;}
    // Select the verified inactive bank with a single NVS value after the
    // complete file exists. SPIFFS rename does not replace an existing file.
    std::memset(metadata,0,sizeof(metadata));std::memcpy(metadata,"FGI1",4);metadata[4]=bank;
    for(unsigned i=0;i<4;++i)metadata[8+i]=crc>>(8*i);
    nvs_handle_t h;if(nvs_open("fmo_os",NVS_READWRITE,&h)!=ESP_OK){if(error)*error="图鉴索引保存失败";return false;}
    auto e=nvs_set_blob(h,"gal_idx",metadata,sizeof(metadata));if(e==ESP_OK)e=nvs_commit(h);nvs_close(h);
    if(e!=ESP_OK){if(error)*error="图鉴索引提交未确认";return false;}
    // Removed or revised IDs cannot render from old cache; keep files until a
    // later pull so a transient server mistake does not destroy local artwork.
    return true;
}
bool gallery_pull(const char *id,std::string *error){
    if(!gallery_id_valid(id)){if(error)*error="图鉴编号无效";return false;}
    std::lock_guard<std::mutex> lock(mutex);Mount m(true);if(!m.ok){if(error)*error="图鉴存储不可用";return false;}
    auto list=std::make_unique<GalleryList>();if(!load_locked(list.get())){if(error)*error="请先同步图鉴列表";return false;}
    const int slot=list->find(id);if(slot<0){if(error)*error="此图案已不在服务器列表";return false;}
    const auto path=image_path(id,list->entries[slot].revision);
    if(FILE *cached=std::fopen(path.c_str(),"rb")){
        size_t n=0;uint32_t crc=0;const bool good=file_crc(cached,&n,&crc)&&(n==pixels||n==pixels*3)&&crc==list->entries[slot].revision;std::fclose(cached);
        if(good)return true;
        if(native_readers){if(error)*error="图鉴正在显示，请稍后重试";return false;}
        std::remove(path.c_str());
    }
    if(native_readers){if(error)*error="图鉴正在显示，请稍后重试";return false;}
    size_t total=0,used=0;if(esp_spiffs_info("storage",&total,&used)!=ESP_OK||used>total||total-used<65536){if(error)*error="图鉴存储空间不足，请清理本地图鉴缓存";return false;}
    // Stage a new revision before deleting the old one, even at the cache cap.
    const std::string prefix=std::string("fmo-g-")+id+"-";
    DIR *dir=opendir("/storage");unsigned count=0;bool replacing=false;std::string obsolete;
    if(!dir){if(error)*error="图鉴缓存目录不可读";return false;}
    while(auto *e=readdir(dir)){
        if(!std::strncmp(e->d_name,"fmo-g-",6)){
            ++count;
            char cached_id[5]{};unsigned cached_revision=0;
            if(std::sscanf(e->d_name,"fmo-g-%4[CPG0-9]-%8x.bin",cached_id,&cached_revision)==2&&gallery_id_valid(cached_id)){
                const int cached_slot=list->find(cached_id);
                if(cached_slot<0||list->entries[cached_slot].revision!=cached_revision)
                    obsolete=std::string("/storage/")+e->d_name;
            }
        }
        if(!std::strncmp(e->d_name,prefix.c_str(),prefix.size()))replacing=true;
    }
    closedir(dir);
    if(count>=24&&!replacing&&obsolete.empty()){if(error)*error="图鉴缓存已满（24枚），请先清理";return false;}
    std::string url="https://fmo.simy.live/stamp/raw/";url+=id;url+=".bin";
    if(!download(url.c_str(),tmp_path,pixels*3,error))return false;
    FILE *f=std::fopen(tmp_path,"rb");size_t n=0;uint32_t crc=0;bool ok=f&&file_crc(f,&n,&crc)&&(n==pixels||n==pixels*3)&&crc==list->entries[slot].revision;if(f)std::fclose(f);
    if(!ok){std::remove(tmp_path);if(error)*error="图案长度或CRC与列表不符，保留原图案";return false;}
    if(std::rename(tmp_path,path.c_str())){std::remove(tmp_path);if(error)*error="图案保存失败";return false;}
    if(count>=24&&!replacing&&!obsolete.empty()){
        std::remove(obsolete.c_str());
        const auto at=obsolete.find("fmo-g-");if(at!=std::string::npos)obsolete[at+4]='d';
        std::remove(obsolete.c_str());
    }
    dir=opendir("/storage");
    if(dir){
        while(auto *e=readdir(dir))if(!std::strncmp(e->d_name,prefix.c_str(),prefix.size())){
            const std::string old=std::string("/storage/")+e->d_name;
            if(old!=path)std::remove(old.c_str());
        }
        closedir(dir);
    }
    // Derived displays follow the source revision. Reclaim only this ID's
    // obsolete displays after the new raw image has passed CRC and committed.
    dir=opendir("/storage");const auto derived_prefix=std::string("fmo-d-")+id+"-";
    if(dir){
        while(auto *e=readdir(dir))if(!std::strncmp(e->d_name,derived_prefix.c_str(),derived_prefix.size()))
            std::remove((std::string("/storage/")+e->d_name).c_str());
        closedir(dir);
    }
    return true;
}
bool gallery_clear(){
    std::lock_guard<std::mutex> lock(mutex);Mount m;if(!m.ok)return false;
    if(native_readers)return false;
    DIR *dir=opendir("/storage");if(!dir)return false;bool ok=true;
    while(auto *e=readdir(dir))if(!std::strncmp(e->d_name,"fmo-g-",6)||!std::strncmp(e->d_name,"fmo-d-",6)){std::string path="/storage/";path+=e->d_name;if(std::remove(path.c_str()))ok=false;}
    closedir(dir);return ok;
}
bool gallery_prefetch(unsigned *cursor,bool *more,std::string *error){
    auto list=std::make_unique<GalleryList>();
    if(!list||!gallery_load_list(list.get()))return false;
    StampConfig selected;load_stamp_config(&selected);
    auto rank=[&](const GalleryEntry &e){return !std::strcmp(e.id,selected.style_id)?4:e.mine?3:e.ever?2:e.pub?1:0;};
    std::stable_sort(list->entries,list->entries+list->count,[&](const GalleryEntry &a,const GalleryEntry &b){return rank(a)>rank(b);});
    const unsigned limit=std::min(list->count,24u);
    // Skip already verified local images in the same turn. A populated
    // catalogue must not cause 24 redundant TLS/memory pauses after each sync.
    while(*cursor<limit){
        const auto &entry=list->entries[*cursor];
        bool cached=false;
        {
            std::lock_guard<std::mutex> lock(mutex);Mount m;
            FILE *f=m.ok?std::fopen(image_path(entry.id,entry.revision).c_str(),"rb"):nullptr;
            if(f){size_t n=0;uint32_t crc=0;
                cached=file_crc(f,&n,&crc)&&(n==pixels||n==pixels*3)&&crc==entry.revision;
                std::fclose(f);
            }
        }
        if(!cached)break;
        ++*cursor;
    }
    *more=*cursor<limit;
    if(!*more)return true;
    if(!gallery_pull(list->entries[*cursor].id,error))return false;
    ++*cursor;*more=*cursor<limit;return true;
}
bool gallery_render(const char *id,uint8_t image[kStampImageBytes]){
    if(!image||!gallery_id_valid(id))return false;
    std::unique_lock<std::mutex> lock(mutex,std::try_to_lock);
    if(!lock.owns_lock())return false;
    Mount m;if(!m.ok)return false;
    auto list=std::make_unique<GalleryList>();if(!load_locked(list.get()))return false;
    const int i=list->find(id);if(i<0)return false;
    const auto derived=display_path(id,list->entries[i].revision);
    if(display_read(derived,list->entries[i].revision,image))return true;
    FILE *f=std::fopen(image_path(id,list->entries[i].revision).c_str(),"rb");if(!f)return false;
    struct Close {FILE *f;~Close(){std::fclose(f);}} close{f};
    size_t n=0;uint32_t crc=0;if(!file_crc(f,&n,&crc)||crc!=list->entries[i].revision||(n!=pixels&&n!=pixels*3))return false;
    const bool color=n==pixels*3;uint8_t rgb[side*2],alpha[side];uint16_t hist[256]{};
    for(unsigned y=0;y<side;++y){if(!row(f,y,color,rgb,alpha))return false;for(unsigned x=0;x<side;++x)if(alpha[x]>=128)++hist[bucket(rgb,x,color)];}
    int colors[16][3]{};std::memset(image,0,kStampImageBytes);
    for(unsigned k=1;k<16;++k){unsigned best=0;for(unsigned b=1;b<256;++b)if(hist[b]>hist[best])best=b;hist[best]=0;bucket_rgb(best,colors[k][0],colors[k][1],colors[k][2]);auto *p=image+k*4;p[0]=colors[k][2];p[1]=colors[k][1];p[2]=colors[k][0];p[3]=255;}
    for(unsigned y=0;y<kStampHeight;++y){
        if(!row(f,y*side/kStampHeight,color,rgb,alpha))return false;
        for(unsigned x=0;x<kStampWidth;++x){
            unsigned source=x*side/kStampWidth,index=0;
            if(alpha[source]>=128){int r,g,b;bucket_rgb(bucket(rgb,source,color),r,g,b);int distance=INT_MAX;
                for(unsigned k=1;k<16;++k){int dr=r-colors[k][0],dg=g-colors[k][1],db=b-colors[k][2];int d=dr*dr+dg*dg+db*db;if(d<distance){distance=d;index=k;}}}
            auto &v=image[kStampPaletteBytes+(y*kStampWidth+x)/2];if(x&1)v|=index;else v=index<<4;
        }
    }
    display_write(derived,list->entries[i].revision,image);
    return true;
}
bool gallery_native_source(const char *id,char path[32]){
    if(!path||!gallery_id_valid(id))return false;
    {
        std::unique_lock<std::mutex> lock(mutex,std::try_to_lock);
        if(!lock.owns_lock())return false;
        Mount m;if(!m.ok)return false;
        auto list=std::make_unique<GalleryList>();if(!list||!load_locked(list.get()))return false;
        const int i=list->find(id);if(i<0)return false;
        std::snprintf(path,32,"F:/fmo-g-%s-%08lx.bin",id,(unsigned long)list->entries[i].revision);
    }
    auto *driver=lv_fs_get_drv('F');
    if(driver&&driver->open_cb!=native_open)return false;
    if(!driver){
        driver=static_cast<lv_fs_drv_t *>(lv_malloc(sizeof(lv_fs_drv_t)));if(!driver)return false;
        lv_fs_drv_init(driver);driver->letter='F';driver->open_cb=native_open;
        driver->close_cb=native_close;driver->read_cb=native_read;
        driver->seek_cb=native_seek;driver->tell_cb=native_tell;
        driver->remove_cb=[](lv_fs_drv_t *p){lv_free(p);};
        lv_fs_drv_register(driver);
    }
    // Drop cached metadata: a cleared or corrupt raw file must not be accepted
    // just because an earlier draw used the same path and revision.
    lv_image_cache_drop(path);
    lv_image_header_t header{};
    return lv_image_decoder_get_info(path,&header)==LV_RESULT_OK;
}
}
