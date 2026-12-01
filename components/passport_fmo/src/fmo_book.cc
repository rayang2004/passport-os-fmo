#include "fmo_book.h"
#include "fmo_wire.h"
#ifdef ESP_PLATFORM
#include "fmo_cloud_flash.h"
#endif
#if defined(ESP_PLATFORM) || defined(FMO_BOOK_FLASH)
#include "fmo_book_flash.h"
#endif
#include "nvs.h"
#include <cstring>
#include <mutex>
#include <vector>
#include <algorithm>
#include <limits>
namespace fmo {
namespace {
std::mutex book_mutex;
std::mutex pending_mutex;
std::unique_ptr<ContactBook> pending_books[2];
constexpr size_t kHeader=12,kRecord=40;
constexpr uint32_t kMagic=0x31424d46; // FMB1; explicit little-endian storage.
uint32_t get32(const uint8_t *p){return uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;}
void put32(uint8_t *p,uint32_t n){for(unsigned i=0;i<4;++i)p[i]=n>>(8*i);}
bool valid_call(const char *call){
    if(!call)return false;
    const size_t n=strnlen(call,13);if(n<2||n>12)return false;
    for(size_t i=0;i<n;++i)if(!((call[i]>='A'&&call[i]<='Z')||(call[i]>='0'&&call[i]<='9')||call[i]=='/'||call[i]=='-'))return false;
    return true;
}
}
bool contact_valid(const Contact &c){return ((c.uid&&c.relay_uid)||(!c.uid&&!c.relay_uid&&!c.last_stream))&&c.receptions&&c.first_seen>=1700000000&&c.last_seen>=c.first_seen&&!c.callsign[12]&&valid_call(c.callsign);}
const char *contact_bare_call(const char *call){return call&&call[0]=='P'&&call[1]=='-'?call+2:call;}
bool contact_same(const Contact &a,const Contact &b){
    return (a.uid==b.uid&&!std::strcmp(a.callsign,b.callsign))||
        ((!a.uid||!b.uid)&&!std::strcmp(contact_bare_call(a.callsign),contact_bare_call(b.callsign)));
}
bool ContactBook::heard(uint32_t uid,const char *call,uint32_t relay,uint32_t stream,uint32_t utc){
    if(!uid||!relay||utc<1700000000||!valid_call(call)||count>capacity)return false;
    unsigned slot=0;for(;slot<count;++slot)if((contacts[slot].uid==uid&&!std::strcmp(contacts[slot].callsign,call))||
        (!contacts[slot].uid&&!std::strcmp(contact_bare_call(contacts[slot].callsign),contact_bare_call(call))))break;
    Contact cold{};bool found=false;
#if defined(ESP_PLATFORM) || defined(FMO_BOOK_FLASH)
    if(slot==count&&flash_backed){
        if(!flash_book_find(uid,call,&cold,&found))return false;
    }
#endif
#ifdef ESP_PLATFORM
    CloudQso cloud;bool cloud_found=false;
    if(slot==count&&!found&&
       cloud_qso_find(contact_bare_call(call),&cloud,&cloud_found)==CloudLoad::Unavailable)cloud_found=false;
#endif
    if(slot==count&&found){
        // Check the durable replay cursor before flushing or evicting a cache
        // entry. A contact outside the working set is still the same contact.
        if(cold.uid){
            const uint32_t delta=stream-cold.last_stream;
            if(utc<cold.last_seen||!delta||
               (delta>=0x80000000u&&utc-cold.last_seen<=24u*86400))return false;
        }
    }
    if(slot==count){
        // Flush the cache before replacing its oldest slot. Durable retention
        // keeps the newest 1000 contacts independently of this 64-row cache.
        if(count==capacity){
#if defined(ESP_PLATFORM) || defined(FMO_BOOK_FLASH)
            if(!flash_backed||!save_contact_book(*this))return false;
            if(!found&&!flash_book_find(uid,call,&cold,&found))return false;
            slot=0;for(unsigned i=1;i<count;++i)if(contacts[i].last_seen<contacts[slot].last_seen)slot=i;
#else
            return false;
#endif
        }else ++count;
        auto &c=contacts[slot];c=cold;
        if(!found){
            c.uid=uid;std::strcpy(c.callsign,call);c.first_seen=utc;
#ifdef ESP_PLATFORM
            if(cloud_found){c.first_seen=std::min(utc,cloud.first);c.last_seen=cloud.last;c.receptions=cloud.count;}
#endif
        }
    }else if(contacts[slot].uid) {
        const auto &c=contacts[slot];const uint32_t delta=stream-c.last_stream;
        if(utc<c.last_seen||!delta)return false;
        // Suppress retransmitted/older streams, including across a reboot.
        // AIRP UTC milliseconds wrap every 49.7 days; an absence exceeding
        // 24 days makes that ordering ambiguous, so accept the next stream.
        if(delta>=0x80000000u&&utc-c.last_seen<=24u*86400)return false;
    }
    auto &c=contacts[slot];if(!c.uid)std::strcpy(c.callsign,call);c.uid=uid;c.last_seen=std::max(c.last_seen,utc);c.relay_uid=relay;c.last_stream=stream;
    if(c.receptions<std::numeric_limits<uint32_t>::max())++c.receptions;
    dirty=true;return true;
}
BookLoad load_legacy_contact_book(ContactBook *book){
    if(!book)return BookLoad::Unavailable;
    std::lock_guard<std::mutex> guard(book_mutex);nvs_handle_t h;
    auto e=nvs_open("fmo_os",NVS_READONLY,&h);
    if(e==ESP_ERR_NVS_NOT_FOUND){*book={};return BookLoad::Missing;}
    if(e!=ESP_OK)return BookLoad::Unavailable;
    size_t n=0;e=nvs_get_blob(h,"heard_v1",nullptr,&n);
    if(e==ESP_ERR_NVS_NOT_FOUND){nvs_close(h);*book={};return BookLoad::Missing;}
    if(e!=ESP_OK||n<kHeader||n>kHeader+ContactBook::capacity*kRecord){nvs_close(h);return BookLoad::Unavailable;}
    std::vector<uint8_t> bytes(n);const size_t expected=n;e=nvs_get_blob(h,"heard_v1",bytes.data(),&n);nvs_close(h);
    if(e!=ESP_OK||n!=expected||get32(bytes.data())!=kMagic)return BookLoad::Unavailable;
    const unsigned count=get32(bytes.data()+4);
    if(count>ContactBook::capacity||n!=kHeader+count*kRecord||get32(bytes.data()+8)!=crc32(bytes.data()+kHeader,n-kHeader))return BookLoad::Unavailable;
    // Validate everything before replacing the caller's state.
    for(unsigned i=0;i<count;++i){const auto *p=bytes.data()+kHeader+i*kRecord;Contact c{};
        c.uid=get32(p);c.relay_uid=get32(p+4);c.first_seen=get32(p+8);c.last_seen=get32(p+12);c.receptions=get32(p+16);c.last_stream=get32(p+20);std::memcpy(c.callsign,p+24,13);
        if(!contact_valid(c)||p[37]||p[38]||p[39])return BookLoad::Unavailable;
        for(unsigned j=0;j<i;++j){const auto *previous=bytes.data()+kHeader+j*kRecord;if(get32(previous)==c.uid&&!std::strcmp(reinterpret_cast<const char *>(previous+24),c.callsign))return BookLoad::Unavailable;}
    }
    *book={};book->count=count;
    for(unsigned i=0;i<count;++i){const auto *p=bytes.data()+kHeader+i*kRecord;auto &c=book->contacts[i];
        c.uid=get32(p);c.relay_uid=get32(p+4);c.first_seen=get32(p+8);c.last_seen=get32(p+12);c.receptions=get32(p+16);c.last_stream=get32(p+20);std::memcpy(c.callsign,p+24,13);
    }return BookLoad::Ready;
}
bool save_legacy_contact_book(const ContactBook &book){
    if(book.count>ContactBook::capacity)return false;
    std::vector<uint8_t> bytes(kHeader+book.count*kRecord,0);put32(bytes.data(),kMagic);put32(bytes.data()+4,book.count);
    for(unsigned i=0;i<book.count;++i){const auto &c=book.contacts[i];if(!contact_valid(c))return false;auto *p=bytes.data()+kHeader+i*kRecord;
        for(unsigned j=0;j<i;++j)if(book.contacts[j].uid==c.uid&&!std::strcmp(book.contacts[j].callsign,c.callsign))return false;
        put32(p,c.uid);put32(p+4,c.relay_uid);put32(p+8,c.first_seen);put32(p+12,c.last_seen);put32(p+16,c.receptions);put32(p+20,c.last_stream);std::memcpy(p+24,c.callsign,std::strlen(c.callsign));
    }
    put32(bytes.data()+8,crc32(bytes.data()+kHeader,bytes.size()-kHeader));
    std::lock_guard<std::mutex> guard(book_mutex);nvs_handle_t h;if(nvs_open("fmo_os",NVS_READWRITE,&h)!=ESP_OK)return false;
    auto e=nvs_set_blob(h,"heard_v1",bytes.data(),bytes.size());if(e==ESP_OK)e=nvs_commit(h);nvs_close(h);return e==ESP_OK;
}
BookLoad load_contact_book(ContactBook *book){
    if(!retry_contact_book())return BookLoad::Unavailable;
#if defined(ESP_PLATFORM) || defined(FMO_BOOK_FLASH)
    const auto flash=flash_book_load(book);
    if(flash==BookLoad::Unavailable)return flash;
    const auto loaded=flash==BookLoad::Missing?load_legacy_contact_book(book):flash;
    if(loaded==BookLoad::Unavailable)return loaded;
    if(book)book->flash_backed=true;
    if(book&&book->needs_trim&&!flash_book_save(*book))return BookLoad::Unavailable;
    return loaded;
#else
    return load_legacy_contact_book(book);
#endif
}
bool save_contact_book(const ContactBook &book){
#if defined(ESP_PLATFORM) || defined(FMO_BOOK_FLASH)
    const bool saved=flash_book_save(book);
#else
    const bool saved=save_legacy_contact_book(book);
#endif
    if(saved)book.dirty=false;
    return saved;
}
bool retry_contact_book(){
    std::lock_guard<std::mutex> lock(pending_mutex);
    for(auto &book:pending_books){
        if(!book)continue;
        if(!save_contact_book(*book))return false;
        book.reset();
    }
    return true;
}
unsigned pending_contact_count(){
    std::lock_guard<std::mutex> lock(pending_mutex);
    unsigned count=0;
    for(const auto &book:pending_books)if(book)count+=book->count;
    return count;
}
bool finish_contact_book(std::unique_ptr<ContactBook> book){
    if(!book)return true;
    // Retry transient driver errors before retaining ownership, without sleeps.
    for(unsigned i=0;i<3;++i)if(save_contact_book(*book))return true;
    std::lock_guard<std::mutex> lock(pending_mutex);
    // Only foreground and sentinel call this API. Once either retains data,
    // load_contact_book gates further writers until both slots are flushed.
    for(auto &pending:pending_books)if(!pending){pending=std::move(book);return false;}
    return false;
}
bool contact_book_page(const ContactBook &book,unsigned offset,Contact *out,unsigned limit,unsigned *total,bool recent){
    if(book.count>book.capacity||(limit&&!out)||!total||limit>book.capacity)return false;
#if defined(ESP_PLATFORM) || defined(FMO_BOOK_FLASH)
    if(book.flash_backed){
        if(book.dirty&&!save_contact_book(book))return false;
        return flash_book_page(offset,out,limit,total,recent);
    }
#endif
    unsigned order[ContactBook::capacity];
    for(unsigned i=0;i<book.count;++i)order[i]=i;
    if(recent)std::sort(order,order+book.count,[&](unsigned a,unsigned b){return book.contacts[a].last_seen>book.contacts[b].last_seen;});
    const unsigned n=offset<book.count?std::min(limit,book.count-offset):0;
    for(unsigned i=0;i<n;++i)out[i]=book.contacts[order[offset+i]];
    *total=book.count;return true;
}
}
