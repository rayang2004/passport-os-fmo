#pragma once
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace fmo {
// FMO Passport 0.6.17 DM control payloads travel on FMO/DM/<recipient UID>.
inline constexpr char kDmPrefix[]="FMO/DM/";
inline constexpr char kDmGoodbye[]="DMBYE";
inline constexpr char kDmHelloPrefix[]="DMHELLO,";
inline constexpr int64_t kDmIdleUs=60'000'000;

struct DmHello {
    uint32_t uid=0;
    char callsign[13]{};
};

inline uint32_t dm_uid(std::string_view value){
    if(value.empty()||value.front()<'1'||value.front()>'9'||value.size()>10)return 0;
    uint32_t uid=0;
    const auto result=std::from_chars(value.data(),value.data()+value.size(),uid);
    return result.ec==std::errc{}&&result.ptr==value.data()+value.size()?uid:0;
}

inline bool dm_callsign(std::string_view call){
    if(call.size()<3||call.size()>12)return false;
    for(const char ch:call){
        if(!((ch>='A'&&ch<='Z')||(ch>='0'&&ch<='9')||ch=='-'||ch=='/'))return false;
    }
    return true;
}

inline void make_dm_topic(uint32_t uid,char (&topic)[24]){
    std::snprintf(topic,sizeof(topic),"%s%lu",kDmPrefix,static_cast<unsigned long>(uid));
}

inline bool dm_topic_matches(std::string_view topic,uint32_t recipient_uid){
    constexpr size_t prefix_size=sizeof(kDmPrefix)-1;
    return recipient_uid&&topic.substr(0,prefix_size)==kDmPrefix&&dm_uid(topic.substr(prefix_size))==recipient_uid;
}

inline bool parse_dm_hello(std::string_view payload,DmHello *out){
    if(!out)return false;
    *out={};
    constexpr size_t prefix_size=sizeof(kDmHelloPrefix)-1;
    if(payload.substr(0,prefix_size)!=kDmHelloPrefix)return false;
    payload.remove_prefix(prefix_size);
    const size_t comma=payload.find(',');
    if(comma==payload.npos)return false;
    const uint32_t uid=dm_uid(payload.substr(0,comma));
    const auto call=payload.substr(comma+1);
    if(!uid||!dm_callsign(call))return false;
    out->uid=uid;
    std::memcpy(out->callsign,call.data(),call.size());
    return true;
}

inline bool make_dm_hello(uint32_t uid,std::string_view callsign,char (&out)[32]){
    out[0]=0;
    if(!uid||!dm_callsign(callsign))return false;
    const int size=std::snprintf(out,sizeof(out),"%s%lu,%.*s",kDmHelloPrefix,
                                 static_cast<unsigned long>(uid),static_cast<int>(callsign.size()),callsign.data());
    return size>0&&static_cast<size_t>(size)<sizeof(out);
}
}
