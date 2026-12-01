#include "fmo_cloud.h"
#include "fmo_aprs.h"
#include "fmo_wire.h"
#include "nvs.h"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>
#include <cstdlib>
#include <climits>
namespace fmo {
namespace {
std::mutex mutex;
uint32_t get32(const uint8_t *p){return uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;}
void put32(uint8_t *p,uint32_t v){for(unsigned i=0;i<4;++i)p[i]=v>>(8*i);}
bool decimal(const std::string &s,uint32_t *out){
    if(s.empty())return false;
    uint64_t v=0;for(char c:s){if(c<'0'||c>'9')return false;v=v*10+c-'0';if(v>UINT32_MAX)return false;}
    *out=v;return true;
}
bool qvalid(const CloudQso &q){return cloud_call_valid(q.callsign)&&q.first>=1700000000u&&q.last>=q.first&&q.count;}
bool valid(const CloudArchive &a){
    if(a.count>a.capacity||a.styles.count>PeerStamps::capacity)return false;
    for(unsigned i=0;i<a.count;++i){if(!qvalid(a.qso[i]))return false;for(unsigned j=0;j<i;++j)if(!std::strcmp(a.qso[i].callsign,a.qso[j].callsign))return false;}
    for(unsigned i=0;i<a.styles.count;++i){const auto &s=a.styles.entries[i];if(!cloud_call_valid(s.callsign)||!stamp_style_valid(s.style_id))return false;for(unsigned j=0;j<i;++j)if(!std::strcmp(s.callsign,a.styles.entries[j].callsign))return false;}
    return true;
}
}
bool cloud_call_valid(const char *call){
    if(!call)return false;
    const size_t n=strnlen(call,13);if(n<2||n>12)return false;
    for(size_t i=0;i<n;++i)if(!((call[i]>='A'&&call[i]<='Z')||(call[i]>='0'&&call[i]<='9')||call[i]=='/'||call[i]=='-'))return false;
    return true;
}
bool parse_cloud_restore(const char *text,size_t size,CloudArchive *out,std::string *error){
    auto fail=[&](const char *s){if(error)*error=s;return false;};
    if(!text||!out||size>16384||std::memchr(text,0,size))return fail("云端备份长度或编码无效");
    CloudArchive parsed;uint32_t nq=0,ns=0;bool header=false;
    size_t at=0;
    while(at<size){
        const size_t start=at;while(at<size&&text[at]!='\n')++at;
        std::string line(text+start,at-start);if(at<size)++at;
        if(!line.empty()&&line.back()=='\r')line.pop_back();
        if(line.empty())continue;
        if(line.size()>96)return fail("云端备份行过长");
        std::vector<std::string> t;size_t p=0;
        while(p<line.size()){while(p<line.size()&&(line[p]==' '||line[p]=='\t'))++p;size_t b=p;while(p<line.size()&&line[p]!=' '&&line[p]!='\t')++p;if(p>b)t.emplace_back(line.substr(b,p-b));}
        if(t.empty())continue;
        if(!header){
            if(t.size()!=3||t[0]!="BK"||!decimal(t[1],&nq)||!decimal(t[2],&ns)||nq>CloudArchive::capacity||ns>PeerStamps::capacity)return fail("云端备份头无效或超出容量");
            header=true;continue;
        }
        if(t[0]=="Q"){
            if(t.size()!=5||!cloud_call_valid(bare_callsign(t[1].c_str()))||parsed.count>=nq)return fail("云端抄收记录无效");
            auto &q=parsed.qso[parsed.count++];std::strcpy(q.callsign,bare_callsign(t[1].c_str()));
            if(!decimal(t[2],&q.first)||!decimal(t[3],&q.last)||!decimal(t[4],&q.count)||!qvalid(q))return fail("云端抄收时间或次数无效");
        }else if(t[0]=="S"){
            uint32_t rev=0;
            if(t.size()!=4||!cloud_call_valid(bare_callsign(t[1].c_str()))||!stamp_style_valid(t[2].c_str())||!decimal(t[3],&rev)||parsed.styles.count>=ns)return fail("云端印章记录无效");
            auto &s=parsed.styles.entries[parsed.styles.count++];std::strcpy(s.callsign,bare_callsign(t[1].c_str()));std::strcpy(s.style_id,t[2].c_str());
        }else return fail("云端备份包含未知记录");
    }
    if(!header||parsed.count!=nq||parsed.styles.count!=ns||!valid(parsed))return fail("云端备份不完整或包含重复记录");
    *out=parsed;return true;
}
bool merge_cloud_archive(const CloudArchive &incoming,CloudArchive *out,unsigned *skipped){
    if(!out||!valid(incoming)||!valid(*out))return false;
    unsigned skip=0;
    for(unsigned i=0;i<incoming.count;++i){
        const auto &q=incoming.qso[i];unsigned j=0;while(j<out->count&&std::strcmp(q.callsign,out->qso[j].callsign))++j;
        if(j<out->count){auto &v=out->qso[j];v.first=std::min(v.first,q.first);v.last=std::max(v.last,q.last);v.count=std::max(v.count,q.count);}
        else if(out->count<out->capacity)out->qso[out->count++]=q;else ++skip;
    }
    for(unsigned i=0;i<incoming.styles.count;++i){
        const auto &s=incoming.styles.entries[i];bool found=false;
        for(unsigned j=0;j<out->styles.count;++j)if(!std::strcmp(s.callsign,out->styles.entries[j].callsign)){found=true;break;}
        if(found)continue;
        if(out->styles.count<PeerStamps::capacity)out->styles.entries[out->styles.count++]=s;else ++skip;
    }
    if(skipped)*skipped=skip;
    return true;
}
void merge_cloud_book(const CloudArchive &a,ContactBook *book){
    if(!book||book->count>book->capacity)return;
    for(unsigned i=0;i<a.count&&i<a.capacity;++i){
        const auto &q=a.qso[i];unsigned j=0;
        while(j<book->count&&std::strcmp(bare_callsign(book->contacts[j].callsign),q.callsign))++j;
        if(j==book->count){if(j==book->capacity)continue;book->contacts[book->count++]={};std::strcpy(book->contacts[j].callsign,q.callsign);}
        auto &c=book->contacts[j];c.first_seen=c.first_seen?std::min(c.first_seen,q.first):q.first;c.last_seen=std::max(c.last_seen,q.last);c.receptions=std::max(c.receptions,q.count);
    }
}
void merge_cloud_styles(const CloudArchive &a,PeerStamps *s){
    if(!s||s->count>PeerStamps::capacity)return;
    for(unsigned i=0;i<a.styles.count&&i<PeerStamps::capacity;++i){const auto &e=a.styles.entries[i];if(!s->find(e.callsign))s->remember(e.callsign,e.style_id);}
}
CloudLoad load_cloud_archive(CloudArchive *out){
    if(!out)return CloudLoad::Unavailable;
    std::lock_guard<std::mutex> lock(mutex);nvs_handle_t h;
    auto e=nvs_open("fmo_os",NVS_READONLY,&h);if(e==ESP_ERR_NVS_NOT_FOUND){*out={};return CloudLoad::Missing;}if(e!=ESP_OK)return CloudLoad::Unavailable;
    size_t n=0;e=nvs_get_blob(h,"cloud_v1",nullptr,&n);
    if(e==ESP_ERR_NVS_NOT_FOUND){nvs_close(h);*out={};return CloudLoad::Missing;}
    if(e!=ESP_OK||n<16||n>16+64*25+64*21){nvs_close(h);return CloudLoad::Unavailable;}
    std::vector<uint8_t> b(n);size_t got=n;e=nvs_get_blob(h,"cloud_v1",b.data(),&got);nvs_close(h);
    if(e!=ESP_OK||got!=n||std::memcmp(b.data(),"FCL1",4)||get32(b.data()+12)!=crc32(b.data()+16,n-16))return CloudLoad::Unavailable;
    CloudArchive a;a.count=get32(b.data()+4);a.styles.count=get32(b.data()+8);
    if(a.count>64||a.styles.count>64||n!=16+a.count*25+a.styles.count*21)return CloudLoad::Unavailable;
    size_t p=16;
    for(unsigned i=0;i<a.count;++i,p+=25){auto &q=a.qso[i];std::memcpy(q.callsign,b.data()+p,13);if(q.callsign[12])return CloudLoad::Unavailable;q.first=get32(b.data()+p+13);q.last=get32(b.data()+p+17);q.count=get32(b.data()+p+21);}
    for(unsigned i=0;i<a.styles.count;++i,p+=21){auto &s=a.styles.entries[i];std::memcpy(s.callsign,b.data()+p,13);std::memcpy(s.style_id,b.data()+p+13,8);if(s.callsign[12]||s.style_id[7])return CloudLoad::Unavailable;}
    if(!valid(a))return CloudLoad::Unavailable;
    *out=a;return CloudLoad::Ready;
}
bool save_cloud_archive(const CloudArchive &a){
    if(!valid(a))return false;
    std::vector<uint8_t> b(16+a.count*25+a.styles.count*21);std::memcpy(b.data(),"FCL1",4);put32(b.data()+4,a.count);put32(b.data()+8,a.styles.count);
    size_t p=16;
    for(unsigned i=0;i<a.count;++i,p+=25){const auto &q=a.qso[i];std::memcpy(b.data()+p,q.callsign,13);put32(b.data()+p+13,q.first);put32(b.data()+p+17,q.last);put32(b.data()+p+21,q.count);}
    for(unsigned i=0;i<a.styles.count;++i,p+=21){const auto &s=a.styles.entries[i];std::memcpy(b.data()+p,s.callsign,13);std::memcpy(b.data()+p+13,s.style_id,8);}
    put32(b.data()+12,crc32(b.data()+16,b.size()-16));
    std::lock_guard<std::mutex> lock(mutex);nvs_handle_t h;if(nvs_open("fmo_os",NVS_READWRITE,&h)!=ESP_OK)return false;
    auto e=nvs_set_blob(h,"cloud_v1",b.data(),b.size());if(e==ESP_OK)e=nvs_commit(h);nvs_close(h);return e==ESP_OK;
}
}
