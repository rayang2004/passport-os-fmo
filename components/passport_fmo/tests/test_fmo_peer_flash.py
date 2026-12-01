"""Run production stamp and keyed flash storage with real files and injected faults."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
header = r'''
#pragma once
#include <cstddef>
using nvs_handle_t=int;
constexpr int ESP_OK=0,ESP_ERR_NVS_NOT_FOUND=1,NVS_READONLY=0,NVS_READWRITE=1;
int nvs_open(const char*,int,nvs_handle_t*);
int nvs_get_blob(nvs_handle_t,const char*,void*,size_t*);
int nvs_set_blob(nvs_handle_t,const char*,const void*,size_t);
int nvs_commit(nvs_handle_t);void nvs_close(nvs_handle_t);
'''
source = r'''
#include "fmo_stamp.h"
#include "fmo_keyed_flash.h"
#include "fmo_wire.h"
#include "fmo_book.h"
#include "cJSON.h"
#include "nvs.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <vector>
using Blob=std::vector<uint8_t>;
std::map<std::string,Blob> data,pending;
bool fail_commit=false,ambiguous=false,fail_sync=false,fail_read=false,fail_mount=false;
int fail_write_at=0,writes=0;unsigned mounts=0;
bool guard_alloc=false;size_t peak_alloc=0;
void *operator new(size_t n){
 if(guard_alloc){peak_alloc=std::max(peak_alloc,n);assert(n<=4096);}
 if(auto *p=std::malloc(n))return p;throw std::bad_alloc();
}
void *operator new[](size_t n){return ::operator new(n);}
void *operator new(size_t n,const std::nothrow_t&) noexcept{try{return ::operator new(n);}catch(...){return nullptr;}}
void *operator new[](size_t n,const std::nothrow_t&) noexcept{return ::operator new(n,std::nothrow);}
void operator delete(void *p) noexcept{std::free(p);}
void operator delete[](void *p) noexcept{std::free(p);}
void operator delete(void *p,size_t) noexcept{std::free(p);}
void operator delete[](void *p,size_t) noexcept{std::free(p);}
void operator delete(void *p,const std::nothrow_t&) noexcept{std::free(p);}
void operator delete[](void *p,const std::nothrow_t&) noexcept{std::free(p);}
int nvs_open(const char *ns,int mode,int *h){assert(!strcmp(ns,"fmo_os"));*h=mode;if(mode==NVS_READWRITE)pending=data;return 0;}
int nvs_get_blob(int,const char *k,void *p,size_t *n){
 auto it=data.find(k);if(it==data.end())return 1;
 if(!p){*n=it->second.size();return 0;}
 if(*n<it->second.size())return -1;
 *n=it->second.size();memcpy(p,it->second.data(),*n);return 0;
}
int nvs_set_blob(int,const char *k,const void *p,size_t n){const auto *b=static_cast<const uint8_t*>(p);pending[k]=Blob(b,b+n);return 0;}
int nvs_commit(int){if(!fail_commit||ambiguous)data=pending;return fail_commit?-1:0;}
void nvs_close(int){}
int fmo_storage_acquire(bool){if(fail_mount)return -1;assert(!mounts);++mounts;return 0;}
void fmo_storage_release(){assert(mounts);--mounts;}
extern "C" int home_storage_acquire(bool v){return fmo_storage_acquire(v);}
extern "C" void home_storage_release(){fmo_storage_release();}
extern "C" size_t __real_fwrite(const void*,size_t,size_t,FILE*);
extern "C" size_t __wrap_fwrite(const void *p,size_t s,size_t n,FILE *f){
 if(++writes==fail_write_at){if(s*n>1)__real_fwrite(p,1,s*n/2,f);return 0;}
 return __real_fwrite(p,s,n,f);
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd){return fail_sync?-1:__real_fsync(fd);}
extern "C" size_t __real_fread(void*,size_t,size_t,FILE*);
extern "C" size_t __wrap_fread(void *p,size_t s,size_t n,FILE *f){return fail_read?0:__real_fread(p,s,n,f);}
using namespace fmo;
namespace fmo {bool save_legacy_peer_stamps(const PeerStamps &);}
namespace fmo {
BookLoad load_contact_book(ContactBook *book){*book={};return BookLoad::Missing;}
bool save_contact_book(const ContactBook&){return true;}
}
using esp_err_t=int;struct httpd_req_t {};
using Json=std::unique_ptr<cJSON,decltype(&cJSON_Delete)>;
std::string response;
int send(httpd_req_t*,cJSON *j){char *p=cJSON_PrintUnformatted(j);assert(p);response=p;cJSON_free(p);return 0;}
int fail(httpd_req_t*,const char*){return -1;}
const char *field(const cJSON *j,const char *key){const auto *s=cJSON_GetObjectItemCaseSensitive(j,key);return cJSON_IsString(s)?s->valuestring:nullptr;}
HTTP_RESTORE
std::string call(unsigned i){char p[13];snprintf(p,sizeof(p),"BG8T%u",i);return p;}
unsigned bucket(const std::string &call){uint32_t h=2166136261u;for(char c:call){h^=uint8_t(c);h*=16777619u;}return h%48;}
Blob read_file(const std::string &p){
 FILE *f=fopen(p.c_str(),"rb");assert(f);Blob out;uint8_t b[512];size_t n;
 while((n=fread(b,1,sizeof(b),f)))out.insert(out.end(),b,b+n);
 assert(!ferror(f));fclose(f);return out;
}
void write_file(const std::string &p,const Blob &v){FILE *f=fopen(p.c_str(),"wb");assert(f);assert(fwrite(v.data(),1,v.size(),f)==v.size());assert(!fclose(f));}
void put32(uint8_t *p,uint32_t n){for(unsigned i=0;i<4;++i)p[i]=n>>(i*8);}
std::string active(unsigned b){
 char p[80];snprintf(p,sizeof(p),"./fmo-psty_idx-%02u-%u.bin",b,data.at("psty_idx")[8+b*12]);return p;
}
int main(){
 PeerStamps legacy;assert(legacy.remember("BG0OLD","G012"));assert(save_legacy_peer_stamps(legacy));
 const auto old=data.at("psty_v1");
 PeerStamps peers;assert(load_peer_stamps(&peers)==StampLoad::Ready&&peers.flash_backed);
 // A failed migration leaves the read-only source intact, even after reboot.
 fail_commit=true;assert(!save_peer_stamps(peers));fail_commit=false;
 assert(data.at("psty_v1")==old&&!data.count("psty_idx"));
 assert(load_peer_stamps(&peers)==StampLoad::Ready);
 assert(save_peer_stamps(peers)&&data.at("psty_v1")==old);
 for(unsigned i=0;i<512;++i){assert(peers.remember(call(i).c_str(),"G003"));assert(peers.count<=64);}
 assert(save_peer_stamps(peers));
 PeerStamps boot;assert(load_peer_stamps(&boot)==StampLoad::Ready&&boot.count==64);
 for(unsigned i=0;i<512;++i)assert(boot.find(call(i).c_str())&&!strcmp(boot.find(call(i).c_str()),"G003"));
 assert(boot.find("P-BG0OLD")&&!strcmp(boot.find("P-BG0OLD"),"G012"));
 PeerStampEntry rows[64];unsigned total=0;
 assert(peer_stamps_page(boot,0,rows,64,&total)&&total==513);
 unsigned enumerated=0;
 for(unsigned offset=0;offset<total;offset+=64){
  assert(peer_stamps_page(boot,offset,rows,64,&total));enumerated+=std::min(64u,total-offset);
 }
 assert(enumerated==513);
 // Saving a clean stale cache must not roll back another task's changed style.
 auto stale=boot;
 assert(boot.remember("BG0OLD","G004"));assert(save_peer_stamps(boot));
 assert(save_peer_stamps(stale));
 PeerStamps verify;assert(load_peer_stamps(&verify)==StampLoad::Ready&&!strcmp(verify.find("BG0OLD"),"G004"));
 // All changed buckets are published together. Partial write/sync/commit
 // failures leave the selected files unchanged and a retry remains possible.
 PeerStamps batch;assert(batch.remember("BG1NEW","G001")&&batch.remember("BG2NEW","G002"));
 const auto selector=data.at("psty_idx");
 std::map<std::string,Blob> selected;
 for(unsigned b=0;b<48;++b)if(data.at("psty_idx")[8+b*12+4]||data.at("psty_idx")[8+b*12+5])selected[active(b)]=read_file(active(b));
 for(unsigned failure:{1u,2u,3u,4u}){
  writes=0;fail_write_at=failure;assert(!save_peer_stamps(batch));fail_write_at=0;
  assert(data.at("psty_idx")==selector);
  for(const auto &v:selected)assert(read_file(v.first)==v.second);
 }
 fail_sync=true;assert(!save_peer_stamps(batch));fail_sync=false;
 fail_commit=true;assert(!save_peer_stamps(batch));fail_commit=false;
 assert(data.at("psty_idx")==selector);assert(save_peer_stamps(batch));
 assert(load_peer_stamps(&verify)==StampLoad::Ready&&verify.find("BG2NEW"));
 PeerStamps more;assert(more.remember("BG3NEW","G003"));
 fail_commit=true;ambiguous=true;assert(!save_peer_stamps(more));fail_commit=false;ambiguous=false;
 assert(load_peer_stamps(&verify)==StampLoad::Ready&&verify.find("BG3NEW"));
 assert(save_peer_stamps(more));
 // Run the production local-import handler with the real style store: a full
 // hot cache does not prevent new styles, and validation precedes all writes.
 std::string import="{\"v\":1,\"contacts\":[";
 for(unsigned i=0;i<16;++i){
  char row[256];snprintf(row,sizeof(row),"%s{\"callsign\":\"BG9I%u\",\"uid\":0,\"relay_uid\":0,\"first_seen\":1800000000,\"last_seen\":1800000010,\"receptions\":1,\"stamp_style\":\"G008\"}",i?",":"",i);import+=row;
 }
 import+="]}";httpd_req_t request;
 Json input(cJSON_Parse(import.c_str()),cJSON_Delete);assert(input);
 auto invalid=import;const auto pos=invalid.rfind("G008");invalid.replace(pos,4,"bad");
 Json bad(cJSON_Parse(invalid.c_str()),cJSON_Delete);const auto before_import=data.at("psty_idx");
 assert(restore_contacts(&request,bad.get())==-1&&data.at("psty_idx")==before_import);
 assert(restore_contacts(&request,input.get())==0);
 Json imported(cJSON_Parse(response.c_str()),cJSON_Delete);
 assert(cJSON_GetObjectItem(imported.get(),"styles_added")->valueint==16);
 assert(load_peer_stamps(&verify)==StampLoad::Ready);
 for(unsigned i=0;i<16;++i){char c[13];snprintf(c,sizeof(c),"BG9I%u",i);assert(verify.find(c)&&!strcmp(verify.find(c),"G008"));}
 assert(verify.find("BG0OLD")&&!strcmp(verify.find("BG0OLD"),"G004"));
 // Corrupt selected data cannot silently fall back to the smaller legacy book.
 auto file=active(bucket("BG3NEW"));auto bytes=read_file(file);bytes.back()^=1;write_file(file,bytes);
 assert(load_peer_stamps(&verify)==StampLoad::Unavailable&&!save_peer_stamps(more));
 bytes.back()^=1;write_file(file,bytes);
 data["psty_idx"][20]^=1;assert(load_peer_stamps(&verify)==StampLoad::Unavailable);
 data["psty_idx"][20]^=1;
 fail_read=true;assert(load_peer_stamps(&verify)==StampLoad::Unavailable);fail_read=false;
 fail_mount=true;assert(load_peer_stamps(&verify)==StampLoad::Unavailable);fail_mount=false;
 // Build the full logical capacity independently: all 48 buckets, each 272.
 data.clear();
 for(const auto &p:std::filesystem::directory_iterator("."))if(p.path().filename().string().find("fmo-psty_idx-")==0)std::filesystem::remove(p.path());
 Blob idx(588,0);memcpy(idx.data(),"FKI1",4);put32(idx.data()+4,21);
 std::vector<std::string> calls[48];
 for(unsigned i=0,done=0;done<kKeyedCapacity;++i){auto c=call(i);auto b=bucket(c);if(calls[b].size()<272){calls[b].push_back(c);++done;}}
 for(unsigned b=0;b<48;++b){
  std::sort(calls[b].begin(),calls[b].end());Blob file(8+272*21,0);memcpy(file.data(),"FKB1",4);put32(file.data()+4,272);
  for(unsigned i=0;i<272;++i){memcpy(file.data()+8+i*21,calls[b][i].c_str(),calls[b][i].size());memcpy(file.data()+8+i*21+13,"G011",4);}
  char p[80];snprintf(p,sizeof(p),"./fmo-psty_idx-%02u-0.bin",b);write_file(p,file);
  put32(idx.data()+8+b*12+4,272);put32(idx.data()+8+b*12+8,crc32(file.data(),file.size()));
 }
 put32(idx.data()+584,crc32(idx.data(),584));data["psty_idx"]=idx;
 guard_alloc=true;
 assert(load_peer_stamps(&verify)==StampLoad::Ready);
 for(unsigned offset=0;offset<kKeyedCapacity;offset+=64)assert(peer_stamps_page(verify,offset,rows,64,&total)&&total==kKeyedCapacity);
 struct Visit {std::vector<std::string> *calls;unsigned at[48]{};unsigned seen=0;} visit{calls};
 assert(peer_stamps_visit(verify,&visit,[](void *p,const PeerStampEntry &s){
  auto &v=*static_cast<Visit *>(p);auto b=bucket(s.callsign);
  assert(v.calls[b][v.at[b]++]==s.callsign&&!strcmp(s.style_id,"G011"));++v.seen;return true;
 },&total)&&total==kKeyedCapacity&&visit.seen==total);
 total=99;assert(!peer_stamps_visit(verify,nullptr,[](void *,const PeerStampEntry &){return false;},&total)&&total==99);
 auto last=calls[47].back();assert(verify.find(last.c_str())&&!strcmp(verify.find(last.c_str()),"G011"));
 guard_alloc=false;
 // Full bucket refuses a new key before mutating the hot working set. An
 // existing key can still be updated and flushed, so maintenance is not stuck.
 unsigned i=100000;while(bucket(call(i))!=47)++i;
 const auto before=verify;assert(!verify.remember(call(i).c_str(),"G001"));assert(!memcmp(&before,&verify,sizeof(verify)));
 assert(verify.remember(last.c_str(),"G009")&&save_peer_stamps(verify));
 assert(load_peer_stamps(&boot)==StampLoad::Ready&&!strcmp(boot.find(last.c_str()),"G009"));
 // Pending new styles reserve the remaining bucket slots before the next
 // maintenance flush. They cannot overfill an almost-full durable bucket.
 file=active(47);bytes=read_file(file);bytes.resize(bytes.size()-42);put32(bytes.data()+4,270);write_file(file,bytes);
 put32(data["psty_idx"].data()+8+47*12+4,270);
 put32(data["psty_idx"].data()+8+47*12+8,crc32(bytes.data(),bytes.size()));
 put32(data["psty_idx"].data()+584,crc32(data["psty_idx"].data(),584));
 assert(load_peer_stamps(&boot)==StampLoad::Ready);
 unsigned next=100001;
 for(unsigned n=0;n<3;++n){
  while(bucket(call(next))!=47)++next;
  const auto before=boot;const bool accepted=boot.remember(call(next++).c_str(),"G002");
  assert(accepted==(n<2));if(!accepted)assert(!memcmp(&before,&boot,sizeof(boot)));
 }
 assert(save_peer_stamps(boot));
 assert(!mounts);
 printf("FMO peer flash: 13056 full paging/cold styles; migration, atomic faults, corruption, full bucket, stale cache PASS (peak allocation %zu)\n",peak_alloc);
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-peer-flash-") as d:
    p = Path(d)
    (p / "nvs.h").write_text(header)
    http = (root / "components/passport_fmo/src/fmo_http.cc").read_text()
    start = http.index("esp_err_t restore_contacts(")
    end = http.index("#ifdef ESP_PLATFORM\nconst char *cloud_request(", start)
    (p / "test.cc").write_text(source.replace("HTTP_RESTORE", http[start:end]))
    subprocess.run(
        ["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
         "-Wno-misleading-indentation", "-fsanitize=address,undefined", "-g",
         "-DFMO_KEYED_FLASH", '-DFMO_KEYED_BASE="."',
         '-DFMO_STAMP_BASE="."', "-I" + d, "-Icomponents/passport_fmo/src",
         "-Itests/vendor/cjson", str(p / "test.cc"),
         "components/passport_fmo/src/fmo_keyed_flash.cc",
         "components/passport_fmo/src/fmo_stamp.cc",
         "components/passport_fmo/src/fmo_wire.cc", "tests/vendor/cjson/cJSON.c",
         "-Wl,--wrap=fwrite", "-Wl,--wrap=fsync", "-Wl,--wrap=fread",
         "-o", str(p / "test")], cwd=root, check=True)
    subprocess.run([str(p / "test")], cwd=p, check=True)
