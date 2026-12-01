"""Run the actual background playback worker with deterministic audio/RTOS."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
s = (root / "components/passport_fmo/src/fmo_sentinel.cc").read_text()
b = (root / "components/passport_fmo/src/fmo_book.cc").read_text()
ring = s[s.index("struct FrameHeader {"):s.index("\nStaticSemaphore_t")]
consume = s[s.index("bool consume_direct("):s.index("// On-demand top-layer")]
helpers = s[s.index("void breakin_task(void *);"):s.index("bool consume_direct(")]
worker = s[s.index("void breakin_task(void *) {"):s.index("\nvoid on_mqtt_event(")]
heard = b[b.index("bool ContactBook::heard("):b.index("\nBookLoad load_legacy_contact_book(")]
validation = b[b.index("bool valid_call("):b.index("bool ContactBook::heard(")]
source = r'''
#include "fmo_book.h"
#include "fmo_dm.h"
#include "fmo_wire.h"
#include "fmo_mqtt.h"
#include "fmo_aprs.h"
#include <atomic>
#include <memory>
#include <limits>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <ctime>
#include <cassert>
#include <string>
constexpr size_t kRingCapacityBytes=5120,kMaxFrameBytes=336;
constexpr int64_t kBreakinSilenceUs=3500000;
RING
namespace fmo {
namespace {
VALIDATION
HEARD
ContactBook saved;
bool corrupt=false,save_ok=true;
unsigned saves=0,events=0;
BookLoad load_contact_book(ContactBook *b){if(corrupt)return BookLoad::Unavailable;*b=saved;return BookLoad::Ready;}
bool save_contact_book(const ContactBook &b){++saves;if(save_ok)saved=b;return save_ok;}
std::unique_ptr<ContactBook> pending;
bool finish_contact_book(std::unique_ptr<ContactBook> b){
 if(save_contact_book(*b))return true;pending=std::move(b);return false;
}
void roll_heard(uint32_t,const char*,uint32_t,uint32_t,const char*,const char*,const char*){++events;}
}
#include "fmo_roll.h"
constexpr int ESP_OK=0,pdTRUE=1,pdPASS=1,portMAX_DELAY=-1,kBreakinTaskStack=6144;
#define pdMS_TO_TICKS(n) (n)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
int64_t mono=100000000;
int64_t esp_timer_get_time(){return mono;}
std::atomic<bool> s_stop_requested{false},s_suppressed_by_host{false},s_dm_reset{false},s_breakin_running{true},s_mqtt_connected{true};
fmo::DmSession s_dm;fmo::MuteList s_mutelist;
uint32_t s_self_uid=42;char s_self_call[13]="BG0SELF";
int s_mqtt=1,s_ring_mutex=1;
using TaskHandle_t=void *;
TaskHandle_t s_breakin_task=reinterpret_cast<void *>(1);
unsigned spawned=0,notified=0;
bool s_relay_builtin=true;fmo::Relay s_relay;
FrameRing *s_ring=nullptr;
bool focus=true,write_ok=true;
unsigned focus_end=0,focus_starts=0,audio_starts=0,plays=0,waits=0,replies=0;
std::string reply_topic,reply_text;
int esp_mqtt_client_publish(int,const char *topic,const char *text,size_t,int,int){++replies;reply_topic=topic;reply_text=text;return 1;}
CONSUME
int xSemaphoreTake(int,int){return pdTRUE;}
void xSemaphoreGive(int){}
void xTaskNotifyGive(TaskHandle_t){++notified;}
int xTaskCreate(void (*)(void *),const char *,int,void *,int,TaskHandle_t *out){++spawned;*out=reinterpret_cast<void *>(2);return pdPASS;}
void ulTaskNotifyTake(int,int ticks){++waits;mono+=ticks*1000LL;}
void vTaskDelay(int ticks){mono+=ticks*1000LL;}
void vTaskDelete(void*){}
HELPERS
void free_ring(){delete s_ring;s_ring=nullptr;}
void fmo_http_sync_changed(){}
bool pop_frame(QueuedFrame *out){return s_ring&&s_ring->pop(out);}
bool fmo_audio_focus_begin_breakin(int){++focus_starts;return focus;}
void fmo_audio_focus_end_breakin(){++focus_end;}
void breakin_banner_show(const char*,const char*){}
void breakin_banner_hide(){}
int bsp_audio_init_playback(){++audio_starts;return ESP_OK;}
int bsp_audio_set_format(int,int,int){return ESP_OK;}
void bsp_audio_set_volume(int){}
void bsp_audio_deinit(){}
int bsp_audio_write(void*,size_t){++plays;return write_ok?ESP_OK:-1;}
namespace audio_workspace {
enum class Owner {Plugin,Sentinel};
constexpr size_t kBytes=8192;
alignas(16) unsigned char storage[kBytes];
bool acquire(Owner){return true;}
void release(Owner){}
}
struct OpusDecoder {};
int opus_decoder_get_size(int){return 16;}
int opus_decoder_init(OpusDecoder*,int,int){return 0;}
int opus_decode(OpusDecoder*,const uint8_t*,int,int16_t*,int,int){return 320;}
int decode_radpcm(const uint8_t*,size_t,int16_t*){return -1;}
void sodium_memzero(void *p,size_t n){memset(p,0,n);}
WORKER
void queue_voice(uint32_t stream,bool direct=false){
 if(!s_ring)s_ring=new FrameRing;
 uint8_t data[]={1,2};
 s_ring->push_frame(100,stream,1,"P-BG0TEST",data,sizeof(data),direct);
}
int main(){
 s_dm.bind(42);queue_voice(1);queue_voice(1);
 breakin_task(nullptr);
 assert(plays==2&&fmo::saves==1&&fmo::saved.count==1&&fmo::saved.contacts[0].receptions==1);
 assert(waits==1&&!s_breakin_running); // One deadline wait, no 5ms polling.
 const unsigned saved=fmo::saves;
 write_ok=false;queue_voice(2);breakin_task(nullptr);
 assert(fmo::saves==saved&&fmo::saved.contacts[0].receptions==1);
 write_ok=true;fmo::corrupt=true;queue_voice(3);breakin_task(nullptr);
 assert(fmo::saves==saved);fmo::corrupt=false;
 focus=false;queue_voice(4);breakin_task(nullptr);assert(fmo::saves==saved);focus=true;
 QueuedFrame control;control.direct=true;control.codec=255;
 const char *hello="DMHELLO,100,BG0TEST";control.size=strlen(hello);memcpy(control.data,hello,control.size);
 unsigned focus_before=focus_starts,audio_before=audio_starts;
 if(!s_ring)s_ring=new FrameRing;
 s_ring->push_frame(0,0,255,"",control.data,control.size,true);
 breakin_task(nullptr);
 assert(focus_starts==focus_before&&audio_starts==audio_before);
 assert(replies==1&&reply_topic=="FMO/DM/100"&&reply_text=="DMHELLO,42,BG0SELF");
 assert(consume_direct(control)&&replies==1);
 queue_voice(5,true);breakin_task(nullptr);assert(fmo::saved.contacts[0].receptions==2);
 focus_before=focus_starts;audio_before=audio_starts;
 queue_voice(6);breakin_task(nullptr);assert(fmo::saved.contacts[0].receptions==2);
 assert(focus_starts==focus_before&&audio_starts==audio_before); // Public voice suppressed before focus during DM.
 s_dm_reset=true;queue_voice(6);breakin_task(nullptr);assert(fmo::saved.contacts[0].receptions==3);
 mono+=61000000;assert(!consume_direct(QueuedFrame{}));
 fmo::save_ok=false;queue_voice(7);breakin_task(nullptr);
 assert(fmo::pending&&fmo::pending->contacts[0].receptions==4);
 fmo::save_ok=true;assert(fmo::save_contact_book(*fmo::pending));fmo::pending.reset();
 queue_voice(7);s_breakin_running=true;finish_breakin();
 assert(spawned==1&&s_breakin_running&&s_ring&&s_ring->used);
 QueuedFrame drained;assert(pop_frame(&drained));finish_breakin();
 assert(!s_breakin_task&&!s_breakin_running&&!s_ring);
 notify_breakin();assert(!notified); // Deleted task handle is never notified.
 queue_voice(8);s_stop_requested=true;finish_breakin();assert(!s_ring&&spawned==1);
 puts("FMO background playback/record batching/DM/deadline wait regression OK");
}
'''.replace("RING", ring).replace("VALIDATION", validation).replace("HEARD", heard).replace("CONSUME", consume).replace("HELPERS", helpers).replace("WORKER", worker)
with tempfile.TemporaryDirectory(prefix="fmo-sentinel-") as td:
    p = Path(td)
    (p / "test.cc").write_text(source)
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-variable", "-Wno-unused-function", "-Wno-unused-but-set-variable",
                    "-Wno-misleading-indentation", "-fsanitize=address,undefined",
                    "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                    "-Icomponents/passport_fmo/src", "-Itests/vendor/cjson",
                    str(p / "test.cc"), "components/passport_fmo/src/fmo_aprs.cc", "-o", str(p / "test")],
                   cwd=root, check=True)
    subprocess.run([str(p / "test")], cwd=root, check=True)
