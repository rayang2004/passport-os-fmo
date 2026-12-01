#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
namespace fmo {
struct Contact {
    uint32_t uid=0,relay_uid=0,first_seen=0,last_seen=0,receptions=0,last_stream=0;
    char callsign[13]{};
};
struct ContactBook {
    static constexpr unsigned capacity=64;
    Contact contacts[capacity]{};
    unsigned count=0;
    // A bounded working set; the flash book retains entries outside this set.
    bool flash_backed=false;
    mutable bool dirty=false;
    bool needs_trim=false;
    // Called only after decoded PCM was successfully played. This is a heard
    // log, not evidence of a reciprocal or cryptographically signed contact.
    bool heard(uint32_t uid,const char *call,uint32_t relay,uint32_t stream,uint32_t utc);
};
enum class BookLoad { Ready, Missing, Unavailable };
// Unavailable includes corruption: the caller must not overwrite that book.
BookLoad load_contact_book(ContactBook *book);
bool save_contact_book(const ContactBook &book);
// Transfer a failed final save to bounded RAM (one slot per audio caller).
// Retry before admitting another writer; data survives app/worker teardown.
bool finish_contact_book(std::unique_ptr<ContactBook>);
bool retry_contact_book();
unsigned pending_contact_count();
// Reads the full durable book on target, with optional newest-first ordering.
// Pending working-set changes are saved before taking the page snapshot.
bool contact_book_page(const ContactBook &book,unsigned offset,Contact *out,
                       unsigned limit,unsigned *total,bool recent=true);
bool contact_valid(const Contact &contact);
const char *contact_bare_call(const char *call);
bool contact_same(const Contact &a,const Contact &b);
constexpr unsigned kContactBuckets=48,kContactsPerBucket=1000;
constexpr unsigned kContactStorageCapacity=1000;
}
