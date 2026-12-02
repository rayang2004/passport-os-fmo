#include "fmo_cloud_book.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstring>

namespace fmo {
namespace {
bool number(std::string_view text,uint32_t &value){
    const auto end=text.data()+text.size();
    const auto result=std::from_chars(text.data(),end,value);
    return result.ec==std::errc{}&&result.ptr==end;
}
bool call_field(std::string_view text,char (&out)[13]){
    if(text.size()<2||text.size()>12)return false;
    for(char c:text)if(!((c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='/'))return false;
    std::memcpy(out,text.data(),text.size());
    out[text.size()]=0;
    return true;
}
}
const Contact *CloudBook::contact(const char *call) const{
    for(unsigned i=0;i<count_;++i)if(!std::strcmp(contacts_[i].callsign,call))return &contacts_[i];
    return nullptr;
}
const PeerStampEntry *CloudBook::style(const char *call) const{
    for(unsigned i=0;i<style_count_;++i)if(!std::strcmp(styles_[i].callsign,call))return &styles_[i];
    return nullptr;
}
bool CloudBook::read_line(std::string_view text){
    if(!text.empty()&&text.back()=='\r')text.remove_suffix(1);
    std::array<std::string_view,5> fields{};
    unsigned count=0;
    for(;;){
        const auto pos=text.find(' ');
        const auto field=text.substr(0,pos);
        if(field.empty()||count==fields.size())return false;
        fields[count++]=field;
        if(pos==text.npos)break;
        text.remove_prefix(pos+1);
    }
    if(!header_){
        uint32_t contacts=0,styles=0;
        if(count!=3||fields[0]!="BK"||!number(fields[1],contacts)||!number(fields[2],styles)||
           contacts>capacity||styles>capacity)return false;
        expected_=contacts;expected_styles_=styles;header_=true;return true;
    }
    if(fields[0]=="Q"&&count==5&&count_<expected_){
        Contact row;
        if(!call_field(fields[1],row.callsign)||contact(row.callsign)||
           !number(fields[2],row.first_seen)||row.first_seen<1700000000||
           !number(fields[3],row.last_seen)||row.last_seen<row.first_seen||
           !number(fields[4],row.receptions)||!row.receptions)return false;
        contacts_[count_++]=row;
        return true;
    }
    if(fields[0]=="S"&&count==4&&style_count_<expected_styles_){
        PeerStampEntry row;uint32_t updated=0;
        if(!call_field(fields[1],row.callsign)||style(row.callsign)||fields[2].size()>=sizeof(row.style_id)||
           !number(fields[3],updated))return false;
        std::memcpy(row.style_id,fields[2].data(),fields[2].size());
        if(!stamp_style_valid(row.style_id))return false;
        styles_[style_count_++]=row;
        return true;
    }
    return false;
}
bool CloudBook::complete() const{
    return header_&&count_==expected_&&style_count_==expected_styles_;
}
bool CloudBook::merge(const ContactBook &contacts,const PeerStamps &styles){
    for(unsigned i=0;i<contacts.count;++i){
        const auto &entry=contacts.contacts[i];
        if(auto *existing=const_cast<Contact *>(contact(entry.callsign))){
            existing->first_seen=std::min(existing->first_seen,entry.first_seen);
            existing->last_seen=std::max(existing->last_seen,entry.last_seen);
            existing->receptions=std::max(existing->receptions,entry.receptions);
        }else{
            if(count_==capacity)return false;
            contacts_[count_++]=entry;
        }
    }
    for(unsigned i=0;i<styles.count;++i){
        const auto &entry=styles.entries[i];
        if(auto *existing=const_cast<PeerStampEntry *>(style(entry.callsign))){
            *existing=entry;
        }else{
            if(style_count_==capacity)return false;
            styles_[style_count_++]=entry;
        }
    }
    return true;
}
bool CloudBook::covers(const Contact &entry) const{
    const auto *row=contact(entry.callsign);
    return row&&row->first_seen<=entry.first_seen&&row->last_seen>=entry.last_seen&&row->receptions>=entry.receptions;
}
bool CloudBook::covers(const PeerStampEntry &entry) const{
    const auto *row=style(entry.callsign);
    return row&&!std::strcmp(row->style_id,entry.style_id);
}
bool CloudBook::covers(const ContactBook &contacts,const PeerStamps &styles) const{
    return std::all_of(contacts.contacts,contacts.contacts+contacts.count,[&](const auto &r){return covers(r);})&&
           std::all_of(styles.entries,styles.entries+styles.count,[&](const auto &r){return covers(r);});
}
bool CloudBook::covers(const CloudBook &expected) const{
    return std::all_of(expected.contacts_,expected.contacts_+expected.count_,[&](const auto &r){return covers(r);})&&
           std::all_of(expected.styles_,expected.styles_+expected.style_count_,[&](const auto &r){return covers(r);});
}
bool CloudBook::write_json(Write write,void *context) const{
    auto emit=[&](std::string_view chunk){return write(context,chunk);};
    char line[96];
    if(!emit("{\"v\":1,\"qso\":["))return false;
    for(unsigned i=0;i<count_;++i){
        const auto &c=contacts_[i];
        const int size=std::snprintf(line,sizeof(line),"%s{\"c\":\"%s\",\"f\":%lu,\"l\":%lu,\"n\":%lu}",
                                     i?",":"",c.callsign,static_cast<unsigned long>(c.first_seen),
                                     static_cast<unsigned long>(c.last_seen),static_cast<unsigned long>(c.receptions));
        if(size<0||static_cast<size_t>(size)>=sizeof(line)||!emit({line,static_cast<size_t>(size)}))return false;
    }
    if(!emit("],\"style\":["))return false;
    for(unsigned i=0;i<style_count_;++i){
        const auto &s=styles_[i];
        const int size=std::snprintf(line,sizeof(line),"%s{\"c\":\"%s\",\"id\":\"%s\"}",i?",":"",s.callsign,s.style_id);
        if(size<0||static_cast<size_t>(size)>=sizeof(line)||!emit({line,static_cast<size_t>(size)}))return false;
    }
    return emit("]}");
}
}
