#include "fmo_link_card.h"
#include "fmo_aprs.h"
#include "fmo_host_bridge.h"
#include "fmo_link_qso.h"
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif
#include <cJSON.h>
#include <charconv>
#include <cstring>
#include <memory>
#include <unistd.h>

namespace fmo {
namespace {
constexpr char bank_a[]="/storage/fmo-link-qsl-a",bank_b[]="/storage/fmo-link-qsl-b";
constexpr char local_a[]="/storage/fmo-link-own-a",local_b[]="/storage/fmo-link-own-b";
constexpr uint32_t bank_magic=0x314c534c;
struct CardHeader {uint32_t magic,sequence,bytes,complement;};
struct StorageGuard {
    const bool acquired=fmo_storage_acquire(false)==ESP_OK;
    ~StorageGuard(){if(acquired)fmo_storage_release();}
};
bool header(FILE *file,CardHeader &h){
    if(std::fread(&h,sizeof(h),1,file)!=1||h.magic!=bank_magic||!h.sequence||
       !h.bytes||h.bytes>kLinkCardMax||h.complement!=~h.bytes)return false;
    return !std::fseek(file,0,SEEK_END)&&std::ftell(file)==long(sizeof(h)+h.bytes)&&
           !std::fseek(file,sizeof(h),SEEK_SET);
}
uint32_t bank_sequence(const char *path){
    FILE *f=std::fopen(path,"rb");if(!f)return 0;
    CardHeader h{};const bool ok=header(f,h);std::fclose(f);
    return ok?h.sequence:0;
}
bool newer(uint32_t left,uint32_t right){
    return left&&(!right||static_cast<int32_t>(left-right)>0);
}
const char *latest_bank(const char *a,const char *b){
    return newer(bank_sequence(a),bank_sequence(b))?a:b;
}
bool flat_object(std::string_view json){
    bool quoted=false;
    unsigned objects=0;
    for(char ch:json){
        if(!ch)return false;
        if(quoted){
            if(ch=='\\')return false;
            else if(ch=='"')quoted=false;
        }else if(ch=='"')quoted=true;
        else if(ch=='{'&&++objects>1)return false;
        else if(ch=='['||ch==']')return false;
    }
    return !quoted&&objects==1;
}
int hex(char c){
    if(c>='0'&&c<='9')return c-'0';
    if(c>='a'&&c<='f')return c-'a'+10;
    return -1;
}
bool uuid(const char *s){
    if(!s||std::strlen(s)!=36||s[14]!='4'||!std::strchr("89ab",s[19]))return false;
    for(unsigned i=0;i<36;++i){
        if(i==8||i==13||i==18||i==23){if(s[i]!='-')return false;}
        else if(hex(s[i])<0)return false;
    }
    return true;
}
}
void link_card_topic(uint32_t uid,bool image,char (&out)[36]){
    std::snprintf(out,sizeof(out),"RFLINK/v1/qsl/%lu/%s",static_cast<unsigned long>(uid),image?"image":"meta");
}
bool parse_link_card(std::string_view json,LinkCardMeta &out){
    if(json.empty()||json.size()>kLinkCardMetaMax||!flat_object(json))return false;
    char buffer[kLinkCardMetaMax+1];
    std::memcpy(buffer,json.data(),json.size());buffer[json.size()]=0;
    std::unique_ptr<cJSON,decltype(&cJSON_Delete)> root(
        cJSON_ParseWithLengthOpts(buffer,json.size()+1,nullptr,true),cJSON_Delete);
    if(!cJSON_IsObject(root.get()))return false;
    for(const auto *entry=root->child;entry;entry=entry->next){
        for(const auto *next=entry->next;next;next=next->next)
            if(!std::strcmp(entry->string,next->string))return false;
    }
    auto field=[&](const char *key){
        return cJSON_GetObjectItemCaseSensitive(root.get(),key);
    };
    auto integer=[&](const char *key,uint64_t max,auto &n){
        auto *value=field(key);
        uint64_t parsed=0;
        if(cJSON_IsNumber(value)){
            if(!(value->valuedouble>=1&&value->valuedouble<=max))return false;
            parsed=static_cast<uint64_t>(value->valuedouble);
            if(value->valuedouble!=parsed)return false;
        }else if(cJSON_IsString(value)){
            const char *begin=value->valuestring,*end=begin+std::strlen(begin);
            const auto result=std::from_chars(begin,end,parsed);
            if(result.ec!=std::errc{}||result.ptr!=end)return false;
        }else return false;
        if(!parsed||parsed>max)return false;
        n=parsed;
        return true;
    };
    auto str=[&](const char *key){
        auto *value=field(key);
        return cJSON_IsString(value)?value->valuestring:"";
    };
    LinkCardMeta checked;
    uint32_t version=0;
    uint64_t style_version=0;
    if(!integer("v",1,version)||std::strcmp(str("type"),"qsl.meta")||std::strcmp(str("mime"),"image/jpeg")||
       !integer("uid",UINT32_MAX,checked.uid)||!integer("bytes",kLinkCardMax,checked.bytes)||
       !integer("width",640,checked.width)||!integer("height",640,checked.height)||
       checked.width*checked.height>307200||!integer("style_version",9007199254740991ULL,style_version)||
       !uuid(str("style_id")))return false;
    const char *call=str("callsign"),*sha=str("sha256");
    const size_t length=std::strlen(call);
    if(!length||length>32||std::strlen(sha)!=64)return false;
    for(size_t i=0;i<length;++i){
        const char c=call[i];
        if(!((c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='/'||c=='-'))return false;
    }
    std::memcpy(checked.callsign,call,length);
    for(unsigned i=0;i<32;++i){
        const int hi=hex(sha[2*i]),lo=hex(sha[2*i+1]);
        if(hi<0||lo<0)return false;
        checked.digest[i]=(hi<<4)|lo;
    }
    out=checked;
    return true;
}

static bool jpeg_dimensions(FILE *file,long base,uint32_t bytes,uint32_t &width,uint32_t &height){
    if(!file||bytes<12||std::fseek(file,base+bytes-2,SEEK_SET)||std::fgetc(file)!=0xff||
       std::fgetc(file)!=0xd9||std::fseek(file,base,SEEK_SET)||std::fgetc(file)!=0xff||
       std::fgetc(file)!=0xd8)return false;
    uint32_t at=2;
    while(at+4<=bytes){
        if(std::fgetc(file)!=0xff)return false;
        int mark=std::fgetc(file);at+=2;
        while(mark==0xff&&at<bytes){mark=std::fgetc(file);++at;}
        if(mark==0xda||mark==0xd9||at+2>bytes)return false;
        const unsigned hi=std::fgetc(file),lo=std::fgetc(file);
        if(hi>255||lo>255)return false;
        const unsigned segment=(hi<<8)|lo;
        if(segment<2||segment>bytes-at)return false;
        if(mark==0xc0||mark==0xc1||mark==0xc2){
            if(segment<8||std::fgetc(file)!=8)return false;
            const unsigned hh=std::fgetc(file),hl=std::fgetc(file),wh=std::fgetc(file),wl=std::fgetc(file);
            if(hh>255||hl>255||wh>255||wl>255)return false;
            height=(hh<<8)|hl;width=(wh<<8)|wl;
            return width&&height&&width<=640&&height<=640&&width*height<=307200;
        }
        at+=segment;
        if(std::fseek(file,segment-2,SEEK_CUR))return false;
    }
    return false;
}
bool link_card_jpeg(FILE *file,long base,uint32_t bytes,uint32_t width,uint32_t height){
    uint32_t actual_width=0,actual_height=0;
    return jpeg_dimensions(file,base,bytes,actual_width,actual_height)&&
           width==actual_width&&height==actual_height;
}

LinkCardReceiver::~LinkCardReceiver(){cancel();}
void LinkCardReceiver::stop(State state){
    if(file_||(bank_&&state!=State::Saved)){
        StorageGuard lock;
        if(file_){std::fclose(file_);file_=nullptr;}
        if(lock.acquired&&bank_&&state!=State::Saved)unlink(bank_);
    }
    bank_=nullptr;
    part_=Part::None;at_=total_=0;state_=state;
}
void LinkCardReceiver::cancel(){std::lock_guard<std::mutex> guard(mutex_);stop(State::Idle);}
LinkCardReceiver::State LinkCardReceiver::state(){std::lock_guard<std::mutex> guard(mutex_);return state_;}
bool LinkCardReceiver::begin(uint32_t uid,const char *call){
    if(!link_qso_uid(uid)||!call||!link_qso_call(call))return false;
    std::lock_guard<std::mutex> guard(mutex_);
    stop(State::Idle);
    peer_=uid;meta_={};std::strcpy(call_,call);
    state_=State::WaitingMeta;
    return true;
}
bool LinkCardReceiver::open_image(){
    StorageGuard lock;
    if(!lock.acquired)return false;
    const uint32_t a=bank_sequence(bank_a),b=bank_sequence(bank_b);
    const bool a_newest=newer(a,b);
    sequence_=(a_newest?a:b)+1;if(!sequence_)sequence_=1;
    bank_=a_newest?bank_b:bank_a;
    file_=std::fopen(bank_,"w+b");
    if(!file_){bank_=nullptr;return false;}
    std::setvbuf(file_,nullptr,_IONBF,0);
    const CardHeader empty{};
    crypto_hash_sha256_init(&hash_);
    return std::fwrite(&empty,sizeof(empty),1,file_)==1;
}
bool LinkCardReceiver::save_image(){
    StorageGuard lock;
    if(!lock.acquired)return false;
    uint8_t digest[32];
    crypto_hash_sha256_final(&hash_,digest);
    const CardHeader h{bank_magic,sequence_,meta_.bytes,~meta_.bytes};
    if(sodium_memcmp(digest,meta_.digest,sizeof(digest))||
       !link_card_jpeg(file_,sizeof(h),meta_.bytes,meta_.width,meta_.height)||
       std::fseek(file_,0,SEEK_SET)||std::fwrite(&h,sizeof(h),1,file_)!=1||std::fflush(file_))return false;
    FILE *saved=file_;file_=nullptr;
    return std::fclose(saved)==0;
}
LinkCardReceiver::Result LinkCardReceiver::fragment(const char *topic,int topic_size,const char *data,int bytes,int offset,int total){
    std::lock_guard<std::mutex> guard(mutex_);
    if(state_!=State::WaitingMeta&&state_!=State::WaitingImage)return Result::Unrelated;
    auto fail=[&](){stop(State::Failed);return Result::Failed;};
    if(offset==0){
        if(topic_size<=0||!topic)return Result::Unrelated;
        char expected[36];
        link_card_topic(peer_,state_==State::WaitingImage,expected);
        if(std::string_view(topic,topic_size)!=expected)return Result::Unrelated;
        if(part_!=Part::None||total<=0)return fail();
        part_=state_==State::WaitingMeta?Part::Meta:Part::Image;
        total_=total;
        if(part_==Part::Meta&&total_>sizeof(json_))return fail();
        if(part_==Part::Image&&(total_!=meta_.bytes||!open_image()))return fail();
    }else if(part_==Part::None)return Result::Unrelated;
    else if(topic_size){
        char expected[36];
        link_card_topic(peer_,part_==Part::Image,expected);
        if(topic_size<0||!topic||std::string_view(topic,topic_size)!=expected)return fail();
    }
    if(offset<0||bytes<=0||total<0||!data||static_cast<size_t>(total)!=total_||
       static_cast<size_t>(offset)!=at_||static_cast<size_t>(bytes)>total_-at_)return fail();
    if(part_==Part::Meta)std::memcpy(json_+at_,data,bytes);
    else{
        bool wrote=false;
        {
            StorageGuard lock;
            wrote=lock.acquired&&std::fwrite(data,1,bytes,file_)==static_cast<size_t>(bytes);
        }
        if(!wrote)return fail();
        crypto_hash_sha256_update(&hash_,reinterpret_cast<const uint8_t *>(data),bytes);
    }
    at_+=bytes;
    if(at_!=total_)return Result::Consumed;
    if(part_==Part::Meta){
        if(!parse_link_card({json_,total_},meta_)||meta_.uid!=peer_||
           std::strcmp(bare_callsign(meta_.callsign),bare_callsign(call_)))return fail();
        state_=State::WaitingImage;part_=Part::None;at_=total_=0;
        return Result::SubscribeImage;
    }
    if(!save_image())return fail();
    stop(State::Saved);
    return Result::Saved;
}
FILE *open_last_link_card(uint32_t &bytes,bool local){
    const char *bank=local?latest_bank(local_a,local_b):latest_bank(bank_a,bank_b);
    FILE *file=std::fopen(bank,"rb");if(!file)return nullptr;
    CardHeader h{};
    if(!header(file,h)){std::fclose(file);return nullptr;}
    bytes=h.bytes;
    return file;
}

bool save_local_link_card(size_t length,ReadLinkCard read,void *context){
    if(!length||length>kLocalLinkCardMax||!read||fmo_storage_acquire(false)!=ESP_OK)return false;
    struct Release {~Release(){fmo_storage_release();}} release;
    const uint32_t a=bank_sequence(local_a),b=bank_sequence(local_b);
    const bool a_newest=newer(a,b);
    const char *bank=a_newest?local_b:local_a;
    FILE *file=std::fopen(bank,"w+b");
    if(!file)return false;
    bool committed=false;
    struct Close {
        FILE *file;const char *bank;bool &committed;
        ~Close(){if(file)std::fclose(file);if(!committed)unlink(bank);}
    } close{file,bank,committed};
    const CardHeader empty{};
    if(std::fwrite(&empty,sizeof(empty),1,file)!=1)return false;
    char chunk[768];
    for(size_t remaining=length;remaining;){
        const size_t cap=remaining<sizeof(chunk)?remaining:sizeof(chunk);
        const int used=read(context,chunk,cap);
        if(used<=0||static_cast<size_t>(used)>cap||std::fwrite(chunk,1,used,file)!=static_cast<size_t>(used))return false;
        remaining-=used;
    }
    uint32_t width=0,height=0,seq=(a_newest?a:b)+1;
    if(!seq)seq=1;
    const auto size=static_cast<uint32_t>(length);
    const CardHeader ready{bank_magic,seq,size,~size};
    if(!jpeg_dimensions(file,sizeof(ready),size,width,height)||std::fseek(file,0,SEEK_SET)||
       std::fwrite(&ready,sizeof(ready),1,file)!=1||std::fflush(file))return false;
    close.file=nullptr;
    committed=std::fclose(file)==0;
    return committed;
}

void LinkCardPublisher::reset(){
    state_=State::Idle;id_=0;uid_=0;
}
bool LinkCardPublisher::begin(uint32_t uid,const char *call,int64_t now,MqttPublishReceipts &receipts,Enqueue send,void *context){
    if(pending()||!link_qso_uid(uid)||!call||!link_qso_call(call)||!send)return false;
    reset();
    CardHeader h{};
    uint32_t width=0,height=0;
    std::unique_ptr<uint8_t[]> image;
    {
        StorageGuard lock;
        if(!lock.acquired)return false;
        const char *bank=latest_bank(local_a,local_b);
        std::unique_ptr<FILE,decltype(&std::fclose)> file(std::fopen(bank,"rb"),std::fclose);
        if(!file||!header(file.get(),h)||h.bytes>kLocalLinkCardMax||
           !jpeg_dimensions(file.get(),sizeof(h),h.bytes,width,height)||std::fseek(file.get(),sizeof(h),SEEK_SET))return false;
#ifdef ESP_PLATFORM
        if(heap_caps_get_free_size(MALLOC_CAP_8BIT)<h.bytes*2+32768||
           heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)<h.bytes+1024)return false;
#endif
        image.reset(new(std::nothrow) uint8_t[h.bytes]);
        if(!image||std::fread(image.get(),1,h.bytes,file.get())!=h.bytes)return false;
    }
    uint8_t digest[32],style_digest[32],style[16];
    char sha[65],uuid_text[37],style_hex[33];
    crypto_hash_sha256(digest,image.get(),h.bytes);
    // A saved image keeps its style ID across retries and reboots.
    crypto_hash_sha256_state style_hash;
    crypto_hash_sha256_init(&style_hash);
    crypto_hash_sha256_update(&style_hash,digest,sizeof(digest));
    crypto_hash_sha256_update(&style_hash,reinterpret_cast<const uint8_t *>(call),std::strlen(call));
    crypto_hash_sha256_final(&style_hash,style_digest);
    std::memcpy(style,style_digest,sizeof(style));
    style[6]=(style[6]&0x0f)|0x40;style[8]=(style[8]&0x3f)|0x80;
    sodium_bin2hex(sha,sizeof(sha),digest,sizeof(digest));
    sodium_bin2hex(style_hex,sizeof(style_hex),style,sizeof(style));
    std::snprintf(uuid_text,sizeof(uuid_text),"%.8s-%.4s-%.4s-%.4s-%.12s",
                  style_hex,style_hex+8,style_hex+12,style_hex+16,style_hex+20);
    const int size=std::snprintf(metadata_,sizeof(metadata_),
        "{\"v\":1,\"type\":\"qsl.meta\",\"uid\":%lu,\"callsign\":\"%s\",\"style_id\":\"%s\","
        "\"style_version\":%lu,\"sha256\":\"%s\",\"bytes\":%lu,\"mime\":\"image/jpeg\",\"width\":%lu,\"height\":%lu}",
        static_cast<unsigned long>(uid),call,uuid_text,static_cast<unsigned long>(h.sequence),sha,
        static_cast<unsigned long>(h.bytes),static_cast<unsigned long>(width),static_cast<unsigned long>(height));
    if(size<=0||static_cast<size_t>(size)>=sizeof(metadata_))return false;
    char topic[36];link_card_topic(uid,true,topic);
    sent_after_=receipts.mark();
    id_=send(context,topic,reinterpret_cast<const char *>(image.get()),h.bytes);
    if(id_<=0){state_=State::Failed;return false;}
    uid_=uid;deadline_=now+15'000'000;state_=State::Image;
    return true;
}
LinkCardPublisher::State LinkCardPublisher::poll(int64_t now,MqttPublishReceipts &receipts,Enqueue send,void *context){
    if(!pending())return state_;
    if(now>=deadline_||!send){state_=State::Failed;return state_;}
    if(!receipts.take(id_,sent_after_))return state_;
    if(state_==State::Metadata){state_=State::Sent;return state_;}
    char topic[36];link_card_topic(uid_,false,topic);
    sent_after_=receipts.mark();
    id_=send(context,topic,metadata_,std::strlen(metadata_));
    state_=id_>0?State::Metadata:State::Failed;
    return state_;
}
}
