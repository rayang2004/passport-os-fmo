"""Run the durable book, working-set eviction and phone page with real files."""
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
int nvs_commit(nvs_handle_t);
void nvs_close(nvs_handle_t);
'''
source = r'''
#include "fmo_book.h"
#include "fmo_book_flash.h"
#include "fmo_stamp.h"
#include "fmo_wire.h"
#include "nvs.h"
#include "cJSON.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <vector>
#include <filesystem>

bool guard_alloc=false;size_t peak_alloc=0;
void *operator new(size_t n){
 if(guard_alloc){peak_alloc=std::max(peak_alloc,n);assert(n<=4096);}
 if(void *p=std::malloc(n))return p;throw std::bad_alloc();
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

using Blob=std::vector<uint8_t>;
std::map<std::string,Blob> committed,pending;
bool fail_nvs_read=false,fail_nvs_write=false,fail_commit=false,ambiguous_commit=false,fail_mount=false;
unsigned mount_count=0;
int nvs_open(const char *ns,int mode,int *h){
 assert(!strcmp(ns,"fmo_os"));*h=mode;
 if(mode==NVS_READWRITE)pending=committed;
 return 0;
}
int nvs_get_blob(int,const char *key,void *out,size_t *n){
 if(fail_nvs_read)return -1;
 auto it=committed.find(key);if(it==committed.end())return ESP_ERR_NVS_NOT_FOUND;
 if(!out){*n=it->second.size();return 0;}
 if(*n<it->second.size())return -1;
 *n=it->second.size();memcpy(out,it->second.data(),*n);return 0;
}
int nvs_set_blob(int,const char *key,const void *p,size_t n){
 if(fail_nvs_write)return -1;
 const auto *b=static_cast<const uint8_t*>(p);pending[key]=Blob(b,b+n);return 0;
}
int nvs_commit(int){
 if(fail_commit){if(ambiguous_commit)committed=pending;return -1;}
 committed=pending;return 0;
}
void nvs_close(int){}
int fmo_storage_acquire(bool){if(fail_mount)return -1;++mount_count;return 0;}
void fmo_storage_release(){assert(mount_count);--mount_count;}

int fail_write_at=0,writes=0;bool fail_sync=false,fail_read=false,fail_open=false;
extern "C" size_t __real_fwrite(const void*,size_t,size_t,FILE*);
extern "C" size_t __wrap_fwrite(const void *p,size_t size,size_t n,FILE *f){
 ++writes;
 if(writes==fail_write_at){
  if(size*n>1)__real_fwrite(p,1,size*n/2,f);
  return 0;
 }
 return __real_fwrite(p,size,n,f);
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd){return fail_sync?-1:__real_fsync(fd);}
extern "C" size_t __real_fread(void*,size_t,size_t,FILE*);
size_t read_bytes=0,open_calls=0;
extern "C" size_t __wrap_fread(void *p,size_t s,size_t n,FILE *f){
 auto read=fail_read?0:__real_fread(p,s,n,f);read_bytes+=s*read;return read;
}
extern "C" FILE *__real_fopen(const char*,const char*);
extern "C" FILE *__wrap_fopen(const char *p,const char *m){++open_calls;return fail_open?nullptr:__real_fopen(p,m);}

namespace fmo {
const char *PeerStamps::find(const char*)const{return nullptr;}
bool PeerStamps::remember(const char*,const char*){return false;}
bool stamp_style_valid(const char *s){return s&&!strcmp(s,"G001");}
StampLoad load_peer_stamps(PeerStamps *out){*out={};return StampLoad::Missing;}
bool save_peer_stamps(const PeerStamps&){return true;}
const char *stamp_builtin_id(unsigned){return "G001";}
unsigned stamp_fallback_index(const char*){return 0;}
}
using esp_err_t=int;struct httpd_req_t {};
using Json=std::unique_ptr<cJSON,decltype(&cJSON_Delete)>;
std::string response;
int send(httpd_req_t*,cJSON *j){char *p=cJSON_PrintUnformatted(j);assert(p);response=p;cJSON_free(p);return 0;}
int fail(httpd_req_t*,const char*){return -1;}
const char *field(const cJSON *j,const char *key){const auto *s=cJSON_GetObjectItemCaseSensitive(j,key);return cJSON_IsString(s)?s->valuestring:nullptr;}
HTTP_CONTACT_STATUS

using namespace fmo;
constexpr uint32_t now=1800000000;
void put32(uint8_t *p,uint32_t n){for(unsigned i=0;i<4;++i)p[i]=n>>(i*8);}
uint32_t get32(const uint8_t *p){return uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;}
unsigned bucket(const char *call){uint32_t h=2166136261u;for(const char *p=contact_bare_call(call);*p;++p){h^=uint8_t(*p);h*=16777619u;}return h%48;}
Contact contact(unsigned uid){
 Contact c;c.uid=uid;c.relay_uid=9;c.first_seen=now;c.last_seen=now+uid;c.receptions=1;c.last_stream=1000+uid;
 snprintf(c.callsign,sizeof(c.callsign),"BG8T%u",uid);assert(contact_valid(c));return c;
}
Blob read_file(const std::string &name){
 FILE *f=fopen(name.c_str(),"rb");assert(f);Blob bytes;uint8_t b[512];size_t n;
 while((n=fread(b,1,sizeof(b),f)))bytes.insert(bytes.end(),b,b+n);
 assert(!ferror(f));fclose(f);return bytes;
}
void write_file(const std::string &name,const Blob &b){
 FILE *f=fopen(name.c_str(),"wb");assert(f);assert(fwrite(b.data(),1,b.size(),f)==b.size());assert(!fclose(f));
}
std::string active_file(unsigned b){
 char p[64];snprintf(p,sizeof(p),"./fmo-book-%02u-%u.bin",b,committed.at("book_idx")[8+b*12]);return p;
}
std::map<std::string,Blob> active_snapshot(){
 std::map<std::string,Blob> result;const auto &index=committed.at("book_idx");
 for(unsigned b=0;b<48;++b)if(get32(index.data()+8+b*12+4)){
  auto name=active_file(b);result[name]=read_file(name);
 }
 return result;
}
void clean(){
 assert(!mount_count);
 for(const auto &e:std::filesystem::directory_iterator("."))if(e.path().filename().string().find("fmo-book-")==0)std::filesystem::remove(e.path());
 committed.clear();pending.clear();
}
void require_total(unsigned expected){
 ContactBook b;assert(load_contact_book(&b)==BookLoad::Ready&&b.flash_backed);
 unsigned total=0;assert(contact_book_page(b,0,nullptr,0,&total)&&total==expected&&mount_count==0);
}
int main(){
 static_assert(sizeof(ContactBook)<2700);
 ContactBook book;assert(load_contact_book(&book)==BookLoad::Missing&&book.flash_backed);
 // A legacy blob survives migration, including interrupted first migration.
 book.flash_backed=false;
 for(unsigned i=1;i<=64;++i)assert(book.heard(i,contact(i).callsign,9,1000+i,now+i));
 // Produce the exact published FMB1 format rather than a new-format fixture.
 Blob legacy(12+64*40,0);memcpy(legacy.data(),"FMB1",4);put32(legacy.data()+4,64);
 for(unsigned i=0;i<64;++i){
  const auto &c=book.contacts[i];auto *p=legacy.data()+12+i*40;
  put32(p,c.uid);put32(p+4,c.relay_uid);put32(p+8,c.first_seen);put32(p+12,c.last_seen);
  put32(p+16,c.receptions);put32(p+20,c.last_stream);memcpy(p+24,c.callsign,strlen(c.callsign));
 }
 put32(legacy.data()+8,crc32(legacy.data()+12,legacy.size()-12));committed["heard_v1"]=legacy;
 assert(load_contact_book(&book)==BookLoad::Ready&&book.flash_backed&&book.count==64);
 fail_commit=true;assert(!save_contact_book(book)&&!committed.count("book_idx")&&committed.at("heard_v1")==legacy);fail_commit=false;
 assert(save_contact_book(book)&&committed.at("heard_v1")==legacy);require_total(64);
 // The working set never grows; all 512 contacts remain available after boot.
 for(unsigned i=65;i<=512;++i)assert(book.heard(i,contact(i).callsign,9,1000+i,now+i));
 assert(book.count==64&&save_contact_book(book));require_total(512);
 assert(load_contact_book(&book)==BookLoad::Ready&&book.count==64&&book.contacts[0].uid==512);
 assert(!book.heard(1,contact(1).callsign,9,1001,now+600)); // cold replay after reboot
 assert(book.heard(1,contact(1).callsign,10,2001,now+601)&&save_contact_book(book));
 Contact cold;bool found=false;assert(flash_book_find(1,contact(1).callsign,&cold,&found)&&found);
 assert(cold.receptions==2&&cold.first_seen==now+1&&cold.relay_uid==10&&cold.last_stream==2001);require_total(512);
 std::map<unsigned,Contact> exported;
 for(unsigned page=0;page<64;++page){
  assert(contact_status(nullptr,page)==0);Json json(cJSON_Parse(response.c_str()),cJSON_Delete);
  assert(cJSON_IsTrue(cJSON_GetObjectItem(json.get(),"contacts_available")));
  assert(cJSON_GetObjectItem(json.get(),"total")->valueint==512);
  assert(cJSON_GetObjectItem(json.get(),"contacts_capacity")->valueint==int(kContactStorageCapacity));
  auto *rows=cJSON_GetObjectItem(json.get(),"contacts");assert(cJSON_GetArraySize(rows)==8);
  for(unsigned i=0;i<8;++i){
   auto *row=cJSON_GetArrayItem(rows,i);unsigned uid=cJSON_GetObjectItem(row,"uid")->valueint;
   assert(!exported.count(uid));exported[uid]={};
   assert(!cJSON_GetObjectItem(row,"last_stream"));
  }
 }
 assert(exported.size()==512);
 Contact last;unsigned total=0;assert(contact_book_page(book,511,&last,1,&total)&&total==512&&last.uid==2);
 Contact tail[4];assert(contact_book_page(book,508,tail,4,&total)&&total==512);
 for(unsigned i=0;i<4;++i)assert(tail[i].uid==5-i);
 assert(contact_status(nullptr,UINT32_MAX)==0&&response.find("\"contacts_available\":false")!=std::string::npos);
 // Stale cache saves cannot move the durable replay cursor/count backwards.
 ContactBook stale;stale.flash_backed=true;stale.count=1;stale.contacts[0]=contact(1);
 stale.contacts[0].last_stream=1001;assert(save_contact_book(stale));
 assert(flash_book_find(1,contact(1).callsign,&cold,&found)&&cold.last_stream==2001&&cold.receptions==2);
 // Imported call-only records acquire real UID only when actually heard.
 ContactBook guest;guest.flash_backed=true;guest.count=1;auto &g=guest.contacts[0];
 strcpy(g.callsign,"BG0GUEST");g.first_seen=now;g.last_seen=now+700;g.receptions=7;
 assert(save_contact_book(guest));require_total(513);
 assert(load_contact_book(&book)==BookLoad::Ready);
 assert(book.heard(60000,"P-BG0GUEST",9,3000,now+701)&&save_contact_book(book));require_total(513);
 assert(flash_book_find(60000,"P-BG0GUEST",&cold,&found)&&found&&cold.uid==60000&&cold.receptions==8&&cold.first_seen==now);
 // Every failure leaves the selected files and selector intact.
 assert(load_contact_book(&book)==BookLoad::Ready);
 for(unsigned i=0;i<book.count;++i){book.contacts[i].last_seen+=1000;book.contacts[i].last_stream+=1000;++book.contacts[i].receptions;}
 auto index_before=committed.at("book_idx");auto selected_before=active_snapshot();
 for(int at:{1,2,5,17,30}){
  writes=0;fail_write_at=at;assert(!save_contact_book(book));fail_write_at=0;
  assert(committed.at("book_idx")==index_before&&active_snapshot()==selected_before);require_total(513);
 }
 fail_sync=true;assert(!save_contact_book(book));fail_sync=false;
 fail_nvs_write=true;assert(!save_contact_book(book));fail_nvs_write=false;
 fail_commit=true;assert(!save_contact_book(book));fail_commit=false;
 assert(committed.at("book_idx")==index_before&&active_snapshot()==selected_before);
 fail_mount=true;assert(!save_contact_book(book)&&load_contact_book(&guest)==BookLoad::Unavailable);fail_mount=false;
 fail_open=true;assert(!save_contact_book(book));fail_open=false;
 fail_read=true;assert(!save_contact_book(book));fail_read=false;
 fail_nvs_read=true;assert(!save_contact_book(book));fail_nvs_read=false;
 assert(committed.at("book_idx")==index_before&&active_snapshot()==selected_before);
 // Commit may become durable even when the driver reports an error.
 fail_commit=ambiguous_commit=true;assert(!save_contact_book(book));fail_commit=ambiguous_commit=false;
 require_total(513);assert(save_contact_book(book));
 // A corrupt selector must not fall back to the legacy 64 records.
 auto index_good=committed.at("book_idx");
 for(size_t i=0;i<index_good.size();++i){
  committed["book_idx"]=index_good;committed["book_idx"][i]^=0x80;
  ContactBook untouched;untouched.count=17;
  assert(load_contact_book(&untouched)==BookLoad::Unavailable&&untouched.count==17);
  assert(!save_contact_book(book));
 }
 committed["book_idx"]=index_good;
 auto active=active_snapshot();auto name=active.begin()->first;auto bytes=active.begin()->second;
 for(size_t offset:{size_t(0),size_t(8),bytes.size()-1}){
  auto broken=bytes;broken[offset]^=0x80;write_file(name,broken);
  Contact untouched;untouched.uid=999;total=999;
  assert(!flash_book_page(0,&untouched,1,&total,true)&&untouched.uid==999&&total==999);
  assert(load_contact_book(&guest)==BookLoad::Unavailable);
  write_file(name,bytes);
 }
 for(size_t n:{size_t(1),size_t(8),bytes.size()-1}){
  write_file(name,Blob(bytes.begin(),bytes.begin()+n));assert(load_contact_book(&guest)==BookLoad::Unavailable);write_file(name,bytes);
 }
 // Importing new rows into a full working set still retains the entire legacy
 // source in the same first commit; repeat imports deduplicate cold contacts.
 clean();committed["heard_v1"]=legacy;
 Json imported(cJSON_Parse(R"({"v":1,"contacts":[{"uid":70000,"relay_uid":9,"callsign":"BG8T70000","first_seen":1800000000,"last_seen":1800000001,"receptions":2}]})"),cJSON_Delete);
 assert(restore_contacts(nullptr,imported.get())==0&&committed.at("heard_v1")==legacy);require_total(65);
 auto *rows=cJSON_GetObjectItem(imported.get(),"contacts");auto *row=cJSON_GetArrayItem(rows,0);
 for(unsigned i=0;i<130;++i){
  char call[13];snprintf(call,sizeof(call),"BG8T%u",70000+i);
  cJSON_ReplaceItemInObject(row,"callsign",cJSON_CreateString(call));
  cJSON_ReplaceItemInObject(row,"uid",cJSON_CreateNumber(70000+i));
  assert(restore_contacts(nullptr,imported.get())==0);
 }
 require_total(194);
 cJSON_ReplaceItemInObject(row,"callsign",cJSON_CreateString("BG8T70000"));
 cJSON_ReplaceItemInObject(row,"uid",cJSON_CreateNumber(70000));
 assert(restore_contacts(nullptr,imported.get())==0&&response.find("\"added\":0")!=std::string::npos);
 require_total(194);
 index_before=committed.at("book_idx");
 auto *invalid=cJSON_Duplicate(row,1);cJSON_ReplaceItemInObject(invalid,"last_seen",cJSON_CreateNumber(0));cJSON_AddItemToArray(rows,invalid);
 assert(restore_contacts(nullptr,imported.get())==-1&&committed.at("book_idx")==index_before);
 // All 1000 records may collide in one bucket; the global limit still replaces
 // the oldest record instead of imposing a smaller hash-dependent capacity.
 clean();ContactBook batch;batch.flash_backed=true;unsigned added=0,uid=1;
 while(added<kContactsPerBucket){
  auto c=contact(uid++);if(bucket(c.callsign)!=0)continue;
  batch.contacts[batch.count++]=c;++added;
  if(batch.count==64||added==kContactsPerBucket){assert(save_contact_book(batch));batch.count=0;}
 }
 require_total(kContactsPerBucket);
 while(bucket(contact(uid).callsign)!=0)++uid;
 batch.contacts[0]=contact(uid);batch.count=1;index_before=committed.at("book_idx");selected_before=active_snapshot();
 fail_commit=true;
 assert(!save_contact_book(batch)&&committed.at("book_idx")==index_before&&active_snapshot()==selected_before);
 fail_commit=false;
 assert(save_contact_book(batch));
 require_total(kContactsPerBucket);
 assert(load_contact_book(&book)==BookLoad::Ready);
 assert(!book.heard(uid,contact(uid).callsign,9,1000+uid,now+uid));
 assert(book.heard(uid,contact(uid).callsign,9,2000+uid,now+uid+1));
 assert(save_contact_book(book));
 assert(contact_book_page(book,0,&last,1,&total)&&last.uid==uid&&last.receptions==2);
 unsigned oldest_uid=1;while(bucket(contact(oldest_uid).callsign)!=0)++oldest_uid;
 assert(flash_book_find(oldest_uid,contact(oldest_uid).callsign,&cold,&found)&&!found);
 // A cache may collect several pending new entries while durable history is
 // already full. Every successful flush retains exactly the newest 1000.
 clean();batch={};batch.flash_backed=true;added=0;uid=1;
 while(added<kContactsPerBucket-2){
  auto c=contact(uid++);if(bucket(c.callsign)!=0)continue;
  batch.contacts[batch.count++]=c;++added;
  if(batch.count==64||added==kContactsPerBucket-2){assert(save_contact_book(batch));batch.count=0;}
 }
 assert(load_contact_book(&book)==BookLoad::Ready);
 for(unsigned i=0;i<3;++i){
  while(bucket(contact(uid).callsign)!=0)++uid;
  const auto c=contact(uid++);
  const bool accepted=book.heard(c.uid,c.callsign,c.relay_uid,c.last_stream,c.last_seen);
  assert(accepted);
 }
 assert(save_contact_book(book));require_total(kContactsPerBucket);
 // Upgrade an existing 13056-entry archive: trim it on load, preserving the
 // newest 1000, with no allocation larger than 4 KiB.
 clean();std::vector<Contact> buckets[48];uid=1;unsigned seeded=0;
 while(seeded<48*272){
  auto c=contact(uid++);auto &v=buckets[bucket(c.callsign)];
  if(v.size()<272){v.push_back(c);++seeded;}
 }
 Blob idx(12+48*12,0);memcpy(idx.data(),"FBD1",4);size_t durable_bytes=0;
 for(unsigned b=0;b<48;++b){
  auto &v=buckets[b];std::sort(v.begin(),v.end(),[](const Contact &a,const Contact &c){return a.last_seen>c.last_seen;});
  Blob payload(8+272*40,0);memcpy(payload.data(),"FBB1",4);put32(payload.data()+4,272);
  for(unsigned i=0;i<272;++i){
   const auto &c=v[i];auto *p=payload.data()+8+i*40;
   put32(p,c.uid);put32(p+4,c.relay_uid);put32(p+8,c.first_seen);put32(p+12,c.last_seen);
   put32(p+16,c.receptions);put32(p+20,c.last_stream);memcpy(p+24,c.callsign,strlen(c.callsign));
  }
  auto *e=idx.data()+8+b*12;put32(e+4,272);put32(e+8,crc32(payload.data(),payload.size()));
  char p[64];snprintf(p,sizeof(p),"./fmo-book-%02u-0.bin",b);write_file(p,payload);durable_bytes+=payload.size();
 }
 put32(idx.data()+idx.size()-4,crc32(idx.data(),idx.size()-4));committed["book_idx"]=idx;
 guard_alloc=true;
 assert(load_contact_book(&book)==BookLoad::Ready&&book.count==64);
 std::vector<Contact> expected;
 guard_alloc=false;
 for(auto &v:buckets)expected.insert(expected.end(),v.begin(),v.end());
 std::sort(expected.begin(),expected.end(),[](const Contact &a,const Contact &b){return a.last_seen>b.last_seen;});
 expected.resize(1000);guard_alloc=true;
 total=0;assert(flash_book_page(kContactStorageCapacity-1,&last,1,&total,true));
 assert(total==1000&&last.uid==expected.back().uid);
 struct Visit {const std::vector<Contact> *expected;unsigned seen=0;} visit{&expected};
 assert(flash_book_visit(&visit,[](void *p,const Contact &c){
  auto &v=*static_cast<Visit *>(p);
  auto it=std::find_if(v.expected->begin(),v.expected->end(),[&](const Contact &e){return e.uid==c.uid;});
  assert(it!=v.expected->end()&&c.last_seen==it->last_seen&&!strcmp(c.callsign,it->callsign));
  ++v.seen;return true;
 },&total)==BookLoad::Ready&&total==kContactStorageCapacity&&visit.seen==total);
 total=99;assert(flash_book_visit(nullptr,[](void *,const Contact &){return false;},&total)==BookLoad::Unavailable&&total==99);
 guard_alloc=false;
 assert(peak_alloc<=4096&&durable_bytes==522624&&mount_count==0);
 read_bytes=0;open_calls=0;auto selector_before=committed.at("book_idx");
 unsigned seen_rows=0;uint32_t generation=0;
 for(unsigned page=0;page<125;++page){
  assert(contact_status(nullptr,page)==0);Json j(cJSON_Parse(response.c_str()),cJSON_Delete);
  assert(cJSON_IsTrue(cJSON_GetObjectItem(j.get(),"contacts_available")));
  auto token=static_cast<uint32_t>(cJSON_GetObjectItem(j.get(),"contacts_generation")->valuedouble);
  if(!page)generation=token;else assert(token==generation);
  seen_rows+=cJSON_GetArraySize(cJSON_GetObjectItem(j.get(),"contacts"));
 }
 assert(seen_rows==1000&&committed.at("book_idx")==selector_before);
 printf("FMO HTTP 125 pages / 1000 contacts: fread=%zu B fopen=%zu (no selector writes)\n",read_bytes,open_calls);
 assert(read_bytes<400000&&open_calls<400);
 batch={};batch.flash_backed=true;batch.contacts[batch.count++]=contact(uid+100000);
 assert(save_contact_book(batch));
 uint32_t changed=0;assert(flash_book_page(0,&last,1,&total,false,&changed));
 assert(total==1000&&changed!=generation);
 printf("FMO durable heard book: newest 1000 records, 1001st replaces oldest, 1000 colliding keys, legacy 13056 trimmed, allocation peak %zu; cold replay/paging/atomic faults PASS\n",peak_alloc);
}
'''

http = (root / "components/passport_fmo/src/fmo_http.cc").read_text()
start = http.index("esp_err_t contact_status(")
end = http.index("#ifdef ESP_PLATFORM\nconst char *cloud_request(", start)
source = source.replace("HTTP_CONTACT_STATUS", http[start:end])
with tempfile.TemporaryDirectory(prefix="fmo-book-flash-") as d:
    p = Path(d)
    (p / "nvs.h").write_text(header)
    (p / "test.cc").write_text(source)
    # Change only the sandbox filesystem root; compile the whole production TU.
    (p / "flash.cc").write_text(
        (root / "components/passport_fmo/src/fmo_book_flash.cc").read_text().replace("/storage/", "./")
    )
    subprocess.run(
        ["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
         "-Wno-misleading-indentation", "-fsanitize=address,undefined", "-g",
         "-DFMO_BOOK_FLASH", "-Imain", "-Icomponents/passport_fmo/src",
         "-Itests/vendor/cjson", "-I" + d, str(p / "test.cc"), str(p / "flash.cc"),
         "components/passport_fmo/src/fmo_book.cc", "components/passport_fmo/src/fmo_wire.cc",
         "tests/vendor/cjson/cJSON.c", "-Wl,--wrap=fwrite,--wrap=fsync,--wrap=fread,--wrap=fopen",
         "-o", str(p / "test")],
        cwd=root, check=True,
    )
    subprocess.run([str(p / "test")], cwd=p, check=True)

html = (root / "components/passport_fmo/fmo_setup.html").read_text()
ui = html[html.index("let fmoContacts=[];"):html.index("function showAprs(")]
ui += html[html.index("$('fmoReadBook').onclick="):html.index("async function fmoLocal(")]
ui_test = r'''
const assert=require('node:assert/strict');
const elements=new Map(),messages=[];
function $(id){if(!elements.has(id))elements.set(id,{files:[],value:'',replaceChildren(){}});return elements.get(id)}
async function fmoOperation(fn){return fn()}
function say(id,text,error){messages.push({id,text,error})}
function renderFmoBook(){}
let apiImpl;
async function api(...args){return apiImpl(...args)}
UI
const row=i=>({uid:i,relay_uid:9,callsign:'BG9T'+i,first_seen:1800000000,last_seen:1800000000+i,receptions:1,stamp_style:'G001'});
function file(contacts){return {size:JSON.stringify(contacts).length,text:async()=>JSON.stringify({v:1,contacts})}}
(async()=>{
 for(const n of [0,64,129,1000]){
  const all=Array.from({length:n},(_,i)=>row(i+1));let reads=0;
  apiImpl=async url=>{const p=Number(url.split('=')[1]);++reads;return {contacts_available:true,contacts_generation:1,contacts_capacity:1000,total:n,contacts:all.slice(p*8,p*8+8)}};
  await $('fmoReadBook').onclick();
  assert.equal(fmoContacts.length,n);assert.equal(reads,Math.max(1,Math.ceil(n/8)));
  assert.equal($('fmoBookCount').textContent,`${n}/1000位友台`);
 }
 let reads=0;
 apiImpl=async()=>({contacts_available:true,contacts_generation:1,contacts_capacity:1000,total:++reads===1?129:128,contacts:Array.from({length:8},(_,i)=>row(i+1))});
 await assert.rejects($('fmoReadBook').onclick(),/发生变化/);
 reads=0;
 apiImpl=async()=>({contacts_available:true,contacts_generation:++reads,contacts_capacity:1000,total:1000,contacts:Array.from({length:8},(_,i)=>row(i+reads*8))});
 await assert.rejects($('fmoReadBook').onclick(),/发生变化/);
 apiImpl=async()=>({contacts_available:true,contacts_capacity:1000,total:129,contacts:[row(1)]});
 await assert.rejects($('fmoReadBook').onclick(),/响应无效/);
 apiImpl=async()=>({contacts_available:true,contacts_capacity:1001,total:0,contacts:[]});
 await assert.rejects($('fmoReadBook').onclick(),/响应无效/);
 const all=Array.from({length:129},(_,i)=>row(i+1)),seen=new Set();let posts=0;
 $('fmoRestoreBookFile').files=[file(all)];
 apiImpl=async(url,body)=>{
  assert.equal(url,'/api/fmo');assert.equal(body.action,'restore_contacts');assert(body.contacts.length<=8);
  ++posts;let added=0;
  for(const c of body.contacts){if(!seen.has(c.uid)){seen.add(c.uid);++added}}
  return {added,skipped:body.contacts.length-added,styles_added:0,styles_skipped:0,styles_saved:true};
 };
 await $('fmoRestoreBook').onclick();assert.equal(posts,17);assert.equal(seen.size,129);
 $('fmoRestoreBookFile').files=[file(all)];
 await $('fmoRestoreBook').onclick();assert.equal(seen.size,129);
 // Validate the entire file before the first request, even for a bad last row.
 $('fmoRestoreBookFile').files=[file([...all,{...row(999),last_seen:0}])];
 posts=0;await assert.rejects($('fmoRestoreBook').onclick(),/未开始导入/);assert.equal(posts,0);
 $('fmoRestoreBookFile').files=[file(all)];
 apiImpl=async(url,body)=>{
  if(++posts===3)throw Error('网络断开');
  return {added:body.contacts.length,skipped:0,styles_added:0,styles_skipped:0,styles_saved:true};
 };
 await assert.rejects($('fmoRestoreBook').onclick(),/已确认处理 16\/129 条.*重新导入/);
 assert.equal($('fmoRestoreBookFile').files.length,1);
 for(const invalid of [{...row(1),relay_uid:0},{...row(1),receptions:4294967296},{...row(1),stamp_style:'G000'}])assert.equal(validFmoContact(invalid),false);
 console.log('FMO phone book: all 1000 rows paged, 129-row import in bounded batches, whole-file validation and interrupted/repeated import reporting PASS');
})().catch(e=>{console.error(e);process.exitCode=1});
'''
subprocess.run(["node", "-e", ui_test.replace("UI\n", ui + "\n")], check=True)
