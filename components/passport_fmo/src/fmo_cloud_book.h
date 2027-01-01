#pragma once
#include "fmo_book.h"
#include "fmo_stamp.h"
#include <cstdint>
#include <string_view>

namespace fmo {
class CloudBook {
public:
    static constexpr unsigned capacity=128;
    bool read_line(std::string_view line);
    bool complete() const;
    bool merge(const ContactBook &contacts,const PeerStamps &styles);
    bool covers(const ContactBook &contacts,const PeerStamps &styles) const;
    bool covers(const CloudBook &expected) const;
    using Write=bool (*)(void *,std::string_view);
    bool write_json(Write write,void *context) const;

private:
    Contact contacts_[capacity]{};
    PeerStampEntry styles_[capacity]{};
    unsigned count_=0,style_count_=0,expected_=0,expected_styles_=0;
    bool header_=false;
    const Contact *contact(const char *call) const;
    const PeerStampEntry *style(const char *call) const;
    bool covers(const Contact &entry) const;
    bool covers(const PeerStampEntry &entry) const;
};
}
