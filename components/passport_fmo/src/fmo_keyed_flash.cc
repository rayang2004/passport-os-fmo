#include "fmo_keyed_flash.h"
#include "fmo_wire.h"
#include "nvs.h"
#ifdef ESP_PLATFORM
#include "fmo_host_bridge.h"
#else
int fmo_storage_acquire(bool);
void fmo_storage_release();
#endif
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <unistd.h>
#ifndef FMO_KEYED_BASE
#define FMO_KEYED_BASE "/storage"
#endif
namespace fmo {
namespace {
constexpr unsigned kHeader=8,kIndexSize=12+kKeyedBuckets*12;
std::mutex keyed_mutex;
uint32_t get32(const uint8_t *p){return uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;}
void put32(uint8_t *p,uint32_t v){for(unsigned i=0;i<4;++i)p[i]=v>>(8*i);}
void crc_add(uint32_t &crc,const uint8_t *p,size_t n){
    while(n--){crc^=*p++;for(unsigned i=0;i<8;++i)crc=(crc>>1)^(0xedb88320u&(0u-(crc&1)));}
}
bool name_valid(const char *name){
    if(!name)return false;
    const auto n=strnlen(name,13);if(!n||n>12)return false;
    for(unsigned i=0;i<n;++i)if(!((name[i]>='a'&&name[i]<='z')||name[i]=='_'||(name[i]>='0'&&name[i]<='9')))return false;
    return true;
}
bool spec_valid(const KeyedSpec &s){
    return name_valid(s.name)&&s.valid&&s.merge&&s.width>=13&&s.width<=40&&
        s.bucket_capacity&&s.bucket_capacity<=1000;
}
bool pair_valid(const KeyedPair &p){
    return name_valid(p.name)&&spec_valid(p.first)&&spec_valid(p.second)&&
        std::strcmp(p.name,p.first.name)&&std::strcmp(p.name,p.second.name)&&
        std::strcmp(p.first.name,p.second.name);
}
unsigned bucket(const char *call){
    uint32_t h=2166136261u;for(;*call;++call){h^=uint8_t(*call);h*=16777619u;}return h%kKeyedBuckets;
}
struct Index {
    uint8_t bytes[kIndexSize]{};
    explicit Index(unsigned width){std::memcpy(bytes,"FKI1",4);put32(bytes+4,width);}
    uint8_t *entry(unsigned b){return bytes+8+b*12;}
    const uint8_t *entry(unsigned b)const{return bytes+8+b*12;}
    unsigned count(unsigned b)const{return get32(entry(b)+4);}
    unsigned bank(unsigned b)const{return entry(b)[0];}
};
struct PairIndex {
    uint8_t header[32]{};
    Index first,second;
    uint8_t checksum[4]{};
    explicit PairIndex(const KeyedPair &p):first(p.first.width),second(p.second.width){
        std::memcpy(header,"FKP1",4);
        std::strcpy(reinterpret_cast<char *>(header+4),p.first.name);
        std::strcpy(reinterpret_cast<char *>(header+17),p.second.name);
    }
};
static_assert(sizeof(PairIndex)==32+2*kIndexSize+4,"pair selector layout");
struct Mount {
    bool ok;
    explicit Mount(bool initialize):ok(fmo_storage_acquire(initialize)==0){}
    ~Mount(){if(ok)fmo_storage_release();}
};
struct File {
    FILE *p;
    explicit File(const char *path,const char *mode):p(path?std::fopen(path,mode):nullptr){}
    ~File(){if(p)std::fclose(p);}
    bool finish(){
        if(!p)return false;
        const bool ok=std::fflush(p)==0&&fsync(fileno(p))==0;
        const bool closed=std::fclose(p)==0;p=nullptr;return ok&&closed;
    }
};
void path(char out[96],const KeyedSpec &s,unsigned b,unsigned bank){
    std::snprintf(out,96,FMO_KEYED_BASE "/fmo-%s-%02u-%u.bin",s.name,b,bank);
}
bool index_valid(const KeyedSpec &s,const Index &idx){
    if(std::memcmp(idx.bytes,"FKI1",4)||get32(idx.bytes+4)!=s.width||
       get32(idx.bytes+kIndexSize-4)!=crc32(idx.bytes,kIndexSize-4))return false;
    for(unsigned b=0;b<kKeyedBuckets;++b){
        const auto *p=idx.entry(b);
        if(p[0]>1||p[1]||p[2]||p[3]||idx.count(b)>s.bucket_capacity||
           (!idx.count(b)&&(p[0]||get32(p+8))))return false;
    }
    return true;
}
KeyedLoad index_read(const KeyedSpec &s,Index *idx){
    nvs_handle_t h;auto e=nvs_open("fmo_os",NVS_READONLY,&h);
    if(e==ESP_ERR_NVS_NOT_FOUND)return KeyedLoad::Missing;
    if(e!=0)return KeyedLoad::Unavailable;
    size_t n=kIndexSize;e=nvs_get_blob(h,s.name,idx->bytes,&n);nvs_close(h);
    if(e==ESP_ERR_NVS_NOT_FOUND)return KeyedLoad::Missing;
    return !e&&n==kIndexSize&&index_valid(s,*idx)?KeyedLoad::Ready:KeyedLoad::Unavailable;
}
KeyedLoad pair_read(const KeyedPair &p,PairIndex *idx){
    nvs_handle_t h;auto e=nvs_open("fmo_os",NVS_READONLY,&h);
    if(e==ESP_ERR_NVS_NOT_FOUND)return KeyedLoad::Missing;
    if(e)return KeyedLoad::Unavailable;
    size_t n=sizeof(*idx);e=nvs_get_blob(h,p.name,idx,&n);nvs_close(h);
    if(e==ESP_ERR_NVS_NOT_FOUND)return KeyedLoad::Missing;
    uint8_t expected[32]{};std::memcpy(expected,"FKP1",4);
    std::strcpy(reinterpret_cast<char *>(expected+4),p.first.name);
    std::strcpy(reinterpret_cast<char *>(expected+17),p.second.name);
    if(e||n!=sizeof(*idx)||std::memcmp(idx->header,expected,sizeof(expected))||
       get32(idx->checksum)!=crc32(reinterpret_cast<const uint8_t *>(idx),sizeof(*idx)-4)||
       !index_valid(p.first,idx->first)||!index_valid(p.second,idx->second))return KeyedLoad::Unavailable;
    return KeyedLoad::Ready;
}
bool valid_row(const KeyedSpec &s,const uint8_t *p){
    return p[12]==0&&strnlen(reinterpret_cast<const char *>(p),13)>=2&&s.valid(p);
}
bool verify(const KeyedSpec &s,const Index &idx,unsigned b){
    if(!idx.count(b))return true;
    char name[96];path(name,s,b,idx.bank(b));File f(name,"rb");
    uint8_t header[kHeader],row[40];char previous[13]{};
    uint32_t crc=0xffffffffu;
    if(!f.p||std::fread(header,1,kHeader,f.p)!=kHeader||
       std::memcmp(header,"FKB1",4)||get32(header+4)!=idx.count(b))return false;
    crc_add(crc,header,kHeader);
    for(unsigned i=0;i<idx.count(b);++i){
        if(std::fread(row,1,s.width,f.p)!=s.width||!valid_row(s,row)||
           bucket(reinterpret_cast<const char *>(row))!=b||
           (i&&std::strcmp(previous,reinterpret_cast<const char *>(row))>=0))return false;
        std::memcpy(previous,row,13);crc_add(crc,row,s.width);
    }
    return std::fgetc(f.p)==EOF&&!std::ferror(f.p)&&~crc==get32(idx.entry(b)+8);
}
void cleanup(const KeyedSpec &s,const Index &idx){
    for(unsigned b=0;b<kKeyedBuckets;++b){
        char name[96];path(name,s,b,idx.bank(b)^1u);std::remove(name);
        if(!idx.count(b)){path(name,s,b,idx.bank(b));std::remove(name);}
    }
}
bool rewrite(const KeyedSpec &s,Index &idx,unsigned b,const uint8_t *rows,unsigned count,bool *changed){
    // Allocate only the supplied working set, never the whole flash bucket.
    std::unique_ptr<uint8_t[]> updates(new(std::nothrow) uint8_t[count*s.width]);
    if(!updates)return false;
    unsigned n=0;
    for(unsigned i=0;i<count;++i)if(bucket(reinterpret_cast<const char *>(rows+i*s.width))==b)
        std::memcpy(updates.get()+n++*s.width,rows+i*s.width,s.width);
    if(!n)return true;
    // Insertion sort is bounded by the 64-row working set.
    for(unsigned i=1;i<n;++i){
        uint8_t row[40];std::memcpy(row,updates.get()+i*s.width,s.width);unsigned j=i;
        while(j&&std::strcmp(reinterpret_cast<char *>(updates.get()+(j-1)*s.width),reinterpret_cast<char *>(row))>0){
            std::memcpy(updates.get()+j*s.width,updates.get()+(j-1)*s.width,s.width);--j;
        }
        std::memcpy(updates.get()+j*s.width,row,s.width);
    }
    for(unsigned i=1;i<n;++i)
        if(!std::strcmp(reinterpret_cast<char *>(updates.get()+(i-1)*s.width),reinterpret_cast<char *>(updates.get()+i*s.width)))return false;
    const unsigned old_count=idx.count(b);unsigned combined=old_count+n;
    char source[96],dest[96];path(source,s,b,idx.bank(b));path(dest,s,b,idx.bank(b)^1u);
    File old(source,"rb");
    if(old_count&&(!old.p||std::fseek(old.p,kHeader,SEEK_SET)))return false;
    // First pass counts exact keys and detects an unchanged bucket.
    unsigned at=0;bool differs=false;uint8_t row[40];
    for(unsigned i=0;i<old_count;++i){
        if(std::fread(row,1,s.width,old.p)!=s.width)return false;
        while(at<n&&std::strcmp(reinterpret_cast<char *>(updates.get()+at*s.width),reinterpret_cast<char *>(row))<0)++at;
        if(at<n&&!std::strcmp(reinterpret_cast<char *>(updates.get()+at*s.width),reinterpret_cast<char *>(row))){
            uint8_t merged[40];std::memcpy(merged,row,s.width);s.merge(merged,updates.get()+at*s.width);
            if(!valid_row(s,merged)||std::memcmp(merged,row,13))return false;
            differs|=std::memcmp(merged,row,s.width)!=0;
            std::memcpy(updates.get()+at*s.width,merged,s.width);--combined;++at;
        }
    }
    if(combined>s.bucket_capacity)return false;
    if(combined==old_count&&!differs)return true;
    if(old_count&&std::fseek(old.p,kHeader,SEEK_SET))return false;
    File out(dest,"wb");if(!out.p)return false;
    uint8_t header[kHeader];std::memcpy(header,"FKB1",4);put32(header+4,combined);
    uint32_t crc=0xffffffffu;
    auto write=[&](const uint8_t *p,unsigned size){
        crc_add(crc,p,size);return std::fwrite(p,1,size,out.p)==size;
    };
    if(!write(header,kHeader))return false;
    at=0;
    for(unsigned i=0;i<old_count;++i){
        if(std::fread(row,1,s.width,old.p)!=s.width)return false;
        while(at<n&&std::strcmp(reinterpret_cast<char *>(updates.get()+at*s.width),reinterpret_cast<char *>(row))<0)
            if(!write(updates.get()+at++*s.width,s.width))return false;
        if(at<n&&!std::strcmp(reinterpret_cast<char *>(updates.get()+at*s.width),reinterpret_cast<char *>(row))){
            if(!write(updates.get()+at++*s.width,s.width))return false;
        }else if(!write(row,s.width))return false;
    }
    while(at<n)if(!write(updates.get()+at++*s.width,s.width))return false;
    if(!out.finish())return false;
    auto *entry=idx.entry(b);entry[0]^=1;put32(entry+4,combined);put32(entry+8,~crc);
    if(!verify(s,idx,b))return false;
    *changed=true;return true;
}
bool rewrite_stream(const KeyedSpec &s,Index &idx,unsigned b,const KeyedStream &stream,bool *changed){
    unsigned combined=0,input_count=0;uint32_t input_crc=0;bool differs=false,write_bucket=true;
    char source[96],dest[96];path(source,s,b,idx.bank(b));path(dest,s,b,idx.bank(b)^1u);
    const unsigned old_count=idx.count(b);
    const unsigned source_count=stream.replace?0:old_count;
    File old(source,"rb");
    if(old_count&&!old.p)return false;
    // The first pass validates and counts the merged bucket. The second writes
    // it, proving the replayed input is identical before publishing its CRC.
    for(unsigned pass=0;pass<2;++pass){
        if(!stream.reset(stream.context,b)||(old_count&&std::fseek(old.p,kHeader,SEEK_SET)))return false;
        File out(pass&&write_bucket?dest:nullptr,"wb");
        if(pass&&write_bucket&&!out.p)return false;
        uint32_t output_crc=0xffffffffu,seen_crc=0xffffffffu;
        unsigned seen=0,done=0,old_at=0;char previous[13]{};
        uint8_t incoming[40],existing[40],merged[40];
        KeyedRead next=KeyedRead::End;
        auto advance=[&](){
            next=stream.next(stream.context,incoming);
            if(next==KeyedRead::Error)return false;
            if(next==KeyedRead::End)return true;
            if(next!=KeyedRead::Row||++seen>s.bucket_capacity||!valid_row(s,incoming)||
               bucket(reinterpret_cast<const char *>(incoming))!=b||
               (seen>1&&std::strcmp(previous,reinterpret_cast<const char *>(incoming))>=0))return false;
            std::memcpy(previous,incoming,13);crc_add(seen_crc,incoming,s.width);return true;
        };
        auto emit=[&](const uint8_t *row){
            if(++done>s.bucket_capacity)return false;
            if(!pass&&stream.replace){
                uint8_t before[40];
                if(done<=old_count){
                    if(std::fread(before,1,s.width,old.p)!=s.width)return false;
                    differs|=std::memcmp(before,row,s.width)!=0;
                }else differs=true;
            }
            if(!pass||!write_bucket)return true;
            crc_add(output_crc,row,s.width);
            return std::fwrite(row,1,s.width,out.p)==s.width;
        };
        if(pass&&write_bucket){
            uint8_t header[kHeader];std::memcpy(header,"FKB1",4);put32(header+4,combined);
            crc_add(output_crc,header,kHeader);
            if(std::fwrite(header,1,kHeader,out.p)!=kHeader)return false;
        }
        if(!advance())return false;
        while(old_at<source_count||next==KeyedRead::Row){
            if(old_at<source_count&&std::fread(existing,1,s.width,old.p)!=s.width)return false;
            // Emit all input keys before the current durable key.
            while(next==KeyedRead::Row&&(old_at==source_count||
                  std::strcmp(reinterpret_cast<char *>(incoming),reinterpret_cast<char *>(existing))<0)){
                if(!emit(incoming)||!advance())return false;
            }
            if(old_at==source_count)break;
            if(next==KeyedRead::Row&&!std::strcmp(reinterpret_cast<char *>(incoming),reinterpret_cast<char *>(existing))){
                std::memcpy(merged,existing,s.width);s.merge(merged,incoming);
                if(!valid_row(s,merged)||std::memcmp(merged,existing,13))return false;
                differs|=std::memcmp(merged,existing,s.width)!=0;
                if(!emit(merged)||!advance())return false;
            }else if(!emit(existing))return false;
            ++old_at;
        }
        if(!pass){
            combined=done;input_count=seen;input_crc=~seen_crc;
            write_bucket=combined!=old_count||differs;
        }else{
            if(done!=combined||seen!=input_count||~seen_crc!=input_crc)return false;
            if(write_bucket){
                if(!out.finish())return false;
                auto *entry=idx.entry(b);
                if(!combined)std::memset(entry,0,12);
                else {entry[0]^=1;put32(entry+4,combined);put32(entry+8,~output_crc);}
                if(!verify(s,idx,b))return false;
            }
        }
    }
    *changed|=write_bucket;return true;
}
KeyedLoad page_from_index(const KeyedSpec &s,const Index &idx,unsigned offset,
                          void *rows,unsigned limit,unsigned *total){
    unsigned all=0;
    for(unsigned b=0;b<kKeyedBuckets;++b){all+=idx.count(b);if(!verify(s,idx,b))return KeyedLoad::Unavailable;}
    const unsigned wanted=offset<all?std::min(limit,all-offset):0;
    std::unique_ptr<uint8_t[]> result(wanted?new(std::nothrow) uint8_t[wanted*s.width]:nullptr);
    if(wanted&&!result)return KeyedLoad::Unavailable;
    unsigned done=0,skip=offset;
    for(unsigned b=0;b<kKeyedBuckets&&done<wanted;++b){
        if(skip>=idx.count(b)){skip-=idx.count(b);continue;}
        const unsigned n=std::min(wanted-done,idx.count(b)-skip);
        char name[96];path(name,s,b,idx.bank(b));File f(name,"rb");
        if(!f.p||std::fseek(f.p,kHeader+skip*s.width,SEEK_SET)||
           std::fread(result.get()+done*s.width,s.width,n,f.p)!=n)return KeyedLoad::Unavailable;
        done+=n;skip=0;
    }
    if(wanted)std::memcpy(rows,result.get(),wanted*s.width);
    *total=all;return KeyedLoad::Ready;
}
KeyedLoad visit_from_index(const KeyedSpec &s,const Index &idx,void *context,
                           bool (*visit)(void *,const uint8_t *),unsigned *total){
    unsigned all=0;
    for(unsigned b=0;b<kKeyedBuckets;++b){
        if(!verify(s,idx,b))return KeyedLoad::Unavailable;
        all+=idx.count(b);
    }
    for(unsigned b=0;b<kKeyedBuckets;++b){
        if(!idx.count(b))continue;
        char name[96];path(name,s,b,idx.bank(b));File f(name,"rb");
        uint8_t row[40],header[kHeader];uint32_t crc=0xffffffffu;
        if(!f.p||std::fread(header,1,kHeader,f.p)!=kHeader)return KeyedLoad::Unavailable;
        crc_add(crc,header,kHeader);
        for(unsigned i=0;i<idx.count(b);++i){
            if(std::fread(row,1,s.width,f.p)!=s.width||!valid_row(s,row)||
               bucket(reinterpret_cast<const char *>(row))!=b||!visit(context,row))
                return KeyedLoad::Unavailable;
            crc_add(crc,row,s.width);
        }
        if(std::fgetc(f.p)!=EOF||std::ferror(f.p)||~crc!=get32(idx.entry(b)+8))
            return KeyedLoad::Unavailable;
    }
    *total=all;return KeyedLoad::Ready;
}
KeyedLoad find_from_index(const KeyedSpec &s,const Index &idx,const char *call,
                          void *out,bool *found,bool *room,unsigned *free_slots){
    const unsigned b=bucket(call);
    if(!verify(s,idx,b))return KeyedLoad::Unavailable;
    if(free_slots)*free_slots=s.bucket_capacity-idx.count(b);
    uint8_t row[40];char name[96];path(name,s,b,idx.bank(b));File f(name,"rb");
    if(idx.count(b)&&(!f.p||std::fseek(f.p,kHeader,SEEK_SET)))return KeyedLoad::Unavailable;
    for(unsigned i=0;i<idx.count(b);++i){
        if(std::fread(row,1,s.width,f.p)!=s.width)return KeyedLoad::Unavailable;
        const int cmp=std::strcmp(reinterpret_cast<char *>(row),call);
        if(!cmp){std::memcpy(out,row,s.width);*found=true;if(room)*room=true;return KeyedLoad::Ready;}
        if(cmp>0)break;
    }
    *found=false;if(room)*room=idx.count(b)<s.bucket_capacity;return KeyedLoad::Ready;
}
}
unsigned keyed_bucket(const char *call){return bucket(call);}
KeyedLoad keyed_visit(const KeyedSpec &s,void *context,
                      bool (*visit)(void *,const uint8_t *),unsigned *total){
    if(!spec_valid(s)||!visit||!total)return KeyedLoad::Unavailable;
    std::lock_guard<std::mutex> lock(keyed_mutex);
    std::unique_ptr<Index> idx(new(std::nothrow) Index(s.width));
    if(!idx)return KeyedLoad::Unavailable;
    const auto loaded=index_read(s,idx.get());
    if(loaded==KeyedLoad::Missing){*total=0;return loaded;}
    if(loaded!=KeyedLoad::Ready)return loaded;
    Mount mount(false);if(!mount.ok)return KeyedLoad::Unavailable;
    return visit_from_index(s,*idx,context,visit,total);
}
KeyedLoad keyed_page(const KeyedSpec &s,unsigned offset,void *rows,unsigned limit,unsigned *total){
    if(!spec_valid(s)||!total||(limit&&!rows)||limit>64)return KeyedLoad::Unavailable;
    std::lock_guard<std::mutex> lock(keyed_mutex);
    std::unique_ptr<Index> idx(new(std::nothrow) Index(s.width));if(!idx)return KeyedLoad::Unavailable;
    const auto loaded=index_read(s,idx.get());
    if(loaded==KeyedLoad::Missing){*total=0;return loaded;}
    if(loaded!=KeyedLoad::Ready)return loaded;
    Mount mount(false);if(!mount.ok)return KeyedLoad::Unavailable;
    return page_from_index(s,*idx,offset,rows,limit,total);
}
KeyedLoad keyed_find(const KeyedSpec &s,const char *call,void *out,bool *found,bool *room,unsigned *free_slots){
    if(!spec_valid(s)||!call||strnlen(call,13)<2||strnlen(call,13)>12||!out||!found)return KeyedLoad::Unavailable;
    std::lock_guard<std::mutex> lock(keyed_mutex);
    std::unique_ptr<Index> idx(new(std::nothrow) Index(s.width));if(!idx)return KeyedLoad::Unavailable;
    const auto loaded=index_read(s,idx.get());
    if(loaded==KeyedLoad::Missing){*found=false;if(room)*room=true;if(free_slots)*free_slots=kKeyedBucketCapacity;return loaded;}
    if(loaded!=KeyedLoad::Ready)return loaded;
    Mount mount(false);if(!mount.ok)return KeyedLoad::Unavailable;
    return find_from_index(s,*idx,call,out,found,room,free_slots);
}
bool keyed_save(const KeyedSpec &s,const void *rows,unsigned count){
    if(!spec_valid(s)||(count&&!rows)||count>64)return false;
    const auto *p=static_cast<const uint8_t *>(rows);
    for(unsigned i=0;i<count;++i)if(!valid_row(s,p+i*s.width))return false;
    std::lock_guard<std::mutex> lock(keyed_mutex);
    std::unique_ptr<Index> idx(new(std::nothrow) Index(s.width));if(!idx)return false;
    const auto loaded=index_read(s,idx.get());if(loaded==KeyedLoad::Unavailable)return false;
    Mount mount(loaded==KeyedLoad::Missing);if(!mount.ok)return false;
    for(unsigned b=0;b<kKeyedBuckets;++b)if(!verify(s,*idx,b))return false;
    cleanup(s,*idx);bool changed=loaded==KeyedLoad::Missing;
    for(unsigned b=0;b<kKeyedBuckets;++b)if(!rewrite(s,*idx,b,p,count,&changed))return false;
    if(changed){
        put32(idx->bytes+kIndexSize-4,crc32(idx->bytes,kIndexSize-4));
        nvs_handle_t h;if(nvs_open("fmo_os",NVS_READWRITE,&h))return false;
        auto e=nvs_set_blob(h,s.name,idx->bytes,kIndexSize);if(!e)e=nvs_commit(h);nvs_close(h);
        // A failed commit may nevertheless be durable. Leave both banks until
        // a fresh selector read resolves it; never roll back by deleting here.
        if(e)return false;
    }
    cleanup(s,*idx);return true;
}
bool keyed_save_stream(const KeyedSpec &s,const KeyedStream &stream){
    if(!spec_valid(s)||!stream.reset||!stream.next)return false;
    std::lock_guard<std::mutex> lock(keyed_mutex);
    std::unique_ptr<Index> idx(new(std::nothrow) Index(s.width));if(!idx)return false;
    const auto loaded=index_read(s,idx.get());if(loaded==KeyedLoad::Unavailable)return false;
    Mount mount(loaded==KeyedLoad::Missing);if(!mount.ok)return false;
    for(unsigned b=0;b<kKeyedBuckets;++b)if(!verify(s,*idx,b))return false;
    cleanup(s,*idx);bool changed=loaded==KeyedLoad::Missing;
    for(unsigned b=0;b<kKeyedBuckets;++b)if(!rewrite_stream(s,*idx,b,stream,&changed))return false;
    if(changed){
        put32(idx->bytes+kIndexSize-4,crc32(idx->bytes,kIndexSize-4));
        nvs_handle_t h;if(nvs_open("fmo_os",NVS_READWRITE,&h))return false;
        auto e=nvs_set_blob(h,s.name,idx->bytes,kIndexSize);if(!e)e=nvs_commit(h);nvs_close(h);
        if(e)return false; // Preserve both banks on an ambiguous commit.
    }
    cleanup(s,*idx);return true;
}
bool keyed_save_pair_stream(const KeyedPair &p,const KeyedStream &first,const KeyedStream &second){
    if(!pair_valid(p)||!first.reset||!first.next||!second.reset||!second.next)return false;
    std::lock_guard<std::mutex> lock(keyed_mutex);
    std::unique_ptr<PairIndex> idx(new(std::nothrow) PairIndex(p));if(!idx)return false;
    const auto loaded=pair_read(p,idx.get());if(loaded==KeyedLoad::Unavailable)return false;
    Mount mount(loaded==KeyedLoad::Missing);if(!mount.ok)return false;
    for(unsigned b=0;b<kKeyedBuckets;++b)
        if(!verify(p.first,idx->first,b)||!verify(p.second,idx->second,b))return false;
    cleanup(p.first,idx->first);cleanup(p.second,idx->second);
    bool changed=loaded==KeyedLoad::Missing;
    for(unsigned b=0;b<kKeyedBuckets;++b)
        if(!rewrite_stream(p.first,idx->first,b,first,&changed))return false;
    for(unsigned b=0;b<kKeyedBuckets;++b)
        if(!rewrite_stream(p.second,idx->second,b,second,&changed))return false;
    if(changed){
        put32(idx->first.bytes+kIndexSize-4,crc32(idx->first.bytes,kIndexSize-4));
        put32(idx->second.bytes+kIndexSize-4,crc32(idx->second.bytes,kIndexSize-4));
        put32(idx->checksum,crc32(reinterpret_cast<const uint8_t *>(idx.get()),sizeof(*idx)-4));
        nvs_handle_t h;if(nvs_open("fmo_os",NVS_READWRITE,&h))return false;
        auto e=nvs_set_blob(h,p.name,idx.get(),sizeof(*idx));if(!e)e=nvs_commit(h);nvs_close(h);
        if(e)return false; // Neither store may delete banks after an ambiguous commit.
    }
    cleanup(p.first,idx->first);cleanup(p.second,idx->second);return true;
}
KeyedLoad keyed_pair_page(const KeyedPair &p,bool second,unsigned offset,
                          void *rows,unsigned limit,unsigned *total){
    if(!pair_valid(p)||!total||(limit&&!rows)||limit>64)return KeyedLoad::Unavailable;
    std::lock_guard<std::mutex> lock(keyed_mutex);
    std::unique_ptr<PairIndex> idx(new(std::nothrow) PairIndex(p));if(!idx)return KeyedLoad::Unavailable;
    const auto loaded=pair_read(p,idx.get());
    if(loaded==KeyedLoad::Missing){*total=0;return loaded;}
    if(loaded!=KeyedLoad::Ready)return loaded;
    Mount mount(false);if(!mount.ok)return KeyedLoad::Unavailable;
    return page_from_index(second?p.second:p.first,second?idx->second:idx->first,offset,rows,limit,total);
}
KeyedLoad keyed_pair_find(const KeyedPair &p,bool second,const char *call,void *row,bool *found){
    if(!pair_valid(p)||!call||strnlen(call,13)<2||strnlen(call,13)>12||!row||!found)return KeyedLoad::Unavailable;
    std::lock_guard<std::mutex> lock(keyed_mutex);
    std::unique_ptr<PairIndex> idx(new(std::nothrow) PairIndex(p));if(!idx)return KeyedLoad::Unavailable;
    const auto loaded=pair_read(p,idx.get());
    if(loaded==KeyedLoad::Missing){*found=false;return loaded;}
    if(loaded!=KeyedLoad::Ready)return loaded;
    Mount mount(false);if(!mount.ok)return KeyedLoad::Unavailable;
    return find_from_index(second?p.second:p.first,second?idx->second:idx->first,call,row,found,nullptr,nullptr);
}
KeyedLoad keyed_pair_visit(const KeyedPair &p,bool second,void *context,
                           bool (*visit)(void *,const uint8_t *),unsigned *total){
    if(!pair_valid(p)||!visit||!total)return KeyedLoad::Unavailable;
    std::lock_guard<std::mutex> lock(keyed_mutex);
    std::unique_ptr<PairIndex> pair(new(std::nothrow) PairIndex(p));
    if(!pair)return KeyedLoad::Unavailable;
    const auto loaded=pair_read(p,pair.get());
    if(loaded==KeyedLoad::Missing){*total=0;return loaded;}
    if(loaded!=KeyedLoad::Ready)return loaded;
    Mount mount(false);if(!mount.ok)return KeyedLoad::Unavailable;
    const auto &s=second?p.second:p.first;
    const auto &idx=second?pair->second:pair->first;
    return visit_from_index(s,idx,context,visit,total);
}
}
