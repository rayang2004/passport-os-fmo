"""Execute production teardown/lease/image release branches with timed faults."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
sentinel = (root / "components/passport_fmo/src/fmo_sentinel.cc").read_text()
app = (root / "components/passport_fmo/src/app_fmo.cc").read_text()
stop = sentinel[sentinel.index("bool stop_locked("):sentinel.index("\nvoid start_locked(")]
restart = sentinel[sentinel.index("void start_locked() {"):
                   sentinel.index("    const int64_t now_us =", sentinel.index("void start_locked() {"))]
image = app[app.index("            if(stamp_image_buf&&bsp_lvgl_lock(150))"):
            app.index("            auto restore_fmo_buffers=")]
release = app[app.index("    if(workspace_acquired){sodium_memzero("):
              app.index("    bsp_lvgl_lock(-1);", app.index("void stop(){"))]
source = r'''
#include "bsp_audio_workspace.h"
#include "fmo_dm.h"
#include <atomic>
#include <cassert>
#include <cstring>
#include <cstdio>
constexpr int pdTRUE=1,portMAX_DELAY=-1;
#define pdMS_TO_TICKS(x) (x)
#define ESP_LOGW(...) ((void)0)
std::atomic<bool> s_suppressed_by_host{false},s_stop_requested{false},
 s_mqtt_connected{true},s_breakin_running{true};
int s_ring_mutex=1;void *s_mqtt=reinterpret_cast<void *>(1);
struct Inbox {void reset(){}} s_inbox,s_mutelist;
fmo::DmSession s_dm;
struct Ring {} *s_ring=new Ring;
unsigned destroyed=0,waited=0,finish_at=0;
uint8_t *s_assembly=new uint8_t[128];
namespace fmo {constexpr int kPacketMax=128;}
int xSemaphoreTake(int,int){return pdTRUE;}
void xSemaphoreGive(int){}
void notify_breakin(){}
void esp_mqtt_client_stop(void*){}
void esp_mqtt_client_destroy(void*){++destroyed;}
void vTaskDelay(int ms){waited+=ms;if(finish_at&&waited>=finish_at)s_breakin_running=false;}
void sodium_memzero(void *p,size_t n){memset(p,0,n);}
STOP
std::atomic<bool> s_mqtt_error{true};
int64_t s_last_connect_try_us=0;
std::atomic<int64_t> s_next_connect_us{0};
int64_t esp_timer_get_time(){return 100000000;}
namespace fmo {bool sentinel_enabled(){return true;}}
unsigned replacements=0;
RESTART
 ++replacements;
}
bool lock_ok=false,locked=false,detached=false,hidden=false,dropped=false;
uint8_t *stamp_image_buf=new uint8_t[64];
struct Descriptor {const uint8_t *data;} stamp_dsc{stamp_image_buf};
void *stamp_image=reinterpret_cast<void *>(1);
bool bsp_lvgl_lock(int){locked=lock_ok;return lock_ok;}
void bsp_lvgl_unlock(){locked=false;}
void stamp_widget_hide(){assert(locked);hidden=true;}
void lv_image_set_src(void *,void *){assert(locked);detached=true;}
void lv_image_cache_drop(void *){assert(locked&&detached);dropped=true;}
void pause_image(){
IMAGE
}
bool workspace_acquired=false;
void release_foreground(){
RELEASE
}
int main(){
 auto assembly=s_assembly;auto ring=s_ring;
 assert(!stop_locked(true)&&waited==3500&&!destroyed);
 assert(s_mqtt&&s_ring==ring&&s_assembly==assembly&&s_stop_requested);
 waited=0;start_locked();assert(waited==3500&&!destroyed&&!replacements&&s_next_connect_us==105000000);
 // Deferred teardown keeps the stopped client and buffers intact until exit.
 waited=0;finish_at=100;
 assert(stop_locked(true)&&destroyed==1&&!s_mqtt&&!s_ring&&!s_assembly);
 assert(audio_workspace::acquire(audio_workspace::Owner::Sentinel));
 memset(audio_workspace::storage,0xa5,audio_workspace::kBytes);
 assert(!audio_workspace::acquire(audio_workspace::Owner::Plugin));
 release_foreground();
 assert(audio_workspace::owner==audio_workspace::Owner::Sentinel);
 for(auto byte:audio_workspace::storage)assert(byte==0xa5);
 assert(audio_workspace::release(audio_workspace::Owner::Sentinel));
 workspace_acquired=audio_workspace::acquire(audio_workspace::Owner::Plugin);
 release_foreground();assert(!workspace_acquired&&audio_workspace::owner==audio_workspace::Owner::None);
 auto pixels=stamp_image_buf;
 pause_image();assert(stamp_image_buf==pixels&&stamp_dsc.data==pixels&&!detached&&!dropped);
 lock_ok=true;pause_image();
 assert(!stamp_image_buf&&!stamp_dsc.data&&hidden&&detached&&dropped&&!locked);
 puts("FMO stop timeout/deferred teardown, failed foreground lease isolation, LVGL lock timeout/detach-before-free PASS");
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-resource-") as td:
    p = Path(td)
    (p / "test.cc").write_text(source.replace("STOP", stop).replace("RESTART", restart).replace("IMAGE", image).replace("RELEASE", release))
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-Icomponents/bsp/include",
                    "-Icomponents/passport_fmo/src", str(p / "test.cc"), "-o", str(p / "test")],
                   cwd=root, check=True)
    subprocess.run([str(p / "test")], check=True)
