#pragma once
#include "fmo_cloud.h"
#include <memory>
namespace fmo {
// A single lease serializes snapshot/restore staging. Input is consumed in
// network-sized chunks; only one hash bucket is materialized after TLS closes.
class CloudSpool {
public:
    CloudSpool();
    ~CloudSpool();
    bool ready() const;
    bool feed(const char *,size_t);
    bool finish_input();
    unsigned qso_count() const;
    unsigned style_count() const;
    unsigned retained_qso_count() const;
    unsigned retained_style_count() const;
    // Local pages are read before the keyed transaction begins. Both cloud
    // stores publish together; failure never reports partial success.
    bool commit(bool include_local=true);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
CloudLoad cloud_qso_page(unsigned offset,CloudQso *,unsigned limit,unsigned *total);
CloudLoad cloud_style_page(unsigned offset,PeerStampEntry *,unsigned limit,unsigned *total);
CloudLoad cloud_qso_find(const char *,CloudQso *,bool *found);
CloudLoad cloud_style_find(const char *,PeerStampEntry *,bool *found);
// Full sequential view with one selector/verification per store. Callbacks
// must not call cloud/keyed APIs; discard staged output if the visit fails.
CloudLoad cloud_qso_visit(void *,bool (*)(void *,const CloudQso &),unsigned *total);
CloudLoad cloud_style_visit(void *,bool (*)(void *,const PeerStampEntry &),unsigned *total);
// Bounded view for the foreground working set; durable pages/find retain all
// records. This is not a full snapshot/export interface.
CloudLoad load_cloud_working(CloudArchive *);
// Merge every durable cloud contact into the bounded device history. Retried
// after reboot or a failed merge; cloud-only contacts carry no invented UID.
bool sync_cloud_contact_book();
bool cloud_contact_sync_pending();
}
