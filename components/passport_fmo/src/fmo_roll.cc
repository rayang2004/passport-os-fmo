#include "fmo_roll.h"
#include "fmo_aprs.h"
#include <mutex>
#include <memory>
#include <cstring>
#include <new>
namespace fmo {
namespace {
constexpr unsigned capacity=24;
struct Feed {RollEvent events[capacity];unsigned count=0;uint32_t sequence=0;};
std::mutex mutex;
std::unique_ptr<Feed> feed;
template<size_t N> void copy(char (&out)[N],const char *text){
    if(!text)return;
    const size_t n=std::strlen(text)<N?std::strlen(text):N-1;
    std::memcpy(out,text,n);out[n]=0;
}
}
void roll_enable(bool enabled){
    std::lock_guard<std::mutex> lock(mutex);
    if(!enabled)feed.reset();
    else if(!feed)feed.reset(new(std::nothrow) Feed);
}
void roll_heard(uint32_t uid,const char *call,uint32_t stream,uint32_t utc,
                const char *frequency,const char *rig,const char *antenna){
    if(!uid||!call||utc<1700000000u)return;
    std::lock_guard<std::mutex> lock(mutex);
    if(!feed)return;
    const char *bare=bare_callsign(call);
    if(!bare||!*bare||std::strlen(bare)>12)return;
    for(unsigned i=0;i<feed->count;++i){
        const auto &e=feed->events[i];
        if(e.uid==uid&&e.stream==stream&&!std::strcmp(e.callsign,bare))return;
    }
    if(feed->count==capacity){
        for(unsigned i=1;i<capacity;++i)feed->events[i-1]=feed->events[i];
        --feed->count;
    }
    if(++feed->sequence==0){
        // Reset on wrap; clients receive lost=true for their old cursor.
        feed->sequence=1;feed->count=0;
    }
    auto &e=feed->events[feed->count++];e={};
    e.sequence=feed->sequence;e.utc=utc;e.uid=uid;e.stream=stream;
    copy(e.callsign,bare);copy(e.frequency,frequency);copy(e.rig,rig);copy(e.antenna,antenna);
}
unsigned roll_snapshot(uint32_t since,RollEvent *out,unsigned limit,uint32_t *sequence,bool *lost){
    std::lock_guard<std::mutex> lock(mutex);
    *sequence=feed?feed->sequence:0;*lost=false;
    if(!feed||!out||!limit)return 0;
    *lost=since>*sequence||(feed->count&&since&&since<feed->events[0].sequence-1);
    unsigned n=0;
    for(unsigned i=0;i<feed->count&&n<limit;++i){
        const auto &e=feed->events[i];
        if(*lost||e.sequence>since)out[n++]=e;
    }
    return n;
}
}
