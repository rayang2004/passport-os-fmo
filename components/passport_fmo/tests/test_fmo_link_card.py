"""Regression for Link card metadata, streamed JPEG validation and bank recovery."""
from pathlib import Path
from tempfile import TemporaryDirectory
import hashlib
import json
import subprocess

root = Path(__file__).resolve().parents[3]
src = root / "components/passport_fmo/src"
jpeg = bytes.fromhex("ffd8ffc0000b080001000101011100ffda0008ff00ffd9")
metadata = dict(v=1, type="qsl.meta", uid=456, callsign="BG5ABC", mime="image/jpeg",
                style_id="8ee20f14-4433-4fd7-847d-84d8396df7ab", style_version=1800000000000,
                bytes=len(jpeg), width=1, height=1, sha256=hashlib.sha256(jpeg).hexdigest())
blob = ",".join(map(str, jpeg))
valid = json.dumps(metadata, separators=(",", ":"))
wrong_digest = json.dumps(dict(metadata, sha256="0"*64), separators=(",", ":"))

driver = r'''
#include "fmo_link_card.h"
#include <cassert>
#include <cstring>
#include <string_view>
int mounts=0;
extern "C" int home_storage_acquire(bool initialize){assert(!initialize&&!mounts);++mounts;return 0;}
extern "C" void home_storage_release(){assert(mounts>0);--mounts;}
namespace fmo {
const char *bare_callsign(const char *s){return s&&s[0]=='P'&&s[1]=='-'?s+2:s;}
}
using Result=fmo::LinkCardReceiver::Result;
using State=fmo::LinkCardReceiver::State;
constexpr char meta_topic[]="RFLINK/v1/qsl/456/meta",image_topic[]="RFLINK/v1/qsl/456/image";
constexpr unsigned char jpeg[]={BLOB};
constexpr auto valid=R"JSON(VALID)JSON";
constexpr auto wrong=R"JSON(WRONG)JSON";
void metadata(fmo::LinkCardReceiver &receiver,std::string_view data){
    assert(receiver.fragment(meta_topic,strlen(meta_topic),data.data(),11,0,data.size())==Result::Consumed);
    assert(receiver.fragment(nullptr,0,data.data()+11,data.size()-11,11,data.size())==Result::SubscribeImage);
}
void saved(){
    uint32_t size=0;
    FILE *file=fmo::open_last_link_card(size);
    assert(file&&size==sizeof(jpeg));
    unsigned char payload[sizeof(jpeg)]{};
    assert(std::fread(payload,1,sizeof(payload),file)==sizeof(payload));
    assert(!std::memcmp(payload,jpeg,sizeof(jpeg)));
    std::fclose(file);
}
int main(){
    assert(sodium_init()>=0);
    fmo::LinkCardMeta parsed;
    assert(fmo::parse_link_card(valid,parsed)&&parsed.uid==456&&parsed.bytes==sizeof(jpeg));
    assert(!fmo::parse_link_card("{\"v\":1,\"v\":1}",parsed));
    assert(!fmo::parse_link_card("{\"x\":[[0]]}",parsed));
    fmo::LinkCardReceiver receiver;
    assert(receiver.begin(456,"P-BG5ABC"));
    assert(receiver.fragment("FMO/RAW",7,"x",1,0,1)==Result::Unrelated);
    metadata(receiver,valid);
    assert(receiver.state()==State::WaitingImage);
    const auto *image=reinterpret_cast<const char *>(jpeg);
    assert(receiver.fragment(image_topic,strlen(image_topic),image,8,0,sizeof(jpeg))==Result::Consumed);
    assert(receiver.fragment(nullptr,0,image+8,sizeof(jpeg)-8,8,sizeof(jpeg))==Result::Saved);
    assert(receiver.state()==State::Saved&&mounts==0);
    saved();
    assert(receiver.begin(456,"BG5ABC"));
    metadata(receiver,wrong);
    assert(receiver.fragment(image_topic,strlen(image_topic),image,sizeof(jpeg),0,sizeof(jpeg))==Result::Failed);
    assert(receiver.state()==State::Failed&&mounts==0);saved();
    assert(receiver.begin(456,"BG5ABC"));
    metadata(receiver,valid);
    assert(receiver.fragment(image_topic,strlen(image_topic),image,8,0,sizeof(jpeg))==Result::Consumed);
    assert(receiver.fragment("FMO/RAW",7,image+8,sizeof(jpeg)-8,8,sizeof(jpeg))==Result::Failed);
    saved();
    assert(receiver.begin(456,"BG5XYZ"));
    assert(receiver.fragment(meta_topic,strlen(meta_topic),valid,strlen(valid),0,strlen(valid))==Result::Failed);
    assert(receiver.begin(456,"BG5ABC"));
    metadata(receiver,valid);
    assert(receiver.fragment(image_topic,strlen(image_topic),image,8,0,sizeof(jpeg))==Result::Consumed);
    receiver.cancel();
    assert(receiver.state()==State::Idle&&mounts==0);saved();
    size_t at=0;
    auto reader=[](void *context,char *data,size_t cap){
        auto &offset=*static_cast<size_t *>(context);
        if(offset>=sizeof(jpeg)||!cap)return 0;
        *data=jpeg[offset++];return 1;
    };
    assert(fmo::save_local_link_card(sizeof(jpeg),reader,&at)&&at==sizeof(jpeg)&&!mounts);
    at=0;
    assert(!fmo::save_local_link_card(sizeof(jpeg)+1,reader,&at)&&!mounts);
    fmo::LinkCardPublisher publisher;
    fmo::MqttPublishReceipts receipts;
    struct Outbox {
        fmo::MqttPublishReceipts &receipts;
        unsigned count=0;
        bool immediate=false;
    } outbox{receipts};
    auto enqueue=[](void *context,const char *topic,const char *data,size_t bytes){
        auto &box=*static_cast<Outbox *>(context);
        assert(!mounts);
        if(box.count++%2==0){
            assert(!strcmp(topic,image_topic)&&bytes==sizeof(jpeg)&&!memcmp(data,jpeg,bytes));
            if(box.immediate)box.receipts.record(40);
            return 40;
        }
        fmo::LinkCardMeta meta;
        assert(!strcmp(topic,meta_topic)&&fmo::parse_link_card({data,bytes},meta));
        assert(meta.uid==456&&meta.bytes==sizeof(jpeg)&&!strcmp(meta.callsign,"P-BG5ABC"));
        fmo::LinkCardMeta expected;
        assert(fmo::parse_link_card(valid,expected)&&!memcmp(meta.digest,expected.digest,32));
        if(box.immediate)box.receipts.record(41);
        return 41;
    };
    using PubState=fmo::LinkCardPublisher::State;
    assert(publisher.begin(456,"P-BG5ABC",0,receipts,enqueue,&outbox)&&outbox.count==1);
    receipts.record(12);
    assert(publisher.poll(1,receipts,enqueue,&outbox)==PubState::Image&&outbox.count==1);
    receipts.record(40);
    assert(publisher.poll(2,receipts,enqueue,&outbox)==PubState::Metadata&&outbox.count==2);
    assert(publisher.poll(3,receipts,enqueue,&outbox)==PubState::Metadata);
    receipts.record(41);
    assert(publisher.poll(4,receipts,enqueue,&outbox)==PubState::Sent);
    outbox.immediate=true;
    assert(publisher.begin(456,"P-BG5ABC",10,receipts,enqueue,&outbox)&&outbox.count==3);
    assert(publisher.poll(11,receipts,enqueue,&outbox)==PubState::Metadata&&outbox.count==4);
    assert(publisher.poll(12,receipts,enqueue,&outbox)==PubState::Sent);
    outbox.immediate=false;
    receipts.record(40); // A stale ID must not acknowledge a new enqueue.
    assert(publisher.begin(456,"P-BG5ABC",20,receipts,enqueue,&outbox)&&outbox.count==5);
    assert(publisher.poll(21,receipts,enqueue,&outbox)==PubState::Image&&outbox.count==5);
    assert(publisher.poll(15'000'020,receipts,enqueue,&outbox)==PubState::Failed&&outbox.count==5);
}
'''
with TemporaryDirectory(prefix="passport-fmo-link-card-") as tmp:
    directory = Path(tmp)
    copy = directory / "card.cc"
    source = (src / "fmo_link_card.cc").read_text().replace('"/storage/', f'"{directory}/')
    copy.write_text(source)
    code = directory / "test.cc"
    code.write_text(driver.replace("BLOB", blob).replace("VALID", valid).replace("WRONG", wrong_digest))
    executable = directory / "test"
    subprocess.run([
        "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
        "-DESP_OK=0", "-I"+str(src), "-Itests/vendor/cjson", str(code), str(copy),
        "tests/vendor/cjson/cJSON.c", "-lsodium", "-o", str(executable),
    ], cwd=root, check=True)
    subprocess.run([str(executable)], check=True)
print("FMO Link card: bounded metadata, addressed fragmented JPEG, bank recovery and ordered retained publication acknowledgments PASS")
