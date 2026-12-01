#pragma once
#include <cstddef>
#include <cstdint>
namespace fmo {
// Callsign-keyed, sorted flash buckets. The first 13 bytes are a terminated
// callsign. Transactions stage all buckets before one NVS selector commit.
constexpr unsigned kKeyedBuckets=48,kKeyedBucketCapacity=272;
constexpr unsigned kKeyedCapacity=kKeyedBuckets*kKeyedBucketCapacity;
struct KeyedSpec {
    const char *name; // NVS key and filename component, <= 12 bytes
    unsigned width; // 13..40 bytes
    bool (*valid)(const uint8_t *);
    void (*merge)(uint8_t *existing,const uint8_t *incoming);
    unsigned bucket_capacity=kKeyedBucketCapacity;
};
enum class KeyedLoad {Missing,Ready,Unavailable};
KeyedLoad keyed_page(const KeyedSpec &,unsigned offset,void *rows,
                     unsigned limit,unsigned *total);
KeyedLoad keyed_find(const KeyedSpec &,const char *call,void *row,
                     bool *found,bool *room=nullptr,unsigned *free_slots=nullptr);
KeyedLoad keyed_visit(const KeyedSpec &,void *context,
                      bool (*visit)(void *,const uint8_t *),unsigned *total);
// No durable data changes before commit. Invalid input, I/O failure, or a full
// bucket aborts the whole batch without evicting another callsign.
bool keyed_save(const KeyedSpec &,const void *rows,unsigned count);
enum class KeyedRead {Row,End,Error};
// Replayable input, sorted strictly by callsign within each hash bucket.
// reset selects a bucket; next copies one width-byte row. Each bucket is read
// twice and must return identical bytes. Callbacks must not call keyed APIs:
// prepare their input before starting this transaction.
struct KeyedStream {
    void *context;
    bool (*reset)(void *,unsigned bucket);
    KeyedRead (*next)(void *,uint8_t *row);
    // Complete replacement snapshot, already merged with existing records.
    bool replace=false;
};
unsigned keyed_bucket(const char *callsign);
// Bounded RAM regardless of input size; one selector publishes every bucket.
// Any input/I/O/capacity error aborts the entire stream. A replacement stream
// may omit old keys, but they remain selected until its single commit succeeds.
bool keyed_save_stream(const KeyedSpec &,const KeyedStream &);
// Two independently keyed stores published by one selector. Each retains its
// own bucket capacity, so disjoint keys do not compete for space. Store names
// must be distinct from the selector and exclusively owned by this pair;
// never access these stores through the single-store APIs.
struct KeyedPair {
    const char *name;
    KeyedSpec first,second;
};
bool keyed_save_pair_stream(const KeyedPair &,const KeyedStream &first,
                            const KeyedStream &second);
KeyedLoad keyed_pair_page(const KeyedPair &,bool second,unsigned offset,
                          void *rows,unsigned limit,unsigned *total);
KeyedLoad keyed_pair_find(const KeyedPair &,bool second,const char *call,
                          void *row,bool *found);
// Verify the selected store once, then visit every row under the same selector
// and lock. Callbacks must not call keyed APIs. A false callback aborts the
// visit; consumers must discard any staged output on Unavailable.
KeyedLoad keyed_pair_visit(const KeyedPair &,bool second,void *context,
                           bool (*visit)(void *,const uint8_t *),unsigned *total);
}
