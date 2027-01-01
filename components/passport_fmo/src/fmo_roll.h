#pragma once
#include <array>
#include <cstdint>

namespace fmo {
struct RollEvent {
    uint32_t seq=0, utc=0;
    char call[13]{}, frequency[12]{}, rig[43]{}, antenna[24]{};
};

struct RollEvents {
    static constexpr unsigned capacity=16;
    std::array<RollEvent,capacity> events{};
    uint32_t seq=0, uid=0, stream=0;
    unsigned next=0;
    bool active=false;

    void heard(uint32_t sender,uint32_t transmission,const RollEvent &event){
        if(!active||!sender||!event.call[0]||(seq&&uid==sender&&stream==transmission))return;
        uid=sender;
        stream=transmission;
        events[next]=event;
        events[next].seq=++seq;
        next=(next+1)%capacity;
    }
};
}
