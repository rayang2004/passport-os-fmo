"""Compile the ESP book model with unavailable cloud and valid local storage."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
source = r'''
#include "fmo_book_flash.h"
#include "fmo_cloud_flash.h"
#include "nvs.h"
#include <cassert>
#include <cstdio>
#include <cstring>
int nvs_open(const char*,int,nvs_handle_t*){return ESP_ERR_NVS_NOT_FOUND;}
int nvs_get_blob(nvs_handle_t,const char*,void*,size_t*){return ESP_ERR_NVS_NOT_FOUND;}
int nvs_set_blob(nvs_handle_t,const char*,const void*,size_t){return -1;}
int nvs_commit(nvs_handle_t){return -1;}
void nvs_close(nvs_handle_t){}
namespace fmo {
ContactBook local;
unsigned cloud_reads=0,saves=0;
BookLoad flash_book_load(ContactBook *out){*out=local;out->flash_backed=true;return BookLoad::Ready;}
bool flash_book_save(const ContactBook &b){local=b;++saves;return true;}
bool flash_book_find(uint32_t,const char*,Contact*,bool *found,bool*,unsigned*){*found=false;return true;}
bool flash_book_page(unsigned,Contact*,unsigned,unsigned*,bool,uint32_t*){return false;}
CloudLoad cloud_qso_find(const char*,CloudQso*,bool *found){
 ++cloud_reads;*found=false;return CloudLoad::Unavailable;
}
}
int main(){
 fmo::ContactBook book;
 assert(fmo::load_contact_book(&book)==fmo::BookLoad::Ready);
 assert(!fmo::cloud_reads&&!fmo::saves); // Local load does no cloud I/O/write.
 assert(book.heard(1,"BG0TEST",9,100,1800000000));
 assert(fmo::cloud_reads==1&&fmo::save_contact_book(book));
 fmo::ContactBook reboot;
 assert(fmo::load_contact_book(&reboot)==fmo::BookLoad::Ready&&reboot.count==1);
 assert(reboot.contacts[0].last_stream==100&&!reboot.heard(1,"BG0TEST",9,100,1800000001));
 assert(reboot.heard(2,"BG0NEXT",9,200,1800000002)&&fmo::save_contact_book(reboot));
 assert(fmo::local.count==2);
 puts("FMO valid local book + unavailable cloud: load/heard/save/reboot replay isolation PASS");
}
'''
header = r'''
#pragma once
#include <cstddef>
using nvs_handle_t=int;
constexpr int ESP_OK=0,ESP_ERR_NVS_NOT_FOUND=1,NVS_READONLY=0,NVS_READWRITE=1;
int nvs_open(const char*,int,nvs_handle_t*);
int nvs_get_blob(nvs_handle_t,const char*,void*,size_t*);
int nvs_set_blob(nvs_handle_t,const char*,const void*,size_t);
int nvs_commit(nvs_handle_t);
void nvs_close(nvs_handle_t);
'''
with tempfile.TemporaryDirectory(prefix="fmo-local-cloud-") as td:
    p = Path(td)
    (p / "nvs.h").write_text(header)
    (p / "test.cc").write_text(source)
    subprocess.run(["c++", "-std=c++17", "-DESP_PLATFORM", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-I"+td, "-Icomponents/passport_fmo/src",
                    str(p / "test.cc"), "components/passport_fmo/src/fmo_book.cc",
                    "components/passport_fmo/src/fmo_wire.cc", "-o", str(p / "test")],
                   cwd=root, check=True)
    subprocess.run([str(p / "test")], check=True)
