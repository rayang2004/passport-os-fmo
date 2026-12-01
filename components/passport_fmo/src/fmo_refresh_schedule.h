#pragma once
#include <cstdint>
namespace fmo {
// Monotonic deadlines: changing SNTP time cannot trigger a refresh storm.
class RefreshSchedule {
    int64_t next_=0;
    unsigned failures_=0;
public:
    bool due(int64_t now) const {return now>=next_;}
    void defer(int64_t now){next_=now+60000000LL;}
    void finish(int64_t now,bool success){
        if(success){failures_=0;next_=now+3600000000LL;return;}
        if(failures_<6)++failures_;
        next_=now+(60000000LL<<(failures_-1));
    }
};
}
