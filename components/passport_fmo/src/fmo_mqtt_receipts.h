#pragma once
#include <cstdint>
#include <mutex>

namespace fmo {
// A QoS 1 acknowledgment can arrive before enqueue returns its packet ID.
// Keep a short history tied to this MQTT connection and an enqueue watermark.
class MqttPublishReceipts {
public:
    uint32_t mark(){
        std::lock_guard<std::mutex> guard(mutex_);
        return sequence_;
    }
    void record(int id){
        if(id<=0)return;
        std::lock_guard<std::mutex> guard(mutex_);
        ++sequence_;
        entries_[sequence_%8]={id,sequence_};
    }
    bool take(int id,uint32_t after){
        if(id<=0)return false;
        std::lock_guard<std::mutex> guard(mutex_);
        for(auto &entry:entries_){
            if(entry.id==id&&static_cast<int32_t>(entry.sequence-after)>0){
                entry.id=0;
                return true;
            }
        }
        return false;
    }
private:
    struct Receipt {int id=0;uint32_t sequence=0;};
    std::mutex mutex_;
    Receipt entries_[8]{};
    uint32_t sequence_=0;
};
}
