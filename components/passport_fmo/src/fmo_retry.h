#pragma once
#include <cstdint>
namespace fmo {
// A stable per-device salt avoids synchronized retry storms without requiring
// an RNG or writing retry state to Flash. Deadlines use monotonic time.
class RetryBackoff {
    unsigned failures_=0;
public:
    void reset(){failures_=0;}
    int64_t next(int64_t now,uint32_t salt){
        const unsigned shift=failures_<4?failures_:4;
        if(failures_<4)++failures_;
        const int64_t base=15000000LL<<shift;
        return now+base+(salt%5000001u);
    }
};
}
