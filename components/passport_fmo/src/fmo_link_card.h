#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <mutex>
#include <sodium.h>
#include "fmo_mqtt_receipts.h"

namespace fmo {
constexpr size_t kLinkCardMax=65536;
constexpr size_t kLinkCardMetaMax=512;
constexpr size_t kLocalLinkCardMax=16384;
struct LinkCardMeta {
    uint32_t uid=0,bytes=0,width=0,height=0;
    char callsign[33]{};
    uint8_t digest[32]{};
};
bool parse_link_card(std::string_view json,LinkCardMeta &out);
bool link_card_jpeg(FILE *file,long base,uint32_t bytes,uint32_t width,uint32_t height);
void link_card_topic(uint32_t uid,bool image,char (&out)[36]);

// The regular MQTT receive queue never sees card data or writes card storage.
class LinkCardReceiver {
public:
    enum class Result { Unrelated, Consumed, SubscribeImage, Saved, Failed };
    enum class State { Idle, WaitingMeta, WaitingImage, Saved, Failed };
    ~LinkCardReceiver();
    bool begin(uint32_t uid,const char *call);
    void cancel();
    State state();
    Result fragment(const char *topic,int topic_size,const char *data,int bytes,int offset,int total);
private:
    enum class Part { None, Meta, Image };
    void stop(State state);
    bool open_image();
    bool save_image();
    std::mutex mutex_;
    State state_=State::Idle;
    Part part_=Part::None;
    LinkCardMeta meta_{};
    uint32_t peer_=0,sequence_=0;
    size_t at_=0,total_=0;
    char call_[33]{},json_[kLinkCardMetaMax]{};
    crypto_hash_sha256_state hash_{};
    FILE *file_=nullptr;
    const char *bank_=nullptr;
};

// Caller holds the storage mount while streaming the file.
FILE *open_last_link_card(uint32_t &bytes,bool local=false);
using ReadLinkCard=int (*)(void *,char *,size_t);
bool save_local_link_card(size_t length,ReadLinkCard read,void *context);

// The worker owns publication state. MQTT only records packet acknowledgments.
class LinkCardPublisher {
public:
    enum class State { Idle, Image, Metadata, Sent, Failed };
    using Enqueue=int (*)(void *,const char *,const char *,size_t);
    bool begin(uint32_t uid,const char *call,int64_t now,MqttPublishReceipts &receipts,Enqueue send,void *context);
    State poll(int64_t now,MqttPublishReceipts &receipts,Enqueue send,void *context);
    bool pending() const{return state_==State::Image||state_==State::Metadata;}
    void reset();
private:
    uint32_t sent_after_=0;
    uint32_t uid_=0;
    int id_=0;
    int64_t deadline_=0;
    State state_=State::Idle;
    char metadata_[kLinkCardMetaMax]{};
};
}
