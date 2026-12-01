"""Run production gallery filesystem with the actual LVGL binary decoder."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
lvgl = root / "managed_components/lvgl__lvgl"
if not lvgl.is_dir():
    raise SystemExit("Native gallery test requires managed LVGL: run idf.py reconfigure")
s = (root / "components/passport_fmo/src/fmo_gallery.cc").read_text()

def function(signature):
    start = s.index(signature)
    p = s.index("{", start) + 1
    depth = 1
    while depth:
        depth += (s[p] == "{") - (s[p] == "}")
        p += 1
    return s[start:p]

production = "\n".join(function(sig) for sig in [
    "uint32_t update_crc(", "bool file_crc(",
    "int GalleryList::find(", "bool gallery_id_valid(",
])
production += "\n" + s[s.index("struct NativeFile {"):s.index("std::string image_path(")]
production += "\n" + function("bool gallery_native_source(")
production += "\n" + function("bool gallery_clear(")
source = r'''
#include "lvgl.h"
#include "src/draw/lv_image_decoder_private.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "fmo_gallery.h"
#include "fmo_wire.h"
#include <algorithm>
#include <memory>
#include <mutex>
#include <atomic>
#include <future>
#include <chrono>
#include <new>
#include <cstring>
#include <cstdio>
#include <cassert>
#include <vector>
#include <thread>
#include <dirent.h>
#ifdef ESP_PLATFORM
#include "esp_rom_crc.h"
#endif
namespace fmo {
constexpr unsigned side=104,pixels=side*side;
std::mutex mutex;std::atomic<unsigned> native_readers{0};unsigned mounts=0;bool fail_mount=false;
GalleryList selected;
struct Mount {
 bool ok;
 Mount():ok(!fail_mount){if(ok)++mounts;}
 ~Mount(){if(ok){assert(mounts);--mounts;}}
};
bool load_locked(GalleryList *out){*out=selected;return true;}
PRODUCTION
}
void put(const char *name,const std::vector<uint8_t> &bytes){
 FILE *f=fopen(name,"wb");assert(f);
 assert(fwrite(bytes.data(),1,bytes.size(),f)==bytes.size());assert(!fclose(f));
}
std::vector<uint16_t> frame(104*104);
void flush(lv_display_t *display,const lv_area_t *area,uint8_t *data){
 const auto *rgb=reinterpret_cast<const uint16_t *>(data);
 for(int y=area->y1;y<=area->y2;++y)
  for(int x=area->x1;x<=area->x2;++x)frame[y*104+x]=*rgb++;
 lv_display_flush_ready(display);
}
int main(){
 using namespace fmo;
 lv_init();static_assert(LV_BIN_DECODER_RAM_LOAD==0);
 const auto *known=reinterpret_cast<const uint8_t *>("123456789");
 assert(~update_crc(0xffffffffu,known,9)==0xcbf43926u);
 assert(~update_crc(update_crc(0xffffffffu,known,4),known+4,5)==0xcbf43926u);
 selected.count=1;strcpy(selected.entries[0].id,"P001");
 for(bool color:{true,false}){
  std::vector<uint8_t> raw(color?pixels*3:pixels);
  for(unsigned i=0;i<pixels;++i){
   if(color){uint16_t rgb=(i*719u)^0xa35f;raw[i*2]=rgb;raw[i*2+1]=rgb>>8;}
   raw[(color?pixels*2:0)+i]=i%256;
  }
  selected.entries[0].revision=crc32(raw.data(),raw.size());
  char disk[32],path[32];
  snprintf(disk,sizeof(disk),"fmo-g-P001-%08x.bin",selected.entries[0].revision);
  put(disk,raw);
  assert(gallery_native_source("P001",path));
  assert(mounts==0&&native_readers==0);
  lv_image_decoder_dsc_t dsc{};
  assert(lv_image_decoder_open(&dsc,path,nullptr)==LV_RESULT_OK);
  assert(dsc.header.w==104&&dsc.header.h==104&&dsc.header.stride==208);
  assert(dsc.header.cf==LV_COLOR_FORMAT_RGB565A8&&!dsc.decoded);
  assert(mounts&&native_readers);
  // A worker cannot unlink a source while any decoder still holds it.
  bool cleared=true;
  std::thread worker([&]{cleared=gallery_clear();});worker.join();assert(!cleared);
  for(const lv_area_t area:std::vector<lv_area_t>{{0,0,103,103},{1,2,5,8},{99,100,103,103},{103,103,103,103}}){
   lv_area_t decoded{LV_COORD_MIN,LV_COORD_MIN,LV_COORD_MIN,LV_COORD_MIN};
   for(int y=area.y1;y<=area.y2;++y){
    assert(lv_image_decoder_get_area(&dsc,&area,&decoded)==LV_RESULT_OK);
    assert(decoded.y1==y&&decoded.y2==y);
    const auto *buf=dsc.decoded;assert(buf&&buf->header.h==1&&buf->data_size<1024);
    for(int x=area.x1;x<=area.x2;++x){
     const unsigned i=y*side+x,j=x-area.x1;
     assert(buf->data[j*2]==(color?raw[i*2]:255));
     assert(buf->data[j*2+1]==(color?raw[i*2+1]:255));
     assert(buf->data[buf->header.stride+j]==raw[(color?pixels*2:0)+i]);
    }
   }
   assert(lv_image_decoder_get_area(&dsc,&area,&decoded)==LV_RESULT_INVALID);
  }
  lv_image_decoder_close(&dsc);assert(!mounts&&!native_readers);
  // Exercise the actual software draw/blend path with partial display strips.
  auto *display=lv_display_create(side,side);assert(display);
  lv_display_set_color_format(display,LV_COLOR_FORMAT_RGB565);
  std::vector<uint8_t> strip(side*2*12);
  lv_display_set_buffers(display,strip.data(),nullptr,strip.size(),LV_DISPLAY_RENDER_MODE_PARTIAL);
  lv_display_set_flush_cb(display,flush);
  auto *screen=lv_display_get_screen_active(display);
  lv_obj_set_style_bg_color(screen,lv_color_black(),0);
  lv_obj_set_style_bg_opa(screen,LV_OPA_COVER,0);
  auto *image=lv_image_create(screen);lv_image_set_src(image,path);lv_obj_set_pos(image,0,0);
  lv_refr_now(display);
  assert(frame[0]==0); // transparent source over black
  const uint16_t opaque=color?uint16_t(raw[510])|uint16_t(raw[511])<<8:0xffff;
  assert(frame[255]==opaque);
  if(!color){assert(frame[128]!=0&&frame[128]!=0xffff);} // retained half transparency
  lv_display_delete(display);assert(!mounts&&!native_readers);
  // A long directory TLS sync must not stall LVGL file open or close.
  void *closing=native_open(nullptr,disk,LV_FS_MODE_RD);assert(closing);
  mutex.lock();
  auto open_future=std::async(std::launch::async,[&]{return native_open(nullptr,disk,LV_FS_MODE_RD);});
  const auto open_ready=open_future.wait_for(std::chrono::seconds(1));
  auto close_future=std::async(std::launch::async,[&]{return native_close(nullptr,closing);});
  const auto ready=close_future.wait_for(std::chrono::seconds(1));
  mutex.unlock();
  assert(open_ready==std::future_status::ready&&!open_future.get());
  assert(ready==std::future_status::ready&&close_future.get()==LV_FS_RES_OK);
  assert(!mounts&&!native_readers);
  // Header/plane boundary reads, EOF and overflow through real lv_fs.
  lv_fs_file_t file{};assert(lv_fs_open(&file,path,LV_FS_MODE_RD)==LV_FS_RES_OK);
  uint32_t read=0,pos=0;uint8_t bytes[32];
  assert(lv_fs_seek(&file,sizeof(lv_image_header_t)-1,LV_FS_SEEK_SET)==LV_FS_RES_OK);
  assert(lv_fs_read(&file,bytes,4,&read)==LV_FS_RES_OK&&read==4);
  assert(bytes[1]==(color?raw[0]:255));
  assert(lv_fs_seek(&file,sizeof(lv_image_header_t)+pixels*2-1,LV_FS_SEEK_SET)==LV_FS_RES_OK);
  assert(lv_fs_read(&file,bytes,4,&read)==LV_FS_RES_OK&&read==4);
  assert(bytes[1]==raw[color?pixels*2:0]);
  assert(lv_fs_seek(&file,0,LV_FS_SEEK_END)==LV_FS_RES_OK);
  assert(lv_fs_read(&file,bytes,32,&read)==LV_FS_RES_OK&&!read);
  assert(lv_fs_tell(&file,&pos)==LV_FS_RES_OK&&pos==sizeof(lv_image_header_t)+pixels*3);
  assert(lv_fs_seek(&file,UINT32_MAX,LV_FS_SEEK_CUR)==LV_FS_RES_INV_PARAM);
  lv_fs_close(&file);assert(!mounts&&!native_readers);
  for(const char *bad:{"F:/../fmo-g-P001-00000001.bin","F:/fmo-g-X001-00000001.bin",
       "F:/fmo-g-P001-00000000.bin","F:/fmo-g-P001-00000001.bin/","F:/fmo-g-P001-gggggggg.bin"}){
   assert(lv_fs_open(&file,bad,LV_FS_MODE_RD)!=LV_FS_RES_OK);
  }
  assert(lv_fs_open(&file,path,LV_FS_MODE_WR)!=LV_FS_RES_OK);
  fail_mount=true;assert(!gallery_native_source("P001",path));fail_mount=false;
  raw[0]^=1;put(disk,raw);assert(!gallery_native_source("P001",path)); // cached header must not hide bad CRC
  raw.pop_back();put(disk,raw);assert(!gallery_native_source("P001",path));
  assert(gallery_clear());assert(!gallery_native_source("P001",path));
  assert(!mounts&&!native_readers);
 }
 // The driver belongs to the LVGL lifetime; deinit frees list nodes only.
 // Release its owned allocation after the list and all images are gone.
 auto *driver=lv_fs_get_drv('F');assert(driver);
 lv_deinit();driver->remove_cb(driver);
 puts("FMO native gallery: real LVGL row decoder/color/alpha/crop/CRC/EOF/concurrent clear PASS");
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-native-lvgl-") as d:
    p = Path(d)
    (p / "lv_conf.h").write_text("""
#define LV_CONF_H
#define LV_USE_STDLIB_MALLOC LV_STDLIB_CLIB
#define LV_USE_OS LV_OS_NONE
#define LV_USE_LOG 0
#define LV_BIN_DECODER_RAM_LOAD 0
#define LV_DRAW_BUF_STRIDE_ALIGN 1
#define LV_USE_THORVG_INTERNAL 0
#define LV_USE_THORVG_EXTERNAL 0
#define LV_USE_VECTOR_GRAPHIC 0
""")
    # Build the repository dependency itself, with sanitizers covering its reads.
    subprocess.run([
        "cmake", "-S", str(lvgl), "-B", str(p / "build"),
        f"-DLV_BUILD_CONF_PATH={p / 'lv_conf.h'}",
        "-DCONFIG_LV_BUILD_DEMOS=OFF", "-DCONFIG_LV_BUILD_EXAMPLES=OFF",
        "-DCONFIG_LV_USE_THORVG_INTERNAL=OFF",
        "-DCMAKE_C_FLAGS=-fsanitize=address,undefined -g -O1",
    ], check=True, stdout=subprocess.DEVNULL)
    subprocess.run(["cmake", "--build", str(p / "build"), "--target", "lvgl", "-j4"],
                   check=True, stdout=subprocess.DEVNULL)
    (p / "test.cc").write_text(source.replace("PRODUCTION", production.replace(
        "/storage/", "./").replace(
        'opendir("/storage")', 'opendir(".")')))
    rom_flags = []
    idf = Path(os.environ.get("IDF_PATH", "/data/user/fmo-parity-cache/esp-idf"))
    rom = idf / "components/esp_rom/linux/esp_rom_crc.c"
    if rom.is_file():
        rom_flags = ["-DESP_PLATFORM", f"-I{idf / 'components/esp_rom/include'}", str(rom)]
    subprocess.run([
        "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-misleading-indentation",
        "-fsanitize=address,undefined", "-g", "-pthread", "-DLV_KCONFIG_IGNORE",
        f'-DLV_CONF_PATH="{p / "lv_conf.h"}"',
        f"-I{lvgl}", "-Imain", "-Icomponents/passport_fmo/src", "-Itests/vendor/cjson",
        str(p / "test.cc"), "components/passport_fmo/src/fmo_wire.cc", "tests/vendor/cjson/cJSON.c",
        *rom_flags,
        str(p / "build/lib/liblvgl.a"), "-lm", "-o", str(p / "test"),
    ], cwd=root, check=True)
    subprocess.run([str(p / "test")], cwd=p, check=True)
