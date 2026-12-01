"""Validate real cloud parsing, identity-free merge and atomic snapshot codec."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[3]
def function(path,signature):
    text=(root/path).read_text()
    start=text.index(signature);p=text.index('{',start);depth=1;p+=1
    while depth:
        depth+=(text[p]=='{')-(text[p]=='}');p+=1
    return text[start:p]
header='''#pragma once
#include <cstddef>
using nvs_handle_t=int;
constexpr int ESP_OK=0,ESP_ERR_NVS_NOT_FOUND=1,NVS_READONLY=0,NVS_READWRITE=1;
int nvs_open(const char*,int,nvs_handle_t*);
int nvs_get_blob(nvs_handle_t,const char*,void*,size_t*);
int nvs_set_blob(nvs_handle_t,const char*,const void*,size_t);
int nvs_commit(nvs_handle_t);void nvs_close(nvs_handle_t);
'''
production='\nnamespace fmo {\n'+function('components/passport_fmo/src/fmo_stamp.cc','bool stamp_style_valid(')+'\n'+function('components/passport_fmo/src/fmo_aprs.cc','const char *bare_callsign(')+'\n}\n'
source=r'''
#include "fmo_cloud.h"
#include "fmo_wire.h"
#include "nvs.h"
#include <cassert>
#include <cstring>
#include <map>
#include <vector>
#include <string>
namespace fmo {
const char *PeerStamps::find(const char *call)const{for(unsigned i=0;i<count;++i)if(!strcmp(call,entries[i].callsign))return entries[i].style_id;return nullptr;}
bool PeerStamps::remember(const char *call,const char *id){if(count>=capacity)return false;strcpy(entries[count].callsign,call);strcpy(entries[count++].style_id,id);return true;}
}
std::map<std::string,std::vector<uint8_t>> data,pending;bool write_fail=false,commit_fail=false;
int nvs_open(const char*,int,int *h){*h=1;return 0;}
int nvs_get_blob(int,const char *k,void *out,size_t *n){auto i=data.find(k);if(i==data.end())return 1;if(!out){*n=i->second.size();return 0;}if(*n<i->second.size())return -1;*n=i->second.size();memcpy(out,i->second.data(),*n);return 0;}
int nvs_set_blob(int,const char *k,const void *p,size_t n){if(write_fail)return -1;const auto *b=static_cast<const uint8_t*>(p);pending[k]={b,b+n};return 0;}
int nvs_commit(int){if(commit_fail){pending.clear();return -1;}for(const auto &v:pending)data[v.first]=v.second;pending.clear();return 0;}
void nvs_close(int){}
PRODUCTION
int main(){
 using namespace fmo;CloudArchive a;std::string error;
 const std::string text="BK 1 1\r\nQ BG0TEST 1800000000 1800000010 5\r\nS BG0TEST C001 123\n";
 assert(parse_cloud_restore(text.data(),text.size(),&a,&error)&&a.count==1&&a.styles.count==1);
 for(const std::string bad:{"BK 2 0\nQ BG0TEST 1800000000 1800000001 1\n","BK 1 0\nQ bad<script> 1800000000 1800000001 1\n","BK 1 0\nQ BG0TEST 1800000000 1799999999 1\n","BK 1 0\nQ BG0TEST 1800000000 1800000001 4294967296\n","BK 0 1\nS BG0TEST C001 1 junk\n","BK 2 0\nQ BG0TEST 1800000000 1800000001 1\nQ BG0TEST 1800000000 1800000001 1\n","BK 0 0\nX hidden\n","BK 65 0\n"}){
  auto previous=a;assert(!parse_cloud_restore(bad.data(),bad.size(),&a,&error));assert(!memcmp(&a,&previous,sizeof(a)));
 }
 CloudArchive saved;assert(load_cloud_archive(&saved)==CloudLoad::Missing);assert(save_cloud_archive(a));assert(load_cloud_archive(&saved)==CloudLoad::Ready&&saved.count==1&&!strcmp(saved.styles.entries[0].style_id,"C001"));
 const auto bytes=data["cloud_v1"];saved.qso[0].count=9;
 write_fail=true;assert(!save_cloud_archive(saved));write_fail=false;assert(data["cloud_v1"]==bytes);
 commit_fail=true;assert(!save_cloud_archive(saved));commit_fail=false;assert(data["cloud_v1"]==bytes);
 data["cloud_v1"][20]^=1;assert(load_cloud_archive(&saved)==CloudLoad::Unavailable);data["cloud_v1"]=bytes;
 unsigned skipped=0;assert(merge_cloud_archive(a,&a,&skipped)&&skipped==0&&a.count==1&&a.qso[0].count==5);
 auto newer=a;newer.qso[0].count=7;newer.qso[0].last+=10;assert(merge_cloud_archive(newer,&a,&skipped));assert(a.qso[0].count==7);
 ContactBook book;merge_cloud_book(a,&book);assert(book.count==1&&book.contacts[0].uid==0&&book.contacts[0].relay_uid==0&&book.contacts[0].receptions==7);
 assert(save_contact_book(book));assert(book.heard(42,"P-BG0TEST",99,3,1800000030));assert(book.count==1&&book.contacts[0].uid==42&&book.contacts[0].receptions==8);
 merge_cloud_book(a,&book);assert(book.contacts[0].receptions==8&&book.contacts[0].uid==42);
 PeerStamps styles;strcpy(styles.entries[0].callsign,"BG0TEST");strcpy(styles.entries[0].style_id,"G001");styles.count=1;merge_cloud_styles(a,&styles);assert(styles.count==1&&!strcmp(styles.entries[0].style_id,"G001"));
 puts("FMO cloud restore/merge/snapshot fault regression OK");
}
'''
with tempfile.TemporaryDirectory(prefix='fmo-cloud-') as d:
    p=Path(d);(p/'nvs.h').write_text(header);(p/'test.cc').write_text(source.replace('PRODUCTION',production))
    subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-Wno-misleading-indentation','-fsanitize=address,undefined','-g','-I'+d,'-Imain','-Icomponents/passport_fmo/src',str(p/'test.cc'),'components/passport_fmo/src/fmo_cloud.cc','components/passport_fmo/src/fmo_book.cc','components/passport_fmo/src/fmo_wire.cc','-Itests/vendor/cjson','tests/vendor/cjson/cJSON.c','-o',str(p/'test')],cwd=root,check=True)
    subprocess.run([str(p/'test')],cwd=root,check=True)
