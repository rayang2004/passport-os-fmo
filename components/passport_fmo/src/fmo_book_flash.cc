#include "fmo_book_flash.h"
#include "fmo_wire.h"
#include "nvs.h"
#ifdef ESP_PLATFORM
#include "fmo_host_bridge.h"
#else
// The host test uses the real filesystem and injects mount/commit failures.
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

namespace fmo {
namespace {
constexpr unsigned kRecord=40,kHeader=8,kIndexSize=12+kContactBuckets*12;
std::mutex flash_mutex;
struct Mount {
    bool ok;
    explicit Mount(bool initialize):ok(fmo_storage_acquire(initialize)==0){}
    ~Mount(){if(ok)fmo_storage_release();}
};
struct File {
    FILE *p;
    explicit File(const char *path,const char *mode):p(std::fopen(path,mode)){}
    ~File(){if(p)std::fclose(p);}
    bool finish(){
        if(!p)return false;
        const bool ok=std::fflush(p)==0&&fsync(fileno(p))==0;
        const bool closed=std::fclose(p)==0;p=nullptr;return ok&&closed;
    }
};
struct Index {
    uint8_t bytes[kIndexSize]{};
    Index(){std::memcpy(bytes,"FBD1",4);}
    uint8_t *entry(unsigned b){return bytes+8+b*12;}
    const uint8_t *entry(unsigned b)const{return bytes+8+b*12;}
};
struct PageValidation {
    Index index;
    uint64_t buckets=0;
};
// Selected banks are immutable until the selector changes. Reuse their full
// CRC/key/order validation only within that exact selector snapshot; page zero
// starts a fresh scan. Heap allocation avoids permanent bucket arrays in SRAM.
std::unique_ptr<PageValidation> page_validation;
uint32_t get32(const uint8_t *p){return uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;}
void put32(uint8_t *p,uint32_t v){for(unsigned i=0;i<4;++i)p[i]=v>>(8*i);}
unsigned count(const Index &idx,unsigned b){return get32(idx.entry(b)+4);}
unsigned bank(const Index &idx,unsigned b){return idx.entry(b)[0];}
void path(char out[64],unsigned b,unsigned slot){
    std::snprintf(out,64,"/storage/fmo-book-%02u-%u.bin",b,slot);
}
unsigned bucket(const char *call){
    uint32_t h=2166136261u;
    for(const char *p=contact_bare_call(call);*p;++p){h^=static_cast<uint8_t>(*p);h*=16777619u;}
    return h%kContactBuckets;
}
uint32_t fingerprint(const Contact &c){
    uint32_t h=2166136261u;
    for(const char *p=c.callsign;*p;++p){h^=static_cast<uint8_t>(*p);h*=16777619u;}
    return h^c.uid;
}
bool key_equal(const Contact &a,const Contact &b){
    return a.uid==b.uid&&!std::strcmp(a.callsign,b.callsign);
}
bool newer(const Contact &a,const Contact &b){
    if(a.last_seen!=b.last_seen)return a.last_seen>b.last_seen;
    const int call=std::strcmp(a.callsign,b.callsign);
    return call?call<0:a.uid<b.uid;
}
void encode(const Contact &c,uint8_t p[kRecord]){
    std::memset(p,0,kRecord);
    put32(p,c.uid);put32(p+4,c.relay_uid);put32(p+8,c.first_seen);
    put32(p+12,c.last_seen);put32(p+16,c.receptions);put32(p+20,c.last_stream);
    std::memcpy(p+24,c.callsign,std::strlen(c.callsign));
}
bool decode(const uint8_t p[kRecord],Contact *c){
    *c={};c->uid=get32(p);c->relay_uid=get32(p+4);c->first_seen=get32(p+8);
    c->last_seen=get32(p+12);c->receptions=get32(p+16);c->last_stream=get32(p+20);
    std::memcpy(c->callsign,p+24,13);
    return !p[37]&&!p[38]&&!p[39]&&contact_valid(*c);
}
void crc_add(uint32_t &crc,const uint8_t *p,size_t n){
    while(n--){crc^=*p++;for(unsigned i=0;i<8;++i)crc=(crc>>1)^(0xedb88320u&(0u-(crc&1)));}
}
BookLoad read_index(Index *idx){
    nvs_handle_t h;auto e=nvs_open("fmo_os",NVS_READONLY,&h);
    if(e==ESP_ERR_NVS_NOT_FOUND)return BookLoad::Missing;
    if(e!=0)return BookLoad::Unavailable;
    size_t n=kIndexSize;e=nvs_get_blob(h,"book_idx",idx->bytes,&n);nvs_close(h);
    if(e==ESP_ERR_NVS_NOT_FOUND)return BookLoad::Missing;
    if(e!=0||n!=kIndexSize||std::memcmp(idx->bytes,"FBD1",4)||
       get32(idx->bytes+kIndexSize-4)!=crc32(idx->bytes,kIndexSize-4))return BookLoad::Unavailable;
    for(unsigned b=0;b<kContactBuckets;++b){
        const auto *v=idx->entry(b);
        if(v[0]>1||v[1]||v[2]||v[3]||count(*idx,b)>kContactsPerBucket||
           (!count(*idx,b)&&(v[0]||get32(v+8))))return BookLoad::Unavailable;
    }
    return BookLoad::Ready;
}
bool commit(Index &idx){
    uint32_t generation=get32(idx.bytes+4)+1;
    put32(idx.bytes+4,generation?generation:1);
    put32(idx.bytes+kIndexSize-4,crc32(idx.bytes,kIndexSize-4));
    nvs_handle_t h;if(nvs_open("fmo_os",NVS_READWRITE,&h)!=0)return false;
    auto e=nvs_set_blob(h,"book_idx",idx.bytes,kIndexSize);
    if(e==0)e=nvs_commit(h);
    nvs_close(h);return e==0;
}
bool read_at(FILE *f,unsigned n,Contact *c){
    uint8_t p[kRecord];
    return f&&std::fseek(f,kHeader+n*kRecord,SEEK_SET)==0&&
           std::fread(p,1,kRecord,f)==kRecord&&decode(p,c);
}
bool verify(const Index &idx,unsigned b){
    const unsigned n=count(idx,b);if(!n)return true;
    char name[64];path(name,b,bank(idx,b));File f(name,"rb");
    uint8_t header[kHeader];uint32_t crc=0xffffffffu;
    if(!f.p||std::fread(header,1,kHeader,f.p)!=kHeader||
       std::memcmp(header,"FBB1",4)||get32(header+4)!=n)return false;
    crc_add(crc,header,kHeader);
    // Fingerprints bound validation memory to one bucket. Resolve collisions
    // with exact reads instead of accepting probabilistic uniqueness.
    std::unique_ptr<uint32_t[]> seen(new(std::nothrow) uint32_t[n]);
    if(!seen)return false;
    Contact previous{};
    for(unsigned i=0;i<n;++i){
        uint8_t p[kRecord];Contact c;
        if(std::fread(p,1,kRecord,f.p)!=kRecord||!decode(p,&c)||bucket(c.callsign)!=b||
           (i&&newer(c,previous)))return false;
        crc_add(crc,p,kRecord);seen[i]=fingerprint(c);
        for(unsigned j=0;j<i;++j)if(seen[j]==seen[i]){
            Contact other;if(!read_at(f.p,j,&other)||key_equal(c,other))return false;
            if(std::fseek(f.p,kHeader+(i+1)*kRecord,SEEK_SET))return false;
        }
        previous=c;
    }
    return std::fgetc(f.p)==EOF&&!std::ferror(f.p)&&~crc==get32(idx.entry(b)+8);
}
bool verify_all(const Index &idx){
    for(unsigned b=0;b<kContactBuckets;++b)if(!verify(idx,b))return false;
    return true;
}
bool verify_page_bucket(const Index &idx,unsigned b){
    const uint64_t bit=uint64_t(1)<<b;
    if(page_validation&&(page_validation->buckets&bit))return true;
    if(!verify(idx,b))return false;
    if(page_validation)page_validation->buckets|=bit;
    return true;
}
void remove_unselected(const Index &idx){
    for(unsigned b=0;b<kContactBuckets;++b){
        char name[64];path(name,b,bank(idx,b)^1u);std::remove(name);
        if(!count(idx,b)){path(name,b,bank(idx,b));std::remove(name);}
    }
}
bool page_locked(const Index &idx,unsigned offset,Contact *out,unsigned limit,unsigned *total,bool recent){
    if(!page_validation)page_validation.reset(new(std::nothrow) PageValidation);
    if(page_validation&&(!offset||std::memcmp(page_validation->index.bytes,idx.bytes,kIndexSize))){
        page_validation->index=idx;page_validation->buckets=0;
    }
    unsigned all=0;for(unsigned b=0;b<kContactBuckets;++b)all+=count(idx,b);
    const unsigned wanted=offset<all?std::min(limit,all-offset):0;
    std::unique_ptr<Contact[]> result(wanted?new(std::nothrow) Contact[wanted]:nullptr);
    if(wanted&&!result)return false;
    if(wanted&&recent){
        // Rank compact positions while each bucket is open once. No per-row
        // file reopen, and at most 3384 bytes for a capped book's middle page.
        const bool reverse=offset>all/2;
        const unsigned skip=reverse?all-offset-wanted:offset;
        struct __attribute__((packed)) Position {uint32_t time;uint16_t row;};
        const unsigned needed=skip+wanted;
        std::unique_ptr<Position[]> positions(new(std::nothrow) Position[needed]);
        if(!positions)return false;
        unsigned used=0;
        auto ahead=[&](const Position &a,const Position &b){
            const bool newer=a.time!=b.time?a.time>b.time:a.row<b.row;
            return reverse?!newer&&(a.time!=b.time||a.row!=b.row):newer;
        };
        for(unsigned b=0;b<kContactBuckets;++b)if(count(idx,b)){
            if(!verify_page_bucket(idx,b))return false;
            char name[64];path(name,b,bank(idx,b));File f(name,"rb");
            for(unsigned n=0;n<count(idx,b);++n){
                Contact c;if(!read_at(f.p,n,&c))return false;
                Position p{c.last_seen,static_cast<uint16_t>(b*kContactsPerBucket+n)};
                if(used<needed){positions[used++]=p;std::push_heap(positions.get(),positions.get()+used,ahead);}
                else if(ahead(p,positions[0])){
                    std::pop_heap(positions.get(),positions.get()+used,ahead);
                    positions[used-1]=p;std::push_heap(positions.get(),positions.get()+used,ahead);
                }
            }
        }
        if(used!=needed)return false;
        std::sort(positions.get(),positions.get()+used,ahead);
        for(unsigned b=0;b<kContactBuckets;++b){
            bool open=false;
            for(unsigned i=skip;i<needed;++i)if(positions[i].row/kContactsPerBucket==b)open=true;
            if(!open)continue;
            char name[64];path(name,b,bank(idx,b));File f(name,"rb");
            for(unsigned i=skip;i<needed;++i)if(positions[i].row/kContactsPerBucket==b)
                if(!read_at(f.p,positions[i].row%kContactsPerBucket,
                            &result[reverse?wanted-1-(i-skip):i-skip]))return false;
        }
    }else if(wanted){
        unsigned at=0,done=0;
        for(unsigned b=0;b<kContactBuckets&&done<wanted;++b){
            const unsigned n=count(idx,b);
            if(at+n<=offset){at+=n;continue;}
            if(!verify_page_bucket(idx,b))return false;
            char name[64];path(name,b,bank(idx,b));File f(name,"rb");
            for(unsigned i=0;i<n&&done<wanted;++i,++at)
                if(at>=offset&&!read_at(f.p,i,&result[done++]))return false;
        }
    }else{
        if(!verify_all(idx))return false;
    }
    for(unsigned i=0;i<wanted;++i)out[i]=result[i];
    *total=all;return true;
}
Contact merge(Contact old,const Contact &c){
    // A cold working set must never roll back another task's durable cursor.
    if(!old.uid&&c.uid){old.uid=c.uid;old.relay_uid=c.relay_uid;old.last_stream=c.last_stream;std::strcpy(old.callsign,c.callsign);}
    if(c.uid&&(c.last_seen>old.last_seen||
       (c.last_seen==old.last_seen&&uint32_t(c.last_stream-old.last_stream)<0x80000000u&&c.last_stream!=old.last_stream))){
        old.relay_uid=c.relay_uid;old.last_stream=c.last_stream;
    }
    old.first_seen=std::min(old.first_seen,c.first_seen);old.last_seen=std::max(old.last_seen,c.last_seen);
    old.receptions=std::max(old.receptions,c.receptions);return old;
}
template<class Visit>
bool candidates(const Index &idx,unsigned b,const ContactBook &book,Visit visit){
    std::unique_ptr<Contact[]> updates(new(std::nothrow) Contact[ContactBook::capacity]);
    if(!updates)return false;
    unsigned n=0;
    bool matched[ContactBook::capacity]{};
    for(unsigned i=0;i<book.count;++i)if(bucket(book.contacts[i].callsign)==b)updates[n++]=book.contacts[i];
    char name[64];path(name,b,bank(idx,b));File old(name,"rb");
    for(unsigned i=0;i<count(idx,b);++i){
        Contact c;if(!read_at(old.p,i,&c))return false;
        unsigned j=0;for(;j<n;++j)if(contact_same(c,updates[j]))break;
        if(j==n){if(!visit(c))return false;}
        else {if(matched[j])return false;updates[j]=merge(c,updates[j]);matched[j]=true;}
    }
    for(unsigned j=0;j<n;++j)if(!visit(updates[j]))return false;
    return true;
}
struct Retention {
    uint32_t since=0;
    unsigned ties[kContactBuckets]{};
};
bool retention(const Index &idx,const ContactBook &book,Retention *out){
    // One timestamp per retained row, rather than a 40-KiB contact array.
    std::unique_ptr<uint32_t[]> heap(new(std::nothrow) uint32_t[kContactStorageCapacity]);
    if(!heap||!verify_all(idx))return false;
    unsigned used=0,all=0;
    for(unsigned b=0;b<kContactBuckets;++b)if(!candidates(idx,b,book,[&](const Contact &c){
        ++all;
        if(used<kContactStorageCapacity){
            heap[used++]=c.last_seen;
            std::push_heap(heap.get(),heap.get()+used,std::greater<uint32_t>());
        }else if(c.last_seen>heap[0]){
            std::pop_heap(heap.get(),heap.get()+used,std::greater<uint32_t>());
            heap[used-1]=c.last_seen;
            std::push_heap(heap.get(),heap.get()+used,std::greater<uint32_t>());
        }
        return true;
    }))return false;
    if(all<=kContactStorageCapacity){
        for(auto &n:out->ties)n=kContactStorageCapacity;
        return true;
    }
    out->since=heap[0];unsigned newer_count=0;
    for(unsigned b=0;b<kContactBuckets;++b)if(!candidates(idx,b,book,[&](const Contact &c){
        if(c.last_seen>out->since)++newer_count;
        else if(c.last_seen==out->since)++out->ties[b];
        return true;
    }))return false;
    unsigned remaining=kContactStorageCapacity-newer_count;
    // Stable tie-breaking: bucket order, then the bucket's newest-first order.
    for(auto &n:out->ties){n=std::min(n,remaining);remaining-=n;}
    return !remaining;
}
bool rewrite(Index &idx,unsigned b,const ContactBook &book,bool *changed,const Retention *keep=nullptr){
    const unsigned old_count=count(idx,b);
    if(!verify(idx,b))return false;
    std::unique_ptr<Contact[]> updates(new(std::nothrow) Contact[ContactBook::capacity]);
    if(!updates)return false;
    unsigned n=0;
    bool matched[ContactBook::capacity]{};
    for(unsigned i=0;i<book.count;++i)if(bucket(book.contacts[i].callsign)==b)updates[n++]=book.contacts[i];
    if(!n&&!keep)return true;
    char source[64];path(source,b,bank(idx,b));File old(source,"rb");
    unsigned added=n;bool differs=false;
    for(unsigned i=0;i<old_count;++i){
        Contact c;if(!read_at(old.p,i,&c))return false;
        for(unsigned j=0;j<n;++j)if(contact_same(c,updates[j])){
            if(matched[j])return false;
            const auto combined=merge(c,updates[j]);
            uint8_t before[kRecord],after[kRecord];encode(c,before);encode(combined,after);
            differs|=std::memcmp(before,after,kRecord)!=0;
            updates[j]=combined;matched[j]=true;--added;break;
        }
    }
    unsigned retained=old_count+added;
    if(keep){
        unsigned ties=keep->ties[b];retained=0;
        if(!candidates(idx,b,book,[&](const Contact &c){
            if(c.last_seen>keep->since)++retained;
            else if(c.last_seen==keep->since&&ties){--ties;++retained;}
            return true;
        }))return false;
    }
    if(!added&&!differs&&retained==old_count)return true;
    if(retained>kContactsPerBucket)return false;
    if(!retained){
        std::memset(idx.entry(b),0,12);*changed=true;return true;
    }
    // Never touch the selected bank. All changed buckets become visible with
    // one NVS commit, including first migration of the old 64-entry blob.
    const unsigned next=old_count?(bank(idx,b)^1u):0;
    char destination[64];path(destination,b,next);File output(destination,"wb");
    if(!output.p)return false;
    std::sort(updates.get(),updates.get()+n,newer);
    uint8_t p[kRecord]{};std::memcpy(p,"FBB1",4);put32(p+4,retained);
    uint32_t crc=0xffffffffu;crc_add(crc,p,kHeader);
    if(std::fwrite(p,1,kHeader,output.p)!=kHeader)return false;
    unsigned at=0,u=0;Contact candidate{};bool have=false;
    auto next_old=[&](){
        have=false;
        while(at<old_count){
            if(!read_at(old.p,at++,&candidate))return false;
            bool replaced=false;
            for(unsigned j=0;j<n;++j)if(contact_same(candidate,updates[j])){replaced=true;break;}
            if(!replaced){have=true;break;}
        }
        return true;
    };
    if(!next_old())return false;
    unsigned ties=keep?keep->ties[b]:0,written=0;
    while(have||u<n){
        Contact c;
        if(u<n&&(!have||newer(updates[u],candidate)))c=updates[u++];
        else {c=candidate;if(!next_old())return false;}
        if(keep){
            if(c.last_seen<keep->since)continue;
            if(c.last_seen==keep->since){if(!ties)continue;--ties;}
        }
        ++written;encode(c,p);crc_add(crc,p,kRecord);
        if(std::fwrite(p,1,kRecord,output.p)!=kRecord)return false;
    }
    if(written!=retained||!output.finish())return false;
    auto *v=idx.entry(b);v[0]=next;put32(v+4,retained);put32(v+8,~crc);
    if(!verify(idx,b))return false;
    *changed=true;return true;
}
}
BookLoad flash_book_load(ContactBook *out){
    if(!out)return BookLoad::Unavailable;
    std::lock_guard<std::mutex> lock(flash_mutex);
    std::unique_ptr<Index> idx(new(std::nothrow) Index);
    if(!idx)return BookLoad::Unavailable;
    const auto loaded=read_index(idx.get());if(loaded!=BookLoad::Ready)return loaded;
    Mount mount(false);if(!mount.ok)return BookLoad::Unavailable;
    ContactBook book;unsigned total=0;
    if(!page_locked(*idx,0,book.contacts,book.capacity,&total,true))return BookLoad::Unavailable;
    book.count=std::min(total,book.capacity);book.flash_backed=true;
    book.needs_trim=total>kContactStorageCapacity;*out=book;return BookLoad::Ready;
}
bool flash_book_save(const ContactBook &book){
    if(book.count>book.capacity)return false;
    for(unsigned i=0;i<book.count;++i){
        if(!contact_valid(book.contacts[i]))return false;
        for(unsigned j=0;j<i;++j)if(contact_same(book.contacts[i],book.contacts[j]))return false;
    }
    std::lock_guard<std::mutex> lock(flash_mutex);
    std::unique_ptr<Index> idx(new(std::nothrow) Index);if(!idx)return false;
    const auto loaded=read_index(idx.get());if(loaded==BookLoad::Unavailable)return false;
    std::unique_ptr<ContactBook> legacy;
    if(loaded==BookLoad::Missing){
        legacy.reset(new(std::nothrow) ContactBook);
        if(!legacy||load_legacy_contact_book(legacy.get())==BookLoad::Unavailable)return false;
    }
    Mount mount(true);if(!mount.ok)return false;
    remove_unselected(*idx);
    bool changed=loaded==BookLoad::Missing;
    // Only first migration stages the legacy source; no selected flash bank
    // exists yet, and the legacy blob remains untouched on any failure.
    if(legacy)for(unsigned b=0;b<kContactBuckets;++b)
        if(!rewrite(*idx,b,*legacy,&changed))return false;
    Retention keep;
    if(!retention(*idx,book,&keep))return false;
    for(unsigned b=0;b<kContactBuckets;++b)
        if(!rewrite(*idx,b,book,&changed,&keep))return false;
    if(!changed)return true;
    if(!commit(*idx))return false;
    remove_unselected(*idx);return true;
}
bool flash_book_find(uint32_t uid,const char *call,Contact *out,bool *found,bool *room,unsigned *free_slots){
    if(!call||!out||!found||strnlen(call,13)<2||strnlen(call,13)>12)return false;
    std::lock_guard<std::mutex> lock(flash_mutex);
    std::unique_ptr<Index> idx(new(std::nothrow) Index);if(!idx)return false;
    const auto loaded=read_index(idx.get());
    if(loaded==BookLoad::Missing){*found=false;if(room)*room=true;if(free_slots)*free_slots=kContactsPerBucket;return true;}
    if(loaded!=BookLoad::Ready)return false;
    Mount mount(false);if(!mount.ok)return false;
    const unsigned b=bucket(call);if(!verify(*idx,b))return false;
    if(free_slots)*free_slots=kContactStorageCapacity;
    Contact wanted{};wanted.uid=uid;
    std::strcpy(wanted.callsign,call);
    char name[64];path(name,b,bank(*idx,b));File f(name,"rb");
    for(unsigned i=0;i<count(*idx,b);++i){
        Contact c;if(!read_at(f.p,i,&c))return false;
        if(contact_same(c,wanted)){*out=c;*found=true;if(room)*room=true;return true;}
    }
    *found=false;if(room)*room=true;return true;
}
bool flash_book_page(unsigned offset,Contact *out,unsigned limit,unsigned *total,bool recent,uint32_t *generation){
    if((limit&&!out)||!total||limit>ContactBook::capacity)return false;
    std::lock_guard<std::mutex> lock(flash_mutex);
    std::unique_ptr<Index> idx(new(std::nothrow) Index);if(!idx)return false;
    const auto loaded=read_index(idx.get());if(loaded!=BookLoad::Ready)return false;
    Mount mount(false);
    if(!mount.ok||!page_locked(*idx,offset,out,limit,total,recent))return false;
    if(generation)*generation=get32(idx->bytes+4);
    return true;
}
BookLoad flash_book_visit(void *ctx,bool (*visit)(void *,const Contact &),unsigned *total){
    if(!visit||!total)return BookLoad::Unavailable;
    std::lock_guard<std::mutex> lock(flash_mutex);
    std::unique_ptr<Index> idx(new(std::nothrow) Index);if(!idx)return BookLoad::Unavailable;
    const auto loaded=read_index(idx.get());
    if(loaded==BookLoad::Missing){*total=0;return loaded;}
    if(loaded!=BookLoad::Ready)return loaded;
    Mount mount(false);if(!mount.ok||!verify_all(*idx))return BookLoad::Unavailable;
    unsigned all=0;
    for(unsigned b=0;b<kContactBuckets;++b){
        const unsigned n=count(*idx,b);if(!n)continue;
        char name[64];path(name,b,bank(*idx,b));File f(name,"rb");
        uint8_t p[kRecord],header[kHeader];uint32_t crc=0xffffffffu;
        if(!f.p||std::fread(header,1,kHeader,f.p)!=kHeader)return BookLoad::Unavailable;
        crc_add(crc,header,kHeader);
        for(unsigned i=0;i<n;++i){
            Contact c;
            if(std::fread(p,1,kRecord,f.p)!=kRecord||!decode(p,&c)||bucket(c.callsign)!=b||
               !visit(ctx,c))return BookLoad::Unavailable;
            crc_add(crc,p,kRecord);
        }
        if(std::fgetc(f.p)!=EOF||std::ferror(f.p)||~crc!=get32(idx->entry(b)+8))return BookLoad::Unavailable;
        all+=n;
    }
    *total=all;return BookLoad::Ready;
}
}
