#include "fmo_cloud_flash.h"
#include "fmo_keyed_flash.h"
#include "fmo_book_flash.h"
#include "fmo_aprs.h"
#ifdef ESP_PLATFORM
#include "fmo_host_bridge.h"
#else
int fmo_storage_acquire(bool);
void fmo_storage_release();
#endif
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <unistd.h>
#ifndef FMO_CLOUD_BASE
#define FMO_CLOUD_BASE "/storage"
#endif
namespace fmo {
namespace {
std::mutex staging_mutex;
#if defined(ESP_PLATFORM) || defined(FMO_CLOUD_BOOK_SYNC)
std::mutex sync_mutex;
bool book_synced=false;
#endif
constexpr const char *spool_path=FMO_CLOUD_BASE "/fmo-cloud-stage.bin";
uint32_t get32(const uint8_t *p){return uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;}
void put32(uint8_t *p,uint32_t v){for(unsigned i=0;i<4;++i)p[i]=v>>(8*i);}
void crc_add(uint32_t &crc,const uint8_t *p,size_t n){
    while(n--){crc^=*p++;for(unsigned i=0;i<8;++i)crc=(crc>>1)^(0xedb88320u&(0u-(crc&1)));}
}
bool qvalid(const uint8_t *p){return cloud_call_valid(reinterpret_cast<const char *>(p))&&get32(p+13)>=1700000000u&&get32(p+17)>=get32(p+13)&&get32(p+21);}
bool svalid(const uint8_t *p){return cloud_call_valid(reinterpret_cast<const char *>(p))&&p[20]==0&&stamp_style_valid(reinterpret_cast<const char *>(p+13));}
void qmerge(uint8_t *p,const uint8_t *v){
    put32(p+13,std::min(get32(p+13),get32(v+13)));
    put32(p+17,std::max(get32(p+17),get32(v+17)));
    put32(p+21,std::max(get32(p+21),get32(v+21)));
}
void smerge(uint8_t *p,const uint8_t *v){std::memcpy(p+13,v+13,8);}
const KeyedPair cloud_pair{"cloud_pair",{"cloud_q",25,qvalid,qmerge,1000},{"cloud_s",21,svalid,smerge,1000}};
CloudLoad convert(KeyedLoad l){return l==KeyedLoad::Ready?CloudLoad::Ready:l==KeyedLoad::Missing?CloudLoad::Missing:CloudLoad::Unavailable;}
void encode(const CloudQso &q,uint8_t *p){
    std::memcpy(p,q.callsign,13);put32(p+13,q.first);put32(p+17,q.last);put32(p+21,q.count);
}
void decode(const uint8_t *p,CloudQso *q){
    std::memcpy(q->callsign,p,13);q->first=get32(p+13);q->last=get32(p+17);q->count=get32(p+21);
}
bool decimal(const char *p,uint32_t *v){
    if(!*p)return false;
    uint64_t n=0;
    for(;*p;++p){if(*p<'0'||*p>'9')return false;n=n*10+*p-'0';if(n>UINT32_MAX)return false;}
    *v=n;return true;
}
// A record carries kind, precedence, and 25 canonical bytes. Style padding
// is always zero. Incoming duplicates remain distinguishable after merging.
struct BucketRow {uint8_t data[25];uint8_t priority,incoming;};
constexpr unsigned kGroups=2*kKeyedBuckets;
struct Group {unsigned start=0,count=0,next=0;uint32_t crc=0xffffffffu;};
bool record_valid(const uint8_t *p){
    return p[0]<=1&&p[1]<=3&&!p[14]&&(p[0]?svalid(p+2):qvalid(p+2));
}
unsigned record_group(const uint8_t *p){
    return p[0]*kKeyedBuckets+keyed_bucket(reinterpret_cast<const char *>(p+2));
}
struct CallIndex {
    std::unique_ptr<uint32_t[]> hashes,positions;
    unsigned count=0;
    static uint32_t hash(const char *call){
        uint32_t h=2166136261u;for(;*call;++call){h^=uint8_t(*call);h*=16777619u;}return h;
    }
    bool allocate(){
        hashes.reset(new(std::nothrow) uint32_t[kContactStorageCapacity]);
        positions.reset(new(std::nothrow) uint32_t[kContactStorageCapacity]);
        return hashes&&positions;
    }
    bool add(const char *call,unsigned position){
        if(count==kContactStorageCapacity)return false;
        const auto h=hash(call);
        const unsigned at=std::lower_bound(hashes.get(),hashes.get()+count,h)-hashes.get();
        std::memmove(hashes.get()+at+1,hashes.get()+at,(count-at)*4);
        std::memmove(positions.get()+at+1,positions.get()+at,(count-at)*4);
        hashes[at]=h;positions[at]=position;++count;return true;
    }
    int contains(FILE *file,const char *call)const{
        const auto h=hash(call);
        unsigned at=std::lower_bound(hashes.get(),hashes.get()+count,h)-hashes.get();
        if(at==count||hashes[at]!=h)return 0;
        const long saved=std::ftell(file);if(saved<0)return -1;
        int found=0;uint8_t row[27];
        for(;at<count&&hashes[at]==h;++at){
            if(std::fseek(file,positions[at]*27,SEEK_SET)||std::fread(row,1,27,file)!=27||
               !record_valid(row)||row[0]){found=-1;break;}
            if(!std::strcmp(reinterpret_cast<char *>(row+2),call)){found=1;break;}
        }
        return std::fseek(file,saved,SEEK_SET)?-1:found;
    }
};
struct Replay {
    FILE *file;
    bool style;
    const Group *groups;
    uint32_t since=0;
    const unsigned *quotas=nullptr;
    unsigned at=0,start=0,count=0,ties=0;
    uint8_t pending[27]{};
    bool have=false;
    const Replay *qfilter=nullptr;
    bool incoming_only=false;
    const CallIndex *keys=nullptr;
    unsigned position=0;
    int contains(const char *call)const{
        return keys?keys->contains(file,call):-1;
    }
    static bool reset(void *ctx,unsigned bucket){
        auto &v=*static_cast<Replay *>(ctx);v.at=0;v.have=false;
        const auto &group=v.groups[v.style*kKeyedBuckets+bucket];
        v.start=group.start;v.count=group.count;v.ties=v.quotas?v.quotas[bucket]:UINT32_MAX;
        if(std::fseek(v.file,group.start*27,SEEK_SET))return false;
        uint8_t record[27];uint32_t crc=0xffffffffu;unsigned records=0;
        while(records<group.count){
            const auto n=std::fread(record,1,sizeof(record),v.file);
            if(n!=sizeof(record)||!record_valid(record)||
               record_group(record)!=v.style*kKeyedBuckets+bucket)return false;
            crc_add(crc,record,sizeof(record));++records;
        }
        return crc==group.crc&&!std::fseek(v.file,group.start*27,SEEK_SET);
    }
    static KeyedRead next(void *ctx,uint8_t *row){
        auto &v=*static_cast<Replay *>(ctx);
        for(;;){
            if(!v.have){
                if(v.at==v.count)return KeyedRead::End;
                if(std::fread(v.pending,1,27,v.file)!=27)return KeyedRead::Error;
                ++v.at;v.have=true;
            }
            v.position=v.start+v.at-1;
            BucketRow merged{};std::memcpy(merged.data,v.pending+2,25);
            merged.priority=v.pending[1];merged.incoming=!v.pending[1];v.have=false;
            while(v.at<v.count){
                if(std::fread(v.pending,1,27,v.file)!=27||!record_valid(v.pending))return KeyedRead::Error;
                ++v.at;
                const int cmp=std::strcmp(reinterpret_cast<char *>(merged.data),reinterpret_cast<char *>(v.pending+2));
                if(cmp>0)return KeyedRead::Error;
                if(cmp<0){v.have=true;break;}
                if(!v.pending[1]&&merged.incoming)return KeyedRead::Error;
                merged.incoming|=!v.pending[1];
                if(!v.style)qmerge(merged.data,v.pending+2);
                else if(v.pending[1]>merged.priority){smerge(merged.data,v.pending+2);merged.priority=v.pending[1];}
                else if(v.pending[1]==merged.priority&&std::memcmp(merged.data+13,v.pending+15,8))return KeyedRead::Error;
            }
            if(v.style){
                const int associated=v.qfilter?v.qfilter->contains(reinterpret_cast<char *>(merged.data)):0;
                if(associated<0)return KeyedRead::Error;
                if(!associated){if(!v.ties)continue;--v.ties;}
            }
            else if(get32(merged.data+17)<v.since)continue;
            else if(get32(merged.data+17)==v.since){if(!v.ties)continue;--v.ties;}
            if(v.incoming_only&&!merged.incoming)continue;
            std::memcpy(row,merged.data,v.style?21:25);return KeyedRead::Row;
        }
    }
    KeyedStream stream(){return {this,reset,next,true};}
};
}
struct CloudSpool::Impl {
    std::unique_lock<std::mutex> lease{staging_mutex};
    FILE *file=nullptr;
    bool mounted=false,ok=false,header=false,finished=false,committed=false;
    unsigned nq=0,ns=0,q=0,s=0,line_size=0;
    unsigned kept_q=0,kept_s=0;
    CallIndex retained_calls;
    uint32_t crc=0xffffffffu;
    unsigned records=0;
    char line[97]{};
    Group groups[kGroups];
    Impl(){
        mounted=fmo_storage_acquire(true)==0;
        if(mounted){file=std::fopen(spool_path,"w+b");ok=file!=nullptr;}
    }
    ~Impl(){
        if(file)std::fclose(file);
        if(mounted){std::remove(spool_path);fmo_storage_release();}
    }
    bool append(bool style,unsigned priority,const uint8_t *p){
        uint8_t record[27]{};record[0]=style;record[1]=priority;
        std::memcpy(record+2,p,style?21:25);
        if(std::fwrite(record,1,sizeof(record),file)!=sizeof(record))return false;
        crc_add(crc,record,sizeof(record));++records;return true;
    }
    bool parse_line(){
        line[line_size]=0;char *tokens[6]{};unsigned n=0;
        char *p=line;
        while(*p){
            while(*p==' '||*p=='\t'||*p=='\r')++p;
            if(!*p)break;
            if(n==6)return false;
            tokens[n++]=p;
            while(*p&&*p!=' '&&*p!='\t'&&*p!='\r')++p;
            if(*p)*p++=0;
        }
        line_size=0;if(!n)return true;
        if(!header){
            uint32_t a,b;
            if(n!=3||std::strcmp(tokens[0],"BK")||!decimal(tokens[1],&a)||!decimal(tokens[2],&b)||a>kKeyedCapacity||b>kKeyedCapacity)return false;
            nq=a;ns=b;header=true;return true;
        }
        uint8_t row[25]{};
        if(n<2||std::strlen(tokens[1])>14)return false;
        const char *call=bare_callsign(tokens[1]);
        if(!cloud_call_valid(call))return false;
        std::strcpy(reinterpret_cast<char *>(row),call);
        if(!std::strcmp(tokens[0],"Q")){
            uint32_t first,last,count;
            if(n!=5||q>=nq||!decimal(tokens[2],&first)||!decimal(tokens[3],&last)||!decimal(tokens[4],&count))return false;
            put32(row+13,first);put32(row+17,last);put32(row+21,count);
            if(!qvalid(row)||!append(false,0,row))return false;
            ++q;return true;
        }
        uint32_t rev;
        if(std::strcmp(tokens[0],"S")||n!=4||s>=ns||!stamp_style_valid(tokens[2])||!decimal(tokens[3],&rev))return false;
        std::strcpy(reinterpret_cast<char *>(row+13),tokens[2]);
        if(!append(true,0,row))return false;
        ++s;return true;
    }
    bool stage(){
        unsigned total=0;
        const auto qloaded=keyed_pair_visit(cloud_pair,false,this,
            [](void *ctx,const uint8_t *row){return static_cast<Impl *>(ctx)->append(false,1,row);},&total);
        if(qloaded==KeyedLoad::Unavailable)return false;
        const auto loaded=keyed_pair_visit(cloud_pair,true,this,
            [](void *ctx,const uint8_t *row){return static_cast<Impl *>(ctx)->append(true,2,row);},&total);
        if(loaded==KeyedLoad::Unavailable)return false;
        if(loaded==KeyedLoad::Missing){
            auto legacy=std::unique_ptr<CloudArchive>(new(std::nothrow) CloudArchive);
            if(!legacy||load_cloud_archive(legacy.get())==CloudLoad::Unavailable)return false;
            uint8_t row[25];
            for(unsigned i=0;i<legacy->count;++i){encode(legacy->qso[i],row);if(!append(false,1,row))return false;}
            for(unsigned i=0;i<legacy->styles.count;++i)
                if(!append(true,1,reinterpret_cast<const uint8_t *>(&legacy->styles.entries[i])))return false;
        }
        return true;
    }
    bool partition(){
        // Validate the untouched spool before rearranging any bytes. No second
        // full-size file is needed on the shared storage partition.
        if(std::fseek(file,0,SEEK_SET))return false;
        uint8_t row[27],other[27];uint32_t observed=0xffffffffu;
        for(unsigned i=0;i<records;++i){
            if(std::fread(row,1,27,file)!=27||!record_valid(row))return false;
            crc_add(observed,row,27);++groups[record_group(row)].count;
        }
        if(observed!=crc||std::fgetc(file)!=EOF||std::ferror(file))return false;
        unsigned start=0;
        for(auto &g:groups){g.start=g.next=start;start+=g.count;}
        auto read=[&](unsigned at,uint8_t *p){
            return !std::fseek(file,at*27,SEEK_SET)&&std::fread(p,1,27,file)==27&&record_valid(p);
        };
        auto write=[&](unsigned at,const uint8_t *p){
            uint8_t check[27];
            // A reposition flushes the update stream before immediate readback.
            return !std::fseek(file,at*27,SEEK_SET)&&std::fwrite(p,1,27,file)==27&&
                read(at,check)&&!std::memcmp(p,check,27);
        };
        for(unsigned b=0;b<kGroups;++b){
            auto &g=groups[b];
            while(g.next<g.start+g.count){
                if(!read(g.next,row))return false;
                const unsigned target=record_group(row);
                if(target==b){++g.next;continue;}
                auto &dest=groups[target];
                if(dest.next>=dest.start+dest.count||!read(dest.next,other)||
                   !write(dest.next,row)||!write(g.next,other))return false;
                ++dest.next;
            }
        }
        // Sort each group in-place by callsign. Adjacent duplicates can then
        // be merged with a single row of RAM, even for 1000 colliding keys.
        auto less=[](const uint8_t *a,const uint8_t *b){
            return std::strcmp(reinterpret_cast<const char *>(a+2),reinterpret_cast<const char *>(b+2))<0;
        };
        for(auto &g:groups){
            auto sort=[&](auto &self,int low,int high)->bool{
                while(low<high){
                    uint8_t pivot[27],left[27],right[27];
                    if(!read(g.start+(low+high)/2,pivot))return false;
                    int i=low,j=high;
                    while(i<=j){
                        while(i<=j){if(!read(g.start+i,left))return false;if(!less(left,pivot))break;++i;}
                        while(i<=j){if(!read(g.start+j,right))return false;if(!less(pivot,right))break;--j;}
                        if(i<=j){
                            if(i!=j&&(!write(g.start+i,right)||!write(g.start+j,left)))return false;
                            ++i;--j;
                        }
                    }
                    // Recurse on the smaller partition: stack depth is bounded
                    // by log2(group size), including adversarial input order.
                    if(j-low<high-i){if(low<j&&!self(self,low,j))return false;low=i;}
                    else {if(i<high&&!self(self,i,high))return false;high=j;}
                }
                return true;
            };
            if(g.count&&!sort(sort,0,int(g.count)-1))return false;
        }
        if(std::fflush(file)||fsync(fileno(file))||std::fseek(file,0,SEEK_SET))return false;
        // Establish per-group replay checksums only after all relocations have
        // passed byte-for-byte readback. Each later pass reads its own range.
        for(unsigned b=0;b<kGroups;++b)for(unsigned i=0;i<groups[b].count;++i){
            if(std::fread(row,1,27,file)!=27||!record_valid(row)||record_group(row)!=b)return false;
            crc_add(groups[b].crc,row,27);
        }
        return std::fgetc(file)==EOF&&!std::ferror(file);
    }
    bool locals(){
        auto contact=[](void *p,const Contact &c){
            CloudQso qso;
            const char *call=bare_callsign(c.callsign);
            if(!cloud_call_valid(call))return false;
            std::strcpy(qso.callsign,call);
            qso.first=c.first_seen;qso.last=c.last_seen;qso.count=c.receptions;
            uint8_t row[25];encode(qso,row);
            return qvalid(row)&&static_cast<Impl *>(p)->append(false,3,row);
        };
        unsigned total=0;
        const auto loaded=flash_book_visit(this,contact,&total);
        if(loaded==BookLoad::Unavailable)return false;
        if(loaded==BookLoad::Missing){
            auto book=std::unique_ptr<ContactBook>(new(std::nothrow) ContactBook);
            if(!book||load_legacy_contact_book(book.get())==BookLoad::Unavailable)return false;
            for(unsigned i=0;i<book->count;++i)if(!contact(this,book->contacts[i]))return false;
        }
        auto styles=std::unique_ptr<PeerStamps>(new(std::nothrow) PeerStamps);
        if(!styles||load_peer_stamps(styles.get())==StampLoad::Unavailable)return false;
        return peer_stamps_visit(*styles,this,[](void *p,const PeerStampEntry &s){
            return static_cast<Impl *>(p)->append(true,3,reinterpret_cast<const uint8_t *>(&s));
        },&total);
    }
    bool retention(uint32_t *since,unsigned *qquota,unsigned *squota){
        std::unique_ptr<uint32_t[]> heap(new(std::nothrow) uint32_t[kContactStorageCapacity]);
        if(!heap)return false;
        Replay qrows{file,false,groups},srows{file,true,groups};
        unsigned used=0,all=0;uint8_t row[25];
        for(unsigned b=0;b<kKeyedBuckets;++b){
            if(!Replay::reset(&qrows,b))return false;
            for(;;){
                auto status=Replay::next(&qrows,row);if(status==KeyedRead::End)break;
                if(status!=KeyedRead::Row)return false;
                ++all;const uint32_t last=get32(row+17);
                if(used<kContactStorageCapacity){
                    heap[used++]=last;std::push_heap(heap.get(),heap.get()+used,std::greater<uint32_t>());
                }else if(last>heap[0]){
                    std::pop_heap(heap.get(),heap.get()+used,std::greater<uint32_t>());
                    heap[used-1]=last;std::push_heap(heap.get(),heap.get()+used,std::greater<uint32_t>());
                }
            }
        }
        *since=all>kContactStorageCapacity?heap[0]:0;unsigned newer=0;
        heap.reset();
        for(unsigned b=0;b<kKeyedBuckets;++b){
            if(!Replay::reset(&qrows,b))return false;
            for(;;){
                auto status=Replay::next(&qrows,row);if(status==KeyedRead::End)break;
                if(status!=KeyedRead::Row)return false;
                if(get32(row+17)>*since)++newer;
                else if(get32(row+17)==*since)++qquota[b];
            }
        }
        unsigned remaining=all>kContactStorageCapacity?kContactStorageCapacity-newer:kContactStorageCapacity;
        for(unsigned b=0;b<kKeyedBuckets;++b){
            qquota[b]=std::min(qquota[b],remaining);remaining-=qquota[b];
        }
        Replay retained_q{file,false,groups,*since,qquota};
        // Exact callsign membership uses two 4-KiB arrays. Hash collisions are
        // resolved against the original row, never treated as the same key.
        if(!retained_calls.allocate())return false;
        for(unsigned b=0;b<kKeyedBuckets;++b){
            if(!Replay::reset(&retained_q,b))return false;
            for(;;){
                const auto status=Replay::next(&retained_q,row);
                if(status==KeyedRead::End)break;
                if(status!=KeyedRead::Row||
                   !retained_calls.add(reinterpret_cast<char *>(row),retained_q.position))return false;
            }
        }
        retained_q.keys=&retained_calls;
        unsigned associated=0,standalone[kKeyedBuckets]{};
        for(unsigned b=0;b<kKeyedBuckets;++b){
            if(!Replay::reset(&srows,b))return false;
            unsigned count=0;
            for(;;){
                auto status=Replay::next(&srows,row);if(status==KeyedRead::End)break;
                if(status!=KeyedRead::Row)return false;
                ++count;
                const int found=retained_q.contains(reinterpret_cast<char *>(row));
                if(found<0)return false;
                if(found)++associated;else ++standalone[b];
            }
            (void)count;
        }
        if(associated>kContactStorageCapacity)return false;
        remaining=kContactStorageCapacity-associated;
        for(unsigned b=0;b<kKeyedBuckets;++b){squota[b]=std::min(standalone[b],remaining);remaining-=squota[b];}
        return true;
    }
};
CloudSpool::CloudSpool():impl_(new(std::nothrow) Impl){}
CloudSpool::~CloudSpool()=default;
bool CloudSpool::ready()const{return impl_&&impl_->ok;}
bool CloudSpool::feed(const char *p,size_t n){
    if(!ready()||impl_->finished||(!p&&n))return false;
    auto &v=*impl_;
    while(n--){
        const char c=*p++;
        if(!c){v.ok=false;break;}
        if(c=='\n'){if(!v.parse_line()){v.ok=false;break;}}
        else if(v.line_size==96){v.ok=false;break;}
        else v.line[v.line_size++]=c;
    }
    return v.ok;
}
bool CloudSpool::finish_input(){
    if(!ready()||impl_->finished)return false;
    auto &v=*impl_;
    v.finished=true;v.ok=(!v.line_size||v.parse_line())&&v.header&&v.q==v.nq&&v.s==v.ns;
    return v.ok;
}
unsigned CloudSpool::qso_count()const{return impl_?impl_->nq:0;}
unsigned CloudSpool::style_count()const{return impl_?impl_->ns:0;}
unsigned CloudSpool::retained_qso_count()const{return impl_&&impl_->committed?impl_->kept_q:0;}
unsigned CloudSpool::retained_style_count()const{return impl_&&impl_->committed?impl_->kept_s:0;}
bool CloudSpool::commit(bool include_local){
    if(!ready()||impl_->committed)return false;
    auto &v=*impl_;
    // Empty input is the local snapshot path.
    if(!v.finished){if(v.header||v.line_size||v.q||v.s)return false;v.finished=true;}
    v.ok=false; // Failed staging cannot be retried against a partial spool.
    if(!v.stage()||(include_local&&!v.locals())||std::fflush(v.file)||fsync(fileno(v.file)))return false;
    if(!v.partition())return false;
    uint32_t since=0;unsigned qquota[kKeyedBuckets]{},squota[kKeyedBuckets]{};
    if(!v.retention(&since,qquota,squota))return false;
    Replay first{v.file,false,v.groups,since,qquota},second{v.file,true,v.groups,0,squota};
    first.keys=&v.retained_calls;
    second.qfilter=&first;
    auto count_incoming=[&](Replay input,unsigned *count){
        input.incoming_only=true;uint8_t row[25];
        for(unsigned b=0;b<kKeyedBuckets;++b){
            if(!Replay::reset(&input,b))return false;
            for(;;){
                const auto status=Replay::next(&input,row);
                if(status==KeyedRead::End)break;
                if(status!=KeyedRead::Row)return false;
                ++*count;
            }
        }
        return true;
    };
    if(!count_incoming(first,&v.kept_q)||!count_incoming(second,&v.kept_s))return false;
    const bool saved=keyed_save_pair_stream(cloud_pair,first.stream(),second.stream());
#if defined(ESP_PLATFORM) || defined(FMO_CLOUD_BOOK_SYNC)
    // A driver error may still have published the selector. Invalidate even
    // on failure so the next load reconciles whichever snapshot is durable.
    {std::lock_guard<std::mutex> lock(sync_mutex);book_synced=false;}
#endif
    if(!saved)return false;
    v.committed=true;
#if defined(ESP_PLATFORM) || defined(FMO_CLOUD_BOOK_SYNC)
    return sync_cloud_contact_book();
#else
    return true;
#endif
}
CloudLoad cloud_qso_page(unsigned offset,CloudQso *rows,unsigned limit,unsigned *total){
    if(!total||(limit&&!rows)||limit>64)return CloudLoad::Unavailable;
    uint8_t packed[64*25];const auto loaded=keyed_pair_page(cloud_pair,false,offset,packed,limit,total);
    if(loaded!=KeyedLoad::Missing){
        if(loaded==KeyedLoad::Ready&&offset<*total)for(unsigned i=0;i<std::min(limit,*total-offset);++i)decode(packed+i*25,rows+i);
        return convert(loaded);
    }
    auto a=std::unique_ptr<CloudArchive>(new(std::nothrow) CloudArchive);
    if(!a)return CloudLoad::Unavailable;
    const auto legacy=load_cloud_archive(a.get());
    if(legacy==CloudLoad::Unavailable)return legacy;
    *total=a->count;
    if(offset<*total)for(unsigned i=0;i<std::min(limit,*total-offset);++i)rows[i]=a->qso[offset+i];
    return legacy;
}
CloudLoad cloud_style_page(unsigned offset,PeerStampEntry *rows,unsigned limit,unsigned *total){
    if(!total||(limit&&!rows)||limit>64)return CloudLoad::Unavailable;
    const auto loaded=keyed_pair_page(cloud_pair,true,offset,rows,limit,total);
    if(loaded!=KeyedLoad::Missing)return convert(loaded);
    auto a=std::unique_ptr<CloudArchive>(new(std::nothrow) CloudArchive);
    if(!a)return CloudLoad::Unavailable;
    const auto legacy=load_cloud_archive(a.get());
    if(legacy==CloudLoad::Unavailable)return legacy;
    *total=a->styles.count;
    if(offset<*total)for(unsigned i=0;i<std::min(limit,*total-offset);++i)rows[i]=a->styles.entries[offset+i];
    return legacy;
}
CloudLoad cloud_qso_find(const char *call,CloudQso *out,bool *found){
    if(!out||!found||!cloud_call_valid(call))return CloudLoad::Unavailable;
    uint8_t packed[25];const auto loaded=keyed_pair_find(cloud_pair,false,call,packed,found);
    if(loaded!=KeyedLoad::Missing){if(loaded==KeyedLoad::Ready&&*found)decode(packed,out);return convert(loaded);}
    CloudQso rows[8];unsigned total=0;*found=false;
    for(unsigned offset=0;;offset+=8){
        const auto legacy=cloud_qso_page(offset,rows,8,&total);if(legacy!=CloudLoad::Ready)return legacy;
        if(offset>=total)return legacy;
        for(unsigned i=0;i<std::min(8u,total-offset);++i)if(!std::strcmp(call,rows[i].callsign)){*out=rows[i];*found=true;return legacy;}
    }
}
CloudLoad cloud_style_find(const char *call,PeerStampEntry *out,bool *found){
    if(!out||!found||!cloud_call_valid(call))return CloudLoad::Unavailable;
    const auto loaded=keyed_pair_find(cloud_pair,true,call,out,found);
    if(loaded!=KeyedLoad::Missing)return convert(loaded);
    PeerStampEntry rows[8];unsigned total=0;*found=false;
    for(unsigned offset=0;;offset+=8){
        const auto legacy=cloud_style_page(offset,rows,8,&total);if(legacy!=CloudLoad::Ready)return legacy;
        if(offset>=total)return legacy;
        for(unsigned i=0;i<std::min(8u,total-offset);++i)if(!std::strcmp(call,rows[i].callsign)){*out=rows[i];*found=true;return legacy;}
    }
}
CloudLoad cloud_qso_visit(void *context,bool (*visit)(void *,const CloudQso &),unsigned *total){
    if(!visit||!total)return CloudLoad::Unavailable;
    struct Visitor {void *ctx;bool (*fn)(void *,const CloudQso &);} v{context,visit};
    const auto loaded=keyed_pair_visit(cloud_pair,false,&v,[](void *p,const uint8_t *row){
        auto &v=*static_cast<Visitor *>(p);CloudQso q;decode(row,&q);return v.fn(v.ctx,q);
    },total);
    if(loaded!=KeyedLoad::Missing)return convert(loaded);
    auto legacy=std::unique_ptr<CloudArchive>(new(std::nothrow) CloudArchive);
    if(!legacy)return CloudLoad::Unavailable;
    const auto old=load_cloud_archive(legacy.get());
    if(old!=CloudLoad::Ready){if(old==CloudLoad::Missing)*total=0;return old;}
    for(unsigned i=0;i<legacy->count;++i)if(!visit(context,legacy->qso[i]))return CloudLoad::Unavailable;
    *total=legacy->count;return old;
}
CloudLoad cloud_style_visit(void *context,bool (*visit)(void *,const PeerStampEntry &),unsigned *total){
    if(!visit||!total)return CloudLoad::Unavailable;
    struct Visitor {void *ctx;bool (*fn)(void *,const PeerStampEntry &);} v{context,visit};
    const auto loaded=keyed_pair_visit(cloud_pair,true,&v,[](void *p,const uint8_t *row){
        auto &v=*static_cast<Visitor *>(p);PeerStampEntry s;std::memcpy(&s,row,21);return v.fn(v.ctx,s);
    },total);
    if(loaded!=KeyedLoad::Missing)return convert(loaded);
    auto legacy=std::unique_ptr<CloudArchive>(new(std::nothrow) CloudArchive);
    if(!legacy)return CloudLoad::Unavailable;
    const auto old=load_cloud_archive(legacy.get());
    if(old!=CloudLoad::Ready){if(old==CloudLoad::Missing)*total=0;return old;}
    for(unsigned i=0;i<legacy->styles.count;++i)if(!visit(context,legacy->styles.entries[i]))return CloudLoad::Unavailable;
    *total=legacy->styles.count;return old;
}
CloudLoad load_cloud_working(CloudArchive *out){
    if(!out)return CloudLoad::Unavailable;
    unsigned q=0,s=0;
    const auto qload=cloud_qso_page(0,out->qso,CloudArchive::capacity,&q);
    if(qload==CloudLoad::Unavailable)return qload;
    const auto sload=cloud_style_page(0,out->styles.entries,PeerStamps::capacity,&s);
    if(sload==CloudLoad::Unavailable)return sload;
    out->count=std::min(q,CloudArchive::capacity);out->styles.count=std::min(s,PeerStamps::capacity);
    return qload==CloudLoad::Missing&&sload==CloudLoad::Missing?CloudLoad::Missing:CloudLoad::Ready;
}
#if defined(ESP_PLATFORM) || defined(FMO_CLOUD_BOOK_SYNC)
bool cloud_contact_sync_pending(){
    std::lock_guard<std::mutex> lock(sync_mutex);return !book_synced;
}
bool sync_cloud_contact_book(){
    {std::lock_guard<std::mutex> lock(sync_mutex);if(book_synced)return true;}
    unsigned q=0,s=0;
    if(cloud_qso_page(0,nullptr,0,&q)==CloudLoad::Unavailable||
       cloud_style_page(0,nullptr,0,&s)==CloudLoad::Unavailable)return false;
    // Upgrade old uncapped cloud stores before materializing their history.
    // A successful capped commit calls this function again, with <=1000 rows;
    // do not hold sync_mutex while obtaining its staging lease.
    if(q>kContactStorageCapacity||s>kContactStorageCapacity){
        CloudSpool spool;
        return spool.ready()&&spool.commit();
    }
    std::lock_guard<std::mutex> lock(sync_mutex);
    if(book_synced)return true;
    auto batch=std::unique_ptr<ContactBook>(new(std::nothrow) ContactBook);
    if(!batch)return false;
    batch->flash_backed=true;unsigned total=0;
    const auto loaded=cloud_qso_visit(batch.get(),[](void *ctx,const CloudQso &q){
        auto &batch=*static_cast<ContactBook *>(ctx);Contact c;bool found=false;
        if(!flash_book_find(0,q.callsign,&c,&found))return false;
        if(!found)std::strcpy(c.callsign,q.callsign);
        c.first_seen=found?std::min(c.first_seen,q.first):q.first;
        c.last_seen=std::max(c.last_seen,q.last);c.receptions=std::max(c.receptions,q.count);
        batch.contacts[batch.count++]=c;
        if(batch.count==batch.capacity){
            if(!flash_book_save(batch))return false;
            batch.count=0;
        }
        return true;
    },&total);
    if(loaded==CloudLoad::Unavailable||(batch->count&&!flash_book_save(*batch)))return false;
    book_synced=true;return true;
}
#endif
}
