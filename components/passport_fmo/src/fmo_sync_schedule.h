#pragma once
#include <cstdint>
namespace fmo {
class SyncSchedule {
    int64_t next_=60000000,first_=0;
    unsigned generation_=1,completed_=0,failures_=0;
public:
    void changed(int64_t now){
        ++generation_;
        if(!first_)first_=now?now:1;
        if(!failures_)next_=now+60000000<first_+300000000?now+60000000:first_+300000000;
    }
    bool due(int64_t now)const{return now>=next_;}
    unsigned generation()const{return generation_;}
    bool dirty()const{return generation_!=completed_;}
    void defer(int64_t now){next_=now+60000000;}
    void finish(int64_t now,unsigned generation,bool success,bool more){
        if(!success){
            if(failures_<6)++failures_;
            next_=now+(60000000LL<<(failures_-1));return;
        }
        failures_=0;completed_=generation;
        if(completed_==generation_)first_=0;
        next_=now+((more||dirty())?60000000LL:3600000000LL);
    }
};
}
