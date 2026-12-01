#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cstdio>
namespace fmo {
enum class DmState { Idle, Calling, Active };
enum class DmControl { Invalid, Hello, Bye };
struct DmHello {uint32_t uid=0;char call[13]{};};
inline DmControl dm_control(const uint8_t *data,size_t n,DmHello *hello){
    if(!data||!hello)return DmControl::Invalid;
    *hello={};
    if(n==5&&!std::memcmp(data,"DMBYE",5))return DmControl::Bye;
    if(n<12||n>31||std::memcmp(data,"DMHELLO,",8))return DmControl::Invalid;
    size_t i=8;uint64_t uid=0;
    for(;i<n&&data[i]!=',';++i){
        if(data[i]<'0'||data[i]>'9')return DmControl::Invalid;
        uid=uid*10+data[i]-'0';if(uid>UINT32_MAX)return DmControl::Invalid;
    }
    if(!uid||i==8||i>=n)return DmControl::Invalid;
    const size_t begin=++i,length=n-begin;
    if(length<3||length>12)return DmControl::Invalid;
    for(;i<n;++i){
        const unsigned char c=data[i];
        if(!((c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='/'||c=='-'))return DmControl::Invalid;
        hello->call[i-begin]=static_cast<char>(c);
    }
    hello->uid=static_cast<uint32_t>(uid);return DmControl::Hello;
}
// Worker-owned state. MQTT only enqueues packets, never mutates this object.
// Protocol is broker-authenticated, not end-to-end encrypted.
class DmSession {
    DmState state_=DmState::Idle;
    uint32_t self_=0,peer_=0;
    char call_[13]{};
    int64_t activity_=0;
public:
    void bind(uint32_t self){stop();self_=self;}
    void stop(){state_=DmState::Idle;peer_=0;call_[0]=0;activity_=0;}
    DmState state()const{return state_;}
    uint32_t peer()const{return peer_;}
    const char *call()const{return call_;}
    bool start(uint32_t peer,const char *call,int64_t now){
        if(state_!=DmState::Idle||!self_||!peer||peer==self_||!call||!*call||std::strlen(call)>12)return false;
        peer_=peer;std::strcpy(call_,call);state_=DmState::Calling;activity_=now;return true;
    }
    // Reply only when accepting an incoming call. Matching outgoing replies
    // establish the session without creating a HELLO echo loop.
    bool hello(const DmHello &h,int64_t now,bool *reply){
        *reply=false;
        if(!self_||!h.uid||h.uid==self_)return false;
        if(state_!=DmState::Idle&&(peer_!=h.uid||std::strcmp(call_,h.call)))return false;
        *reply=state_==DmState::Idle;
        peer_=h.uid;std::strcpy(call_,h.call);state_=DmState::Active;activity_=now;return true;
    }
    bool voice(uint32_t peer,const char *call,int64_t now){
        if(state_!=DmState::Active||peer_!=peer||!call||std::strcmp(call_,call))return false;
        activity_=now;return true;
    }
    void touch(int64_t now){if(state_==DmState::Active)activity_=now;}
    int64_t deadline()const{return state_==DmState::Idle?0:activity_+(state_==DmState::Calling?30000000LL:60000000LL)+1;}
    bool expired(int64_t now)const{
        return state_!=DmState::Idle&&now>=activity_&&now-activity_>
            (state_==DmState::Calling?30000000LL:60000000LL);
    }
    bool topic(char out[32])const{
        if(state_==DmState::Idle)return false;
        std::snprintf(out,32,"FMO/DM/%lu",static_cast<unsigned long>(peer_));return true;
    }
};
}
