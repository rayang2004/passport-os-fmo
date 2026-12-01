#pragma once
#include "fmo_stamp.h"
#include <string>
namespace fmo {
struct GalleryEntry {char id[5]{};uint32_t revision=0;bool mine=false,pub=false,ever=false;};
struct GalleryList {
    static constexpr unsigned capacity=128;
    GalleryEntry entries[capacity]{};
    unsigned count=0;
    int find(const char *) const;
};
bool gallery_id_valid(const char *);
bool parse_gallery_ids(const char *,size_t,GalleryList *);
bool gallery_load_list(GalleryList *);
bool gallery_sync(const char *call,std::string *error);
bool gallery_pull(const char *id,std::string *error);
bool gallery_clear();
// One verified image per maintenance turn, at most 24 preferred entries.
bool gallery_prefetch(unsigned *cursor,bool *more,std::string *error);
// Call under the LVGL lock. Returns a verified, read-only LVGL file source;
// native RGB565 and every alpha level are decoded one row at a time.
bool gallery_native_source(const char *id,char path[32]);
// Convert the native 104x104 RGB565+A8 (or A8) into the host's 96x96 I4
// palette, preserving color with 15 quantized colors and a transparent entry.
bool gallery_render(const char *id,uint8_t image[kStampImageBytes]);
}
