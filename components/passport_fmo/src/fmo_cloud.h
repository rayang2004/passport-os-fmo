#pragma once
#include "fmo_book.h"
#include "fmo_stamp.h"
#include <cstddef>
#include <string>
namespace fmo {
// Cloud records are callsign summaries; they do not establish a voice UID.
struct CloudQso {char callsign[13]{};uint32_t first=0,last=0,count=0;};
struct CloudArchive {
    static constexpr unsigned capacity=64;
    CloudQso qso[capacity]{};
    PeerStamps styles{};
    unsigned count=0;
};
enum class CloudLoad {Missing,Ready,Unavailable};
bool cloud_call_valid(const char *);
bool parse_cloud_restore(const char *,size_t,CloudArchive *,std::string *);
bool merge_cloud_archive(const CloudArchive &,CloudArchive *,unsigned *skipped);
void merge_cloud_book(const CloudArchive &,ContactBook *);
void merge_cloud_styles(const CloudArchive &,PeerStamps *);
CloudLoad load_cloud_archive(CloudArchive *);
bool save_cloud_archive(const CloudArchive &);
}
