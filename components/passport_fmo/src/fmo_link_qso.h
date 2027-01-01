#pragma once
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string_view>
#ifdef ESP_PLATFORM
#include "fmo_link_card.h"
#endif

namespace fmo {
constexpr size_t kLinkQsoBytes=264;
constexpr char kLinkQsoPrefix[]="FMO/QSO/UID/";
constexpr int64_t kLinkQsoTurnGapUs=30'000'000;
constexpr int64_t kLinkQsoAckUs=60'000'000;
enum class LinkQsoKind : uint8_t { Request, Ack };
struct LinkQsoFrame {
    uint32_t uid=0;
    uint64_t utc=0;
    LinkQsoKind kind=LinkQsoKind::Request;
    char call[16]{};
    char grid[7]{};
};
inline bool link_qso_uid(uint32_t uid){return uid&&uid<=0x7fffffff;}
inline void link_qso_topic(uint32_t uid,char (&topic)[24]){
    std::snprintf(topic,sizeof(topic),"%s%lu",kLinkQsoPrefix,static_cast<unsigned long>(uid));
}
inline bool link_qso_topic_matches(std::string_view topic,uint32_t uid){
    if(!link_qso_uid(uid))return false;
    char name[24];
    link_qso_topic(uid,name);
    return topic==name;
}
inline bool link_qso_call(std::string_view call){
    if(call.empty()||call.size()>15)return false;
    for(char c:call)if(!((c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='/'||c=='-'))return false;
    return true;
}
inline bool link_qso_grid(std::string_view grid){
    const auto letter=[](char c,char last){return (c>='A'&&c<=last)||(c>='a'&&c<=last+32);};
    return (grid.size()==4||grid.size()==6)&&letter(grid[0],'R')&&letter(grid[1],'R')&&
           grid[2]>='0'&&grid[2]<='9'&&grid[3]>='0'&&grid[3]<='9'&&
           (grid.size()==4||(letter(grid[4],'X')&&letter(grid[5],'X')));
}
inline bool link_qso_fresh(uint64_t utc,uint64_t now){
    return utc>=1700000000&&now>=1700000000&&(utc>now?utc-now:now-utc)<=300;
}
inline bool read_link_qso(const uint8_t *wire,size_t size,LinkQsoFrame &frame){
    if(!wire||size!=kLinkQsoBytes||wire[0]!=1||wire[8]>1)return false;
    LinkQsoFrame parsed;
    uint64_t uid=0;for(unsigned i=0;i<4;++i)uid|=uint64_t(wire[12+i])<<(8*i);
    for(unsigned i=0;i<8;++i)parsed.utc|=uint64_t(wire[16+i])<<(8*i);
    if(!link_qso_uid(uid)||parsed.utc<1700000000||parsed.utc>INT64_MAX)return false;
    const char *call=reinterpret_cast<const char *>(wire+24),*grid=reinterpret_cast<const char *>(wire+40);
    const size_t call_size=strnlen(call,16),grid_size=strnlen(grid,8);
    // FMO Passport v0.6.19 sends empty grid (all NULs); RFLink 1.0.202 sends 4- or 6-char Maidenhead grid.
    if(!link_qso_call({call,call_size})||(grid_size&&!link_qso_grid({grid,grid_size})))return false;
    parsed.uid=uid;parsed.kind=static_cast<LinkQsoKind>(wire[8]);
    std::memcpy(parsed.call,call,call_size);if(grid_size)std::memcpy(parsed.grid,grid,grid_size);
    frame=parsed;
    return true;
}
inline bool write_link_qso(uint8_t (&wire)[kLinkQsoBytes],const LinkQsoFrame &frame){
    const size_t n=strnlen(frame.call,sizeof(frame.call)),g=strnlen(frame.grid,sizeof(frame.grid));
    if(!link_qso_uid(frame.uid)||frame.utc<1700000000||frame.utc>INT64_MAX||
       !link_qso_call({frame.call,n})||(g&&!link_qso_grid({frame.grid,g})))return false;
    std::memset(wire,0,sizeof(wire));wire[0]=1;wire[8]=static_cast<uint8_t>(frame.kind);
    for(unsigned i=0;i<4;++i)wire[12+i]=frame.uid>>(8*i);
    for(unsigned i=0;i<8;++i)wire[16+i]=frame.utc>>(8*i);
    std::memcpy(wire+24,frame.call,n);if(g)std::memcpy(wire+40,frame.grid,g);
    return true;
}

// Only published TX and successfully played RX can contribute a turn.
class LinkQsoTurns {
public:
    struct Turn {
        uint32_t uid=0,stream=0;
        int64_t start=0,end=0;
        char call[16]{};
    };
    void reset(){current_={};count_=0;}
    void observe(uint32_t uid,const char *call,uint32_t stream,int64_t now){
        if(!uid||!call)return;
        if(current_.uid!=uid||current_.stream!=stream||now-current_.end>=1'000'000){
            const size_t size=strnlen(call,16);
            if(!link_qso_call({call,size}))return;
            if(current_.uid){
                if(count_==12){std::memmove(turns_,turns_+1,11*sizeof(Turn));--count_;}
                turns_[count_++]=current_;
            }
            current_={uid,stream,now,now,{}};
            std::memcpy(current_.call,call,size);
        }
        current_.end=now;
    }
    Turn eligible(uint32_t self,int64_t now,uint32_t peer=0) const{
        Turn chosen{};
        unsigned mine=0,theirs=0;
        int64_t mine_us=0,their_us=0;
        int64_t last_start=now;
        uint32_t previous=0;
        for(unsigned i=0;i<=count_;++i){
            const Turn &turn=i?turns_[count_-i]:current_;
            if(!turn.uid||last_start-turn.end>kLinkQsoTurnGapUs)break;
            if(turn.uid!=self){
                if(!peer)peer=turn.uid;
                if(turn.uid!=peer||(chosen.uid&&std::strcmp(chosen.call,turn.call)))break;
                if(!chosen.uid)chosen=turn;
            }
            if(turn.end-turn.start<=2'000'000)continue;
            if(previous==turn.uid)break;
            previous=turn.uid;last_start=turn.start;
            if(turn.uid==self){++mine;mine_us+=turn.end-turn.start;}
            else {++theirs;their_us+=turn.end-turn.start;}
            if(mine>=2&&theirs>=2&&mine_us>=10'000'000&&their_us>=10'000'000)return chosen;
        }
        return {};
    }
private:
    Turn current_{},turns_[12]{};
    unsigned count_=0;
};
// Independent of the PCM queue. MQTT hands two bounded mailboxes to the UI worker.
struct LinkQsoInbox {
    LinkQsoTurns turns;
#ifdef ESP_PLATFORM
    LinkCardReceiver card;
    LinkCardPublisher publisher;
    MqttPublishReceipts receipts;
#endif
    std::atomic<int> subscription{0}; // >0 pending packet ID, -1 accepted, -2 rejected
    void reset(){
        subscription=0;
        std::lock_guard<std::mutex> lock(mutex_);
        request_={};ack_={};
    }
    bool feed(const uint8_t *wire,size_t size,uint32_t self,uint64_t utc){
        LinkQsoFrame frame;
        if(!read_link_qso(wire,size,frame)||frame.uid==self||!link_qso_fresh(frame.utc,utc))return false;
        std::lock_guard<std::mutex> lock(mutex_);
        auto &slot=frame.kind==LinkQsoKind::Request?request_:ack_;
        if(slot.uid==frame.uid&&slot.utc==frame.utc)return false;
        if(slot.uid)return false;
        slot=frame;
        return true;
    }
    LinkQsoFrame take(LinkQsoKind kind){
        std::lock_guard<std::mutex> lock(mutex_);
        auto &slot=kind==LinkQsoKind::Request?request_:ack_;
        const auto result=slot;
        slot={};
        return result;
    }
private:
    std::mutex mutex_;
    LinkQsoFrame request_{},ack_{};
};

}
