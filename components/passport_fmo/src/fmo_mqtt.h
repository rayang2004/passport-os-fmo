#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <memory>
#include <new>
namespace fmo {
enum class MqttConnection { Connecting, Online, AuthenticationRejected, BrokerRejected, TransportFailed, Disconnected, LocalSetupFailed };
enum class MqttKind { None, Voice, NodeConnections, MuteList, ServerInfo, Direct };
// One MQTT PUBLISH is fragmented serially by esp-mqtt. Topics on the first
// fragment are authoritative; a new first fragment always abandons old data.
struct MqttInbox {
    char last_topic[256]{};
    size_t size=0,at=0;
    MqttKind kind=MqttKind::None;
    void reset(){size=at=0;kind=MqttKind::None;}
    static MqttKind route(const char *topic,size_t n){
        if(!topic)return MqttKind::None;
        if(n==7&&!std::memcmp(topic,"FMO/RAW",7))return MqttKind::Voice;
        if(n>7&&n<=17&&!std::memcmp(topic,"FMO/DM/",7)){
            uint64_t uid=0;
            for(size_t i=7;i<n;++i){if(topic[i]<'0'||topic[i]>'9')return MqttKind::None;uid=uid*10+topic[i]-'0';}
            return uid&&uid<=UINT32_MAX?MqttKind::Direct:MqttKind::None;
        }
        if(n==15&&!std::memcmp(topic,"FMO/SERVER_INFO",15))return MqttKind::ServerInfo;
        constexpr char mute_prefix[]="FMO/REGU/MUTELIST/";
        constexpr size_t mp=sizeof(mute_prefix)-1;
        if((n>mp&&!std::memcmp(topic,mute_prefix,mp))||
           (n==mp-1&&!std::memcmp(topic,mute_prefix,mp-1)))return MqttKind::MuteList;
        constexpr char prefix[]="$SYS/brokers/",suffix[]="/stats/connections/count";
        constexpr size_t a=sizeof(prefix)-1,b=sizeof(suffix)-1;
        if(n<=a+b||std::memcmp(topic,prefix,a)||std::memcmp(topic+n-b,suffix,b))return MqttKind::None;
        for(size_t i=a;i<n-b;++i){const unsigned char c=topic[i];if(c<=32||c==127||c=='/'||c=='+'||c=='#')return MqttKind::None;}
        return MqttKind::NodeConnections;
    }
    MqttKind feed(const char *name,int name_size,const char *data,int bytes,int offset,int total,uint8_t *buffer,size_t capacity){
        if(name_size<0||bytes<0||offset<0||total<0||static_cast<size_t>(total)>capacity||!buffer||(!data&&bytes)){reset();return MqttKind::None;}
        if(!offset){
            reset();
            if(!name||!name_size||static_cast<size_t>(name_size)>=sizeof(last_topic)||static_cast<size_t>(total)>capacity)return MqttKind::None;
            kind=route(name,name_size);
            if(kind==MqttKind::None||(total==0&&kind!=MqttKind::MuteList)||(kind==MqttKind::NodeConnections&&total>10)||(kind==MqttKind::MuteList&&total>416)||(kind==MqttKind::ServerInfo&&total<6)){reset();return MqttKind::None;}
            std::memcpy(last_topic,name,name_size);last_topic[name_size]=0;size=total;
        }else if(name_size&&(static_cast<size_t>(name_size)!=std::strlen(last_topic)||!name||std::memcmp(name,last_topic,name_size))){reset();return MqttKind::None;}
        if(kind==MqttKind::None||size!=static_cast<size_t>(total)||at!=static_cast<size_t>(offset)||static_cast<size_t>(bytes)>size-at){reset();return MqttKind::None;}
        if(bytes)std::memcpy(buffer+at,data,bytes);
        at+=bytes;
        if(at!=size)return MqttKind::None;
        const auto result=kind;reset();return result;
    }
};
// Relay-published regulation mute list (FMO Passport v0.6.14: FMO/REGU/MUTELIST/<CALL>).
// Non-empty retained payload mutes the callsign; empty retained payload unmutes it.
struct MuteList {
    static constexpr unsigned capacity=32;
    mutable std::mutex mu;
    struct Rows {char entries[capacity][13]{};};
    std::unique_ptr<Rows> rows;
    unsigned count=0;
    static void normalize(const char *src,size_t len,char out[13]){
        out[0]=0;
        if(!src||!len)return;
        if(len>=5&&(src[0]=='P'||src[0]=='p')&&(src[1]=='-'||src[1]=='.')){src+=2;len-=2;}
        size_t n=0;
        for(size_t i=0;i<len&&n<12;++i){
            unsigned char c=static_cast<unsigned char>(src[i]);
            if(c=='-'&&n>=3)break;
            if(c>='a'&&c<='z')c=c-'a'+'A';
            if(!((c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='/')){out[0]=0;return;}
            out[n++]=static_cast<char>(c);
        }
        if(n<3){out[0]=0;return;}
        out[n]=0;
    }
    void reset(){
        std::lock_guard<std::mutex> lock(mu);
        count=0;rows.reset();
    }
    bool apply_topic(const char *topic,const uint8_t *payload,size_t payload_len){
        constexpr char prefix[]="FMO/REGU/MUTELIST/";
        constexpr size_t p=sizeof(prefix)-1;
        if(topic&&!std::strcmp(topic,"FMO/REGU/MUTELIST")){
            if(payload_len>416||(!payload&&payload_len))return false;
            char parsed[capacity][13]{};unsigned n=0;size_t at=0;
            while(at<payload_len){
                const size_t start=at;while(at<payload_len&&payload[at]!=',')++at;
                const size_t len=at-start;if(at<payload_len)++at;
                if(!len||len>14||n==capacity)return false;
                normalize(reinterpret_cast<const char *>(payload+start),len,parsed[n]);
                if(!parsed[n][0])return false;
                for(unsigned j=0;j<n;++j)if(!std::strcmp(parsed[j],parsed[n]))return false;
                ++n;
            }
            std::lock_guard<std::mutex> lock(mu);
            if(n&&!rows){rows.reset(new(std::nothrow) Rows);if(!rows)return false;}
            if(n)std::memcpy(rows->entries,parsed,sizeof(parsed));else rows.reset();
            count=n;return true;
        }
        if(!topic||std::strncmp(topic,prefix,p)!=0)return false;
        const char *sub=topic+p;
        const size_t slen=std::strlen(sub);
        if(!slen||std::strchr(sub,'/'))return false;
        char call[13]{};
        normalize(sub,slen,call);
        if(!call[0])return false;
        bool muted=(payload_len>0);
        if(muted&&payload){
            if((payload_len==1&&payload[0]=='0')||(payload_len==3&&!std::memcmp(payload,"del",3))||(payload_len==5&&!std::memcmp(payload,"false",5)))muted=false;
        }
        std::lock_guard<std::mutex> lock(mu);
        int idx=-1;
        for(unsigned i=0;i<count;++i)if(!std::strcmp(rows->entries[i],call)){idx=int(i);break;}
        if(muted){
            if(idx>=0)return true;
            if(!rows){rows.reset(new(std::nothrow) Rows);if(!rows)return false;}
            if(count>=capacity){
                std::memmove(rows->entries,rows->entries+1,(capacity-1)*sizeof(rows->entries[0]));
                count=capacity-1;
            }
            std::strcpy(rows->entries[count++],call);
            return true;
        }
        if(idx>=0){
            for(unsigned i=unsigned(idx)+1;i<count;++i)std::strcpy(rows->entries[i-1],rows->entries[i]);
            --count;
            if(!count)rows.reset();
        }
        return true;
    }
    bool is_muted(const char *callsign)const{
        if(!callsign||!*callsign)return false;
        char call[13]{};
        normalize(callsign,std::strlen(callsign),call);
        if(!call[0])return false;
        std::lock_guard<std::mutex> lock(mu);
        for(unsigned i=0;i<count;++i)if(!std::strcmp(rows->entries[i],call))return true;
        return false;
    }
    unsigned size()const{
        std::lock_guard<std::mutex> lock(mu);
        return count;
    }
    unsigned snapshot(char out[capacity][13])const{
        std::lock_guard<std::mutex> lock(mu);
        std::memset(out,0,capacity*13);
        if(rows)std::memcpy(out,rows->entries,sizeof(rows->entries));
        return count;
    }
};
inline bool node_connection_count(const uint8_t *text,size_t n,uint32_t *out){
    if(!text||!out||!n||n>10)return false;
    uint64_t value=0;
    for(size_t i=0;i<n;++i){if(text[i]<'0'||text[i]>'9')return false;value=value*10+text[i]-'0';if(value>UINT32_MAX)return false;}
    *out=static_cast<uint32_t>(value);return true;
}
// A broker-node connection count is not a count of human operators. The
// latest received node wins; do not sum unknown cluster membership.
struct NodeConnections {
    std::atomic<uint32_t> stamp{0},value{0};
    void reset(){stamp.store(0,std::memory_order_release);}
    void update(uint32_t count,int64_t now_us){
        if(now_us<0){reset();return;}
        stamp.store(0,std::memory_order_release);value.store(count,std::memory_order_relaxed);
        stamp.store(static_cast<uint32_t>(now_us/1000000)+1,std::memory_order_release);
    }
    bool read(int64_t now_us,uint32_t *count)const{
        if(!count||now_us<0)return false;
        const auto before=stamp.load(std::memory_order_acquire);if(!before)return false;
        const auto result=value.load(std::memory_order_relaxed),after=stamp.load(std::memory_order_acquire);
        const uint64_t now=uint64_t(now_us)/1000000+1;
        if(before!=after||now<before||now-before>120)return false;
        *count=result;return true;
    }
};
// v0.6.18 callback at 0x4200a968: big-endian u16 online at byte 0,
// peak at byte 4, both <=1024. Bytes 2..3 are reserved.
struct ServerInfo {
    std::mutex mu;
    uint16_t online=0,peak=0;
    int64_t received_us=-1;
    void reset(){std::lock_guard<std::mutex> lock(mu);received_us=-1;}
    bool update(const uint8_t *data,size_t n,int64_t now){
        if(!data||n<6||now<0)return false;
        const uint16_t a=(uint16_t(data[0])<<8)|data[1],b=(uint16_t(data[4])<<8)|data[5];
        if(a>1024||b>1024)return false;
        std::lock_guard<std::mutex> lock(mu);online=a;peak=b;received_us=now;return true;
    }
    bool read(int64_t now,uint32_t *a,uint32_t *b){
        std::lock_guard<std::mutex> lock(mu);
        if(!a||!b||received_us<0||now<received_us||now-received_us>120000000)return false;
        *a=online;*b=peak;return true;
    }
};
}
