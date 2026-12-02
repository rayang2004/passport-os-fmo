#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace fmo {
// Gain control for a decoded 40–80 ms mono speech frame.
class RxLoudness {
public:
    void reset(){gain_=unity;}

    void process(int16_t *pcm,size_t count){
        if(!pcm||!count||count>640)return;
        int32_t sum=0,peak=0;
        for(size_t i=0;i<count;++i){
            const int32_t sample=pcm[i];
            const int32_t magnitude=sample<0?-sample:sample;
            sum+=magnitude;
            peak=std::max(peak,magnitude);
        }
        if(!peak)return;
        const int32_t average=sum/static_cast<int32_t>(count);
        const int32_t target=average>=160?std::min(2*unity,2600*unity/average):unity;
        const int32_t limited=std::min(target,13500*unity/peak);
        // Attenuate immediately on a loud frame. Restore gain gradually.
        gain_=limited<gain_?limited:gain_+(limited-gain_+7)/8;
        for(size_t i=0;i<count;++i)pcm[i]=static_cast<int16_t>(pcm[i]*gain_/unity);
    }

private:
    static constexpr int32_t unity=4096;
    int32_t gain_=unity;
};
}
