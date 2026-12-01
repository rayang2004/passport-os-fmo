#pragma once
#include <cstdint>
namespace fmo {
struct RollEvent {
    uint32_t sequence=0,utc=0,uid=0,stream=0;
    char callsign[13]{},frequency[16]{},rig[25]{},antenna[25]{};
};
// Only decoded, successfully played voice can enter the roll-call feed.
void roll_enable(bool enabled);
void roll_heard(uint32_t uid,const char *call,uint32_t stream,uint32_t utc,
                const char *frequency=nullptr,const char *rig=nullptr,const char *antenna=nullptr);
unsigned roll_snapshot(uint32_t since,RollEvent *out,unsigned capacity,uint32_t *sequence,bool *lost);
// HTTP->audio worker mailbox. Status: 0 idle, 1 pending, 2 queued to broker,
// 3 confirmed desired state, -1 failed/disconnected, -2 confirmation timeout.
// Broker permissions remain authoritative.
bool roll_mute_request(const char *call,bool remove);
unsigned roll_mutes(char out[32][13],int *status);
}
