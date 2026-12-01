"""Exercise full-capacity atomic streams against the actual keyed flash TU."""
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
#include "fmo_keyed_flash.h"
#include "fmo_wire.h"
#include "nvs.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <new>
#include <string>
#include <vector>
using namespace fmo;
using Blob=std::vector<uint8_t>;
using Row=std::array<uint8_t,25>;
std::map<std::string,Blob> data,pending;
bool guard=false,fail_commit=false,ambiguous=false,fail_sync=false,fail_read=false,fail_mount=false;
unsigned writes=0,fail_write_at=0,mounts=0,commits=0;size_t peak=0;
void *operator new(size_t n){
 if(guard){peak=std::max(peak,n);assert(n<=4096);}
 if(auto p=std::malloc(n))return p;throw std::bad_alloc();
}
void *operator new[](size_t n){return ::operator new(n);}
void *operator new(size_t n,const std::nothrow_t&) noexcept{try{return ::operator new(n);}catch(...){return nullptr;}}
void *operator new[](size_t n,const std::nothrow_t&) noexcept{return ::operator new(n,std::nothrow);}
void operator delete(void *p) noexcept{std::free(p);}
void operator delete[](void *p) noexcept{std::free(p);}
void operator delete(void *p,size_t) noexcept{std::free(p);}
void operator delete[](void *p,size_t) noexcept{std::free(p);}
int nvs_open(const char *,int mode,int *h){*h=mode;if(mode==NVS_READWRITE)pending=data;return 0;}
int nvs_get_blob(int,const char *k,void *p,size_t *n){
 auto it=data.find(k);if(it==data.end())return 1;
 if(!p){*n=it->second.size();return 0;}if(*n<it->second.size())return -1;
 *n=it->second.size();memcpy(p,it->second.data(),*n);return 0;
}
int nvs_set_blob(int,const char *k,const void *p,size_t n){auto b=static_cast<const uint8_t*>(p);pending[k]=Blob(b,b+n);return 0;}
int nvs_commit(int){++commits;if(!fail_commit||ambiguous)data=pending;return fail_commit?-1:0;}
void nvs_close(int){}
int fmo_storage_acquire(bool){if(fail_mount)return -1;assert(!mounts);++mounts;return 0;}
void fmo_storage_release(){assert(mounts);--mounts;}
extern "C" size_t __real_fwrite(const void*,size_t,size_t,FILE*);
extern "C" size_t __wrap_fwrite(const void *p,size_t s,size_t n,FILE *f){
 if(++writes==fail_write_at){if(s*n>1)__real_fwrite(p,1,s*n/2,f);return 0;}return __real_fwrite(p,s,n,f);
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd){return fail_sync?-1:__real_fsync(fd);}
extern "C" size_t __real_fread(void*,size_t,size_t,FILE*);
extern "C" size_t __wrap_fread(void *p,size_t s,size_t n,FILE *f){return fail_read?0:__real_fread(p,s,n,f);}
bool valid(const uint8_t *p){
 for(unsigned i=0;p[i]&&i<12;++i)if(p[i]<'0'||p[i]>'Z')return false;
 return p[13]!=0;
}
void merge(uint8_t *p,const uint8_t *v){p[13]=std::max(p[13],v[13]);}
const KeyedSpec spec{"stream_idx",25,valid,merge};
struct Input {
 std::vector<Row> buckets[48];unsigned b=0,at=0,pass[48]{};
 int reset_fail=-1,error_bucket=-1,mutate_bucket=-1;
 static bool reset(void *p,unsigned b){
  auto &v=*static_cast<Input*>(p);v.b=b;v.at=0;++v.pass[b];return int(b)!=v.reset_fail;
 }
 static KeyedRead next(void *p,uint8_t *row){
  auto &v=*static_cast<Input*>(p);
  if(int(v.b)==v.error_bucket&&v.at==v.buckets[v.b].size())return KeyedRead::Error;
  if(v.at==v.buckets[v.b].size())return KeyedRead::End;
  auto r=v.buckets[v.b][v.at++];
  if(int(v.b)==v.mutate_bucket&&v.pass[v.b]%2==0)++r[13];
  memcpy(row,r.data(),25);return KeyedRead::Row;
 }
 KeyedStream stream(){std::fill(std::begin(pass),std::end(pass),0);return {this,reset,next};}
 void sort(){for(auto &b:buckets)std::sort(b.begin(),b.end(),[](const Row &a,const Row &v){return strcmp((const char*)a.data(),(const char*)v.data())<0;});}
 void add(unsigned i,uint8_t value=1){
  Row r{};snprintf((char*)r.data(),13,"BG8S%u",i);r[13]=value;buckets[keyed_bucket((char*)r.data())].push_back(r);
 }
};
unsigned total(){unsigned n=0;assert(keyed_page(spec,0,nullptr,0,&n)==KeyedLoad::Ready);return n;}
std::string active(unsigned b){char p[80];snprintf(p,sizeof(p),"./fmo-stream_idx-%02u-%u.bin",b,data.at(spec.name)[8+b*12]);return p;}
Blob bytes(const std::string &p){FILE *f=fopen(p.c_str(),"rb");assert(f);Blob b;uint8_t chunk[512];size_t n;while((n=fread(chunk,1,512,f)))b.insert(b.end(),chunk,chunk+n);assert(!ferror(f));fclose(f);return b;}
int main(){
 Input empty;assert(keyed_save_stream(spec,empty.stream())&&total()==0);
 Input initial;for(unsigned i=0;i<512;++i)initial.add(i);initial.sort();
 guard=true;assert(keyed_save_stream(spec,initial.stream()));guard=false;
 assert(total()==512&&commits==2&&peak<=4096);
 const auto selector=data.at(spec.name);std::map<std::string,Blob> selected;
 for(unsigned b=0;b<48;++b)selected[active(b)]=bytes(active(b));
 // Even an initially unchanged bucket must reject a different replay.
 initial.mutate_bucket=47;assert(!keyed_save_stream(spec,initial.stream()));initial.mutate_bucket=-1;
 assert(data.at(spec.name)==selector);
 Input updates;for(unsigned i=0;i<1024;++i)updates.add(i,2);updates.sort();
 auto unchanged=[&](){
  assert(data.at(spec.name)==selector);
  for(const auto &v:selected)assert(bytes(v.first)==v.second);
 };
 // Late input errors after earlier buckets have been staged remain atomic.
 updates.error_bucket=47;assert(!keyed_save_stream(spec,updates.stream()));updates.error_bucket=-1;unchanged();
 updates.reset_fail=47;assert(!keyed_save_stream(spec,updates.stream()));updates.reset_fail=-1;unchanged();
 updates.mutate_bucket=47;assert(!keyed_save_stream(spec,updates.stream()));updates.mutate_bucket=-1;unchanged();
 auto row=updates.buckets[47].back();updates.buckets[47].push_back(row);
 assert(!keyed_save_stream(spec,updates.stream()));updates.buckets[47].pop_back();unchanged();
 std::swap(updates.buckets[47][0],updates.buckets[47][1]);
 assert(!keyed_save_stream(spec,updates.stream()));updates.sort();unchanged();
 row=updates.buckets[47].back();updates.buckets[47].back()[13]=0;
 assert(!keyed_save_stream(spec,updates.stream()));updates.buckets[47].back()=row;unchanged();
 for(unsigned fail:{1u,2u,513u}){writes=0;fail_write_at=fail;assert(!keyed_save_stream(spec,updates.stream()));fail_write_at=0;unchanged();}
 fail_sync=true;assert(!keyed_save_stream(spec,updates.stream()));fail_sync=false;unchanged();
 fail_commit=true;assert(!keyed_save_stream(spec,updates.stream()));fail_commit=false;unchanged();
 fail_read=true;assert(!keyed_save_stream(spec,updates.stream()));fail_read=false;unchanged();
 fail_mount=true;assert(!keyed_save_stream(spec,updates.stream()));fail_mount=false;unchanged();
 assert(keyed_save_stream(spec,updates.stream())&&total()==1024);
 auto committed=commits;assert(keyed_save_stream(spec,updates.stream())&&commits==committed);
 Input extra;extra.add(100000);extra.sort();
 fail_commit=true;ambiguous=true;assert(!keyed_save_stream(spec,extra.stream()));fail_commit=false;ambiguous=false;
 assert(total()==1025);assert(keyed_save_stream(spec,extra.stream()));
 // Fresh full-capacity stream, followed by a late full-bucket overflow.
 data.clear();for(auto &p:std::filesystem::directory_iterator("."))if(p.path().filename().string().find("fmo-stream_idx-")==0)std::filesystem::remove(p);
 Input full;unsigned added=0;
 for(unsigned i=0;added<kKeyedCapacity;++i){
  Row r{};snprintf((char*)r.data(),13,"BG8S%u",i);r[13]=3;auto b=keyed_bucket((char*)r.data());
  if(full.buckets[b].size()<272){full.buckets[b].push_back(r);++added;}
 }
 full.sort();guard=true;assert(keyed_save_stream(spec,full.stream()));guard=false;
 assert(total()==kKeyedCapacity);
 Row page[8];unsigned n=0;assert(keyed_page(spec,kKeyedCapacity-1,page,8,&n)==KeyedLoad::Ready&&n==kKeyedCapacity);
 assert(!memcmp(page[0].data(),full.buckets[47].back().data(),25));
 Input overflow;
 for(unsigned i=200000;;++i){overflow.add(i);if(!overflow.buckets[47].empty())break;for(auto &b:overflow.buckets)b.clear();}
 auto index=data.at(spec.name);assert(!keyed_save_stream(spec,overflow.stream())&&data.at(spec.name)==index&&total()==kKeyedCapacity);
 Row result{};bool found=false;assert(keyed_find(spec,(char*)page[0].data(),result.data(),&found)==KeyedLoad::Ready&&found&&result==page[0]);
 printf("FMO keyed stream full-capacity/atomic/replay/fault regression PASS (peak allocation %zu)\n",peak);
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-keyed-stream-") as td:
    p = Path(td)
    (p / "nvs.h").write_text(header)
    (p / "test.cc").write_text(source)
    subprocess.run([
        "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-misleading-indentation",
        "-g", "-DFMO_KEYED_BASE=\".\"", "-I" + td, "-Icomponents/passport_fmo/src",
        "-Itests/vendor/cjson", str(p / "test.cc"),
        "components/passport_fmo/src/fmo_keyed_flash.cc", "components/passport_fmo/src/fmo_wire.cc",
        "tests/vendor/cjson/cJSON.c", "-Wl,--wrap=fwrite", "-Wl,--wrap=fread",
        "-Wl,--wrap=fsync", "-o", str(p / "test"),
    ], cwd=root, check=True)
    subprocess.run([str(p / "test")], cwd=p, check=True)
