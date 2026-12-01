"""Actual foreground cache functions retain cloud history and style precedence."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]


def function(path, signature):
    text = (root / path).read_text()
    start = text.index(signature)
    at = text.index("{", start) + 1
    depth = 1
    while depth:
        depth += (text[at] == "{") - (text[at] == "}")
        at += 1
    return text[start:at]


book = "components/passport_fmo/src/fmo_book.cc"
stamp = "components/passport_fmo/src/fmo_stamp.cc"
production = "\n".join(function(book, signature) for signature in [
    "bool valid_call(", "const char *contact_bare_call(", "bool ContactBook::heard(",
])
production += "\n" + function(stamp, "const char *strip_p_prefix(")
production += "\n" + function(stamp, "const char *PeerStamps::find(")
source = r'''
#define ESP_PLATFORM 1
#include "fmo_cloud_flash.h"
#include "fmo_book_flash.h"
#include "fmo_keyed_flash.h"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <limits>
#include <cstdio>
namespace fmo {
CloudQso archived;PeerStampEntry cloud_style,durable_style;
Contact durable;
bool cloud_available=true,qfound=true,sfound=true,dfound=false,pfound=false,room=true;
unsigned qlookups=0;
CloudLoad cloud_qso_find(const char *,CloudQso *out,bool *found){
 ++qlookups;if(!cloud_available)return CloudLoad::Unavailable;*found=qfound;if(qfound)*out=archived;return CloudLoad::Ready;
}
CloudLoad cloud_style_find(const char *,PeerStampEntry *out,bool *found){
 if(!cloud_available)return CloudLoad::Unavailable;*found=sfound;if(sfound)*out=cloud_style;return CloudLoad::Ready;
}
bool flash_book_find(uint32_t,const char *,Contact *out,bool *found,bool *r,unsigned *slots){
 *found=dfound;if(dfound)*out=durable;if(r)*r=room;if(slots)*slots=272;return true;
}
bool save_contact_book(const ContactBook &){return true;}
bool valid(const uint8_t *){return true;}
void merge(uint8_t *,const uint8_t *){}
extern const KeyedSpec peer_spec{"peer_idx",21,valid,merge};
KeyedLoad keyed_find(const KeyedSpec &,const char *,void *out,bool *found,bool *,unsigned *){
 *found=pfound;if(pfound)memcpy(out,&durable_style,21);return KeyedLoad::Ready;
}
PRODUCTION
}
int main(){
 using namespace fmo;strcpy(archived.callsign,"BG1ABC");archived.first=1790000000;archived.last=1800000020;archived.count=9;
 ContactBook book;book.flash_backed=true;
 assert(book.heard(42,"P-BG1ABC",99,3,1800000030)&&book.count==1);
 auto &c=book.contacts[0];assert(c.uid==42&&c.relay_uid==99&&c.first_seen==1790000000&&c.last_seen==1800000030&&c.receptions==10);
 auto lookups=qlookups;assert(!book.heard(42,"P-BG1ABC",99,3,1800000030)&&qlookups==lookups);
 assert(book.heard(42,"P-BG1ABC",99,4,1800000031)&&c.receptions==11&&qlookups==lookups);
 book={};book.flash_backed=true;qfound=false;
 assert(book.heard(42,"BG1NEW",99,3,1800000030)&&book.contacts[0].receptions==1);
 book={};book.flash_backed=true;cloud_available=false;
 assert(book.heard(42,"BG1ABC",99,3,1800000030)&&book.count==1);
 assert(book.contacts[0].first_seen==1800000030&&book.contacts[0].receptions==1);
 book={};book.flash_backed=true;
 cloud_available=true;qfound=true;room=false;
 assert(book.heard(42,"BG1ABC",99,3,1800000030)&&book.count==1);room=true;
 book={};book.flash_backed=true;
 durable={};strcpy(durable.callsign,"P-BG1ABC");durable.uid=42;durable.relay_uid=99;durable.first_seen=1780000000;
 durable.last_seen=1800000030;durable.receptions=15;durable.last_stream=3;dfound=true;
 lookups=qlookups;assert(!book.heard(42,"P-BG1ABC",99,3,1800000030)&&book.count==0&&qlookups==lookups);
 assert(book.heard(42,"P-BG1ABC",99,4,1800000031)&&book.contacts[0].receptions==16&&book.contacts[0].first_seen==1780000000);
 PeerStamps styles;styles.flash_backed=true;
 strcpy(cloud_style.callsign,"BG1ABC");strcpy(cloud_style.style_id,"C001");
 strcpy(durable_style.callsign,"BG1ABC");strcpy(durable_style.style_id,"G002");
 assert(!strcmp(styles.find("P-BG1ABC"),"C001"));
 pfound=true;assert(!strcmp(styles.find("BG1ABC"),"G002"));
 styles.count=1;strcpy(styles.entries[0].callsign,"BG1ABC");strcpy(styles.entries[0].style_id,"G003");
 assert(!strcmp(styles.find("P-BG1ABC"),"G003"));
 styles.count=0;pfound=false;sfound=false;assert(!styles.find("BG1ABC"));
 sfound=true;cloud_available=false;assert(!styles.find("BG1ABC"));
 puts("FMO actual cold cloud UID binding/replay/time/count/local style precedence PASS");
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-cloud-bind-") as td:
    p = Path(td)
    (p / "test.cc").write_text(source.replace("PRODUCTION", production))
    subprocess.run([
        "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-misleading-indentation",
        "-fsanitize=address,undefined", "-g", "-Icomponents/passport_fmo/src",
        str(p / "test.cc"), "-o", str(p / "test"),
    ], cwd=root, check=True)
    subprocess.run([str(p / "test")], cwd=p, check=True)
