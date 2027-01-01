#pragma once
#include <cstdint>
#include <cstring>

namespace fmo {
// Recent decoded speakers on the current connection, ordered newest first.
struct ActiveStations {
    static constexpr unsigned capacity=32;
    static constexpr int64_t max_age_us=10*60*1000000LL;
    struct Station {
        int64_t last_heard=0;
        uint32_t uid=0,relay_uid=0;
        char callsign[13]{};
    };
    Station entries[capacity]{};
    unsigned count=0;

    bool prune(int64_t now){
        const unsigned previous=count;
        while(count&&now-entries[count-1].last_heard>=max_age_us)--count;
        return count!=previous;
    }

    bool heard(uint32_t uid,uint32_t source,const char *callsign,int64_t now){
        const size_t length=strnlen(callsign,sizeof(Station::callsign));
        if(!uid||!length||length>=sizeof(Station::callsign))return false;
        unsigned index=0;
        while(index<count&&entries[index].uid!=uid)++index;
        if(index==0&&count&&entries[0].relay_uid==source&&!std::strcmp(entries[0].callsign,callsign)){
            entries[0].last_heard=now;
            return false;
        }
        Station current{};
        current.last_heard=now;
        current.uid=uid;
        current.relay_uid=source;
        std::memcpy(current.callsign,callsign,length);
        if(index==count&&count<capacity)++count;
        if(index>=count)index=count-1;
        std::memmove(entries+1,entries,index*sizeof(Station));
        entries[0]=current;
        return true;
    }
};
}
