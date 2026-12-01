"""Real cloud pair and contact files: full restore, retention and retry."""
import ast
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
fixture = ast.parse(Path(__file__).with_name("test_fmo_book_flash.py").read_text())
constants = {
    node.targets[0].id: ast.literal_eval(node.value)
    for node in fixture.body
    if isinstance(node, ast.Assign) and isinstance(node.value, ast.Constant)
}
source = constants["source"].split("int main(){")[0].replace("HTTP_CONTACT_STATUS", "")
source = source.replace("bool fail_nvs_read=", "bool fail_local_write=false;\nbool fail_nvs_read=")
source = source.replace(
    "if(fail_nvs_write)return -1;",
    'if(fail_nvs_write||(fail_local_write&&!strcmp(key,"book_idx")))return -1;',
)
source += r'''
#include "fmo_cloud_flash.h"
#include "fmo_keyed_flash.h"
namespace fmo {
const char *bare_callsign(const char *call){return contact_bare_call(call);}
bool peer_stamps_visit(const PeerStamps &,void *,bool (*)(void *,const PeerStampEntry &),unsigned *total){
 *total=0;return true;
}
}
void restore(unsigned first,unsigned end){
 std::string text="BK "+std::to_string(end-first+1)+" "+std::to_string(end-first+1)+"\n";
 for(unsigned i=first;i<=end;++i){
  const std::string call=contact(i).callsign;
  text+="Q "+call+" 1800000000 "+std::to_string(now+i)+" 5\n";
  text+="S "+call+" G001 0\n";
 }
 CloudSpool spool;assert(spool.ready());
 for(size_t at=0;at<text.size();at+=37)assert(spool.feed(text.data()+at,std::min(size_t(37),text.size()-at)));
 assert(spool.finish_input()&&spool.commit(false));
 assert(spool.retained_qso_count()==std::min(1000u,end-first+1));
}
int main(){
 // A previous uncapped cloud cache is trimmed before its first history sync.
 std::vector<CloudQso> old[48];
 for(unsigned i=1;i<=1100;++i){
  CloudQso q;strcpy(q.callsign,contact(i).callsign);q.first=now;q.last=now+i;q.count=5;
  old[keyed_bucket(q.callsign)].push_back(q);
 }
 for(auto &rows:old)std::sort(rows.begin(),rows.end(),[](const CloudQso &a,const CloudQso &b){return strcmp(a.callsign,b.callsign)<0;});
 struct Stream {
  std::vector<CloudQso> *rows;bool style;unsigned bucket=0,at=0;
  static bool reset(void *p,unsigned b){auto &s=*static_cast<Stream *>(p);s.bucket=b;s.at=0;return true;}
  static KeyedRead next(void *p,uint8_t *out){
   auto &s=*static_cast<Stream *>(p);const auto &rows=s.rows[s.bucket];
   if(s.at==rows.size())return KeyedRead::End;
   const auto &q=rows[s.at++];memset(out,0,s.style?21:25);memcpy(out,q.callsign,13);
   if(s.style)strcpy(reinterpret_cast<char *>(out+13),"G001");
   else {put32(out+13,q.first);put32(out+17,q.last);put32(out+21,q.count);}
   return KeyedRead::Row;
  }
 } qstream{old,false},sstream{old,true};
 auto valid=[](const uint8_t *){return true;};auto merge=[](uint8_t *,const uint8_t *){};
 const KeyedPair previous{"cloud_pair",{"cloud_q",25,valid,merge},{"cloud_s",21,valid,merge}};
 assert(keyed_save_pair_stream(previous,{&qstream,Stream::reset,Stream::next},{&sstream,Stream::reset,Stream::next}));
 unsigned count=0;assert(cloud_qso_page(0,nullptr,0,&count)==CloudLoad::Ready&&count==1100);
 assert(sync_cloud_contact_book());require_total(1000);
 assert(cloud_qso_page(0,nullptr,0,&count)==CloudLoad::Ready&&count==1000);
 assert(cloud_style_page(0,nullptr,0,&count)==CloudLoad::Ready&&count==1000);
 clean();
 // A real UID retains its identity and stream cursor when cloud summaries
 // are merged; call-only imported records gain a UID only when heard.
 ContactBook local;local.flash_backed=true;local.count=1;local.contacts[0]=contact(1);
 assert(save_contact_book(local));
 restore(1,150);require_total(150);
 Contact c;bool found=false;assert(flash_book_find(1,contact(1).callsign,&c,&found)&&found);
 assert(c.uid==1&&c.last_stream==1001&&c.receptions==5);
 assert(load_contact_book(&local)==BookLoad::Ready);
 unsigned total=0;assert(contact_book_page(local,100,&c,1,&total)&&total==150&&c.uid==0&&!strcmp(c.callsign,contact(50).callsign));
 assert(contact_book_page(local,0,&c,1,&total)&&!strcmp(c.callsign,contact(150).callsign));
 assert(local.heard(150,c.callsign,9,4000,now+150)&&save_contact_book(local));require_total(150);
 restore(1,1001);require_total(1000);
 unsigned q=0,s=0;assert(cloud_qso_page(0,nullptr,0,&q)==CloudLoad::Ready&&q==1000);
 assert(cloud_style_page(0,nullptr,0,&s)==CloudLoad::Ready&&s==1000);
 assert(flash_book_find(0,contact(1).callsign,&c,&found)&&!found);
 assert(load_contact_book(&local)==BookLoad::Ready);
 assert(contact_book_page(local,0,&c,1,&total)&&!strcmp(c.callsign,contact(1001).callsign));
 assert(contact_book_page(local,999,&c,1,&total)&&!strcmp(c.callsign,contact(2).callsign));
 for(unsigned offset=0;offset<1000;offset+=8){
  Contact page[8];assert(contact_book_page(local,offset,page,8,&total)&&total==1000);
  for(unsigned i=0;i<8&&offset+i<1000;++i)assert(!strcmp(page[i].callsign,contact(1001-offset-i).callsign));
 }
 // Cloud publication can succeed while contact synchronization fails. The
 // source survives, failure is reported, and a later sync completes it.
 {
 std::string text="BK 1 0\nQ BG9LATEST 1800000000 1900000000 1\n";
 CloudSpool spool;assert(spool.ready()&&spool.feed(text.data(),text.size())&&spool.finish_input());
 auto before=committed.at("book_idx");
 fail_local_write=true;assert(!spool.commit(false));fail_local_write=false;
 assert(committed.at("book_idx")==before);
 CloudQso cloud;assert(cloud_qso_find("BG9LATEST",&cloud,&found)==CloudLoad::Ready&&found);
 assert(sync_cloud_contact_book());
 assert(load_contact_book(&local)==BookLoad::Ready);
 assert(contact_book_page(local,0,&c,1,&total)&&total==1000&&!strcmp(c.callsign,"BG9LATEST"));
 }
 {
 // Even a reported commit error can publish a new cloud selector. The cache
 // must be invalidated so a subsequent load/sync sees that durable snapshot.
 const std::string text="BK 1 0\nQ BG9AMBIG 1800000000 1900000001 1\n";
 CloudSpool spool;assert(spool.ready()&&spool.feed(text.data(),text.size())&&spool.finish_input());
 auto before=committed.at("book_idx");
 fail_commit=ambiguous_commit=true;assert(!spool.commit(false));fail_commit=ambiguous_commit=false;
 assert(committed.at("book_idx")==before);
 CloudQso cloud;assert(cloud_qso_find("BG9AMBIG",&cloud,&found)==CloudLoad::Ready&&found);
 assert(sync_cloud_contact_book()&&load_contact_book(&local)==BookLoad::Ready);
 assert(contact_book_page(local,0,&c,1,&total)&&total==1000&&!strcmp(c.callsign,"BG9AMBIG"));
 }
 assert(!mount_count);
 puts("FMO cloud/device history: >64 fully paged, newest 1000 retained, UID/cursor preserved, sync failure retried PASS");
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-history-retention-") as td:
    p = Path(td)
    (p / "nvs.h").write_text(constants["header"])
    (p / "test.cc").write_text(source)
    (p / "flash.cc").write_text(
        (root / "components/passport_fmo/src/fmo_book_flash.cc").read_text().replace("/storage/", "./")
    )
    subprocess.run([
        "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-misleading-indentation",
        "-fsanitize=address,undefined", "-g", "-DFMO_BOOK_FLASH", "-DFMO_CLOUD_BOOK_SYNC",
        '-DFMO_KEYED_BASE="."', '-DFMO_CLOUD_BASE="."', "-I" + td,
        "-Icomponents/passport_fmo/src", "-Itests/vendor/cjson", "-Imain",
        str(p / "test.cc"), str(p / "flash.cc"),
        "components/passport_fmo/src/fmo_book.cc", "components/passport_fmo/src/fmo_wire.cc",
        "components/passport_fmo/src/fmo_cloud.cc", "components/passport_fmo/src/fmo_cloud_flash.cc",
        "components/passport_fmo/src/fmo_keyed_flash.cc", "tests/vendor/cjson/cJSON.c",
        "-Wl,--wrap=fwrite,--wrap=fsync,--wrap=fread,--wrap=fopen", "-o", str(p / "test")
    ], cwd=root, check=True)
    subprocess.run([str(p / "test")], cwd=p, check=True)
