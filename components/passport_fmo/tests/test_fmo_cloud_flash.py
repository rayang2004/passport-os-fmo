"""Run streaming cloud restore against actual codec, spool and paired flash."""
import ast
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
fixture = ast.parse(Path(__file__).with_name("test_fmo_keyed_stream.py").read_text())
constants = {
    node.targets[0].id: ast.literal_eval(node.value)
    for node in fixture.body
    if isinstance(node, ast.Assign) and isinstance(node.value, ast.Constant)
}


def function(path, signature):
    text = (root / path).read_text()
    start = text.index(signature)
    at = text.index("{", start) + 1
    depth = 1
    while depth:
        depth += (text[at] == "{") - (text[at] == "}")
        at += 1
    return text[start:at]


production = "\nnamespace fmo {\n" + function(
    "components/passport_fmo/src/fmo_stamp.cc", "bool stamp_style_valid("
) + "\n" + function(
    "components/passport_fmo/src/fmo_aprs.cc", "const char *bare_callsign("
) + "\n}\n"
source = constants["source"].split("int main(){")[0]
source = source.replace("assert(n<=4096)", "assert(n<=8192)")
source = source.replace("assert(!mounts);++mounts", "++mounts")
source = source.replace(
    'extern "C" size_t __wrap_fwrite(const void *p,size_t s,size_t n,FILE *f){',
    '''unsigned corrupt_write_at=0;
extern "C" size_t __wrap_fwrite(const void *p,size_t s,size_t n,FILE *f){''',
).replace(
    'return 0;}return __real_fwrite(p,s,n,f);',
    '''return 0;}
 if(writes==corrupt_write_at&&s*n==27){
  uint8_t damaged[27];memcpy(damaged,p,27);damaged[15]^=1;
  return __real_fwrite(damaged,s,n,f);
 }return __real_fwrite(p,s,n,f);''',
)
source = source.replace(
    'extern "C" size_t __wrap_fread(void *p,size_t s,size_t n,FILE *f){return fail_read?0:__real_fread(p,s,n,f);}',
    '''size_t read_bytes=0;unsigned reads=0,fail_read_at=0;
extern "C" size_t __wrap_fread(void *p,size_t s,size_t n,FILE *f){
 ++reads;if(fail_read||reads==fail_read_at)return 0;
 auto got=__real_fread(p,s,n,f);read_bytes+=got*s;return got;
}''',
)
source += r'''
#include "fmo_cloud_flash.h"
#include "fmo_book_flash.h"
#include <random>
std::vector<Contact> local_book;
std::vector<PeerStampEntry> local_styles;
bool local_fail=false;
namespace fmo {
BookLoad flash_book_load(ContactBook *out){*out={};return local_fail?BookLoad::Unavailable:BookLoad::Ready;}
BookLoad load_legacy_contact_book(ContactBook *out){*out={};return BookLoad::Missing;}
BookLoad flash_book_visit(void *ctx,bool (*visit)(void *,const Contact &),unsigned *total){
 if(local_fail)return BookLoad::Unavailable;
 for(const auto &c:local_book)if(!visit(ctx,c))return BookLoad::Unavailable;
 *total=local_book.size();return BookLoad::Ready;
}
const char *PeerStamps::find(const char *call)const{
 for(unsigned i=0;i<count;++i)if(!strcmp(call,entries[i].callsign))return entries[i].style_id;return nullptr;
}
bool PeerStamps::remember(const char *call,const char *id){
 if(count==capacity)return false;strcpy(entries[count].callsign,call);strcpy(entries[count++].style_id,id);return true;
}
bool flash_book_page(unsigned offset,Contact *rows,unsigned limit,unsigned *total,bool recent){
 assert(!recent);if(local_fail)return false;*total=local_book.size();
 if(offset<*total)for(unsigned i=0;i<std::min(limit,*total-offset);++i)rows[i]=local_book[offset+i];return true;
}
StampLoad load_peer_stamps(PeerStamps *out){*out={};return local_fail?StampLoad::Unavailable:StampLoad::Ready;}
bool peer_stamps_page(const PeerStamps &,unsigned offset,PeerStampEntry *rows,unsigned limit,unsigned *total){
 *total=local_styles.size();if(offset<*total)for(unsigned i=0;i<std::min(limit,*total-offset);++i)rows[i]=local_styles[offset+i];return !local_fail;
}
bool peer_stamps_visit(const PeerStamps &,void *ctx,bool (*visit)(void *,const PeerStampEntry &),unsigned *total){
 if(local_fail)return false;
 for(const auto &s:local_styles)if(!visit(ctx,s))return false;
 *total=local_styles.size();return true;
}
}
PRODUCTION
bool restore(const std::string &text,bool locals=true,unsigned chunk=17){
 CloudSpool spool;if(!spool.ready())return false;
 for(size_t i=0;i<text.size();i+=chunk)if(!spool.feed(text.data()+i,std::min<size_t>(chunk,text.size()-i)))return false;
 if(!spool.finish_input())return false;
 return spool.commit(locals);
}
std::string backup(const Input &q,const Input &s){
 unsigned nq=0,ns=0;for(unsigned b=0;b<48;++b){nq+=q.buckets[b].size();ns+=s.buckets[b].size();}
 std::string text="BK "+std::to_string(nq)+" "+std::to_string(ns)+"\r\n";
 // Deliberately reverse each bucket; source order is not a sorting contract.
 for(unsigned b=0;b<48;++b){
  for(auto i=q.buckets[b].rbegin();i!=q.buckets[b].rend();++i)
   text+="Q "+std::string((char*)i->data())+" 1800000000 1800000010 5\r\n";
  for(auto i=s.buckets[b].rbegin();i!=s.buckets[b].rend();++i)
   text+="S "+std::string((char*)i->data())+" C001 42\r\n";
 }
 return text;
}
void fill(Input &input,const char *prefix,unsigned capacity){
 unsigned added=0;for(unsigned i=0;added<48*capacity;++i){
  Row r{};snprintf((char*)r.data(),13,"%s%u",prefix,i);r[13]=3;auto b=keyed_bucket((char*)r.data());
  if(input.buckets[b].size()<capacity){input.buckets[b].push_back(r);++added;}
 }input.sort();
}
unsigned cloud_total(bool style){
 unsigned n=0;assert((style?cloud_style_page(0,nullptr,0,&n):cloud_qso_page(0,nullptr,0,&n))==CloudLoad::Ready);return n;
}
int main(){
 unsigned n=999;assert(cloud_qso_page(0,nullptr,0,&n)==CloudLoad::Missing&&n==0);
 // Read-only legacy migration, with live local style winning over old cloud.
 CloudArchive legacy;legacy.count=legacy.styles.count=1;
 strcpy(legacy.qso[0].callsign,"BG1LEG");legacy.qso[0].first=legacy.qso[0].last=1800000000;legacy.qso[0].count=8;
 strcpy(legacy.styles.entries[0].callsign,"BG1LEG");strcpy(legacy.styles.entries[0].style_id,"G001");
 assert(save_cloud_archive(legacy));auto legacy_bytes=data.at("cloud_v1");
 CloudQso result;bool found=false;assert(cloud_qso_find("BG1LEG",&result,&found)==CloudLoad::Ready&&found&&result.count==8);
 PeerStampEntry local{};strcpy(local.callsign,"BG1LEG");strcpy(local.style_id,"G002");local_styles.push_back(local);
 assert(restore("BK 1 1\nQ BG1LEG 1790000000 1800000020 3\nS BG1LEG C001 0\n"));
 assert(data.at("cloud_v1")==legacy_bytes&&cloud_total(false)==1&&cloud_total(true)==1);
 assert(cloud_qso_find("BG1LEG",&result,&found)==CloudLoad::Ready&&found&&result.first==1790000000&&result.last==1800000020&&result.count==8);
 PeerStampEntry style;
 assert(cloud_style_find("BG1LEG",&style,&found)==CloudLoad::Ready&&found&&!strcmp(style.style_id,"G002"));
 local_styles.clear();
 Input q,s;fill(q,"BG8Q",8);fill(s,"BG8T",8);auto text=backup(q,s);
 assert(text.size()>16384);
 guard=true;assert(restore(text,false));guard=false;
 assert(cloud_total(false)==385&&cloud_total(true)==385);
 auto selected=data.at("cloud_pair");auto committed=commits;
 auto unchanged=[&](){assert(data.at("cloud_pair")==selected);assert(cloud_total(false)==385&&cloud_total(true)==385);};
 assert(restore(text,false,1)&&commits==committed);unchanged();
 // Relocation failures happen after successful ingestion and existing-style
 // staging. Neither store may publish a partial rearrangement.
 for(unsigned fault:{1u,10u,200u}){
  CloudSpool spool;assert(spool.ready()&&spool.feed(text.data(),text.size())&&spool.finish_input());
  writes=0;fail_write_at=385+fault;assert(!spool.commit(false));fail_write_at=0;unchanged();
 }
 {
  CloudSpool spool;assert(spool.ready()&&spool.feed(text.data(),text.size())&&spool.finish_input());
  writes=0;corrupt_write_at=386;assert(!spool.commit(false));corrupt_write_at=0;unchanged();
 }
 {
  CloudSpool spool;assert(spool.ready()&&spool.feed(text.data(),text.size())&&spool.finish_input());
  FILE *f=fopen("./fmo-cloud-stage.bin","r+b");assert(f);
  assert(!fseek(f,15,SEEK_SET));int c=fgetc(f);assert(c!=EOF);
  assert(!fseek(f,15,SEEK_SET)&&fputc(c^1,f)!=EOF&&!fclose(f));
  assert(!spool.commit(false));unchanged();
 }
 {
  CloudSpool spool;assert(spool.ready()&&spool.feed(text.data(),text.size())&&spool.finish_input());
  reads=0;fail_read_at=2000;assert(!spool.commit(false));fail_read_at=0;unchanged();
 }
 for(const std::string bad:{
  "BK 2 0\nQ BG1ABC 1800000000 1800000001 1\n",
  "BK 2 0\nQ BG1ABC 1800000000 1800000001 1\nQ P-BG1ABC 1800000000 1800000001 1\n",
  "BK 0 2\nS BG1ABC C001 0\nS BG1ABC C001 0\n",
  "BK 0 0\nX junk\n", "BK 13057 0\n", "BK 1 0\nQ BG1ABC 1800000000 1800000001 4294967296\n",
  "BK 0 1\nS BG1ABC C001 -1\n", "BK 0 1\nS BG1ABC C001 0 extra\n"
 }){assert(!restore(bad,false));unchanged();}
 auto corrupt=text;corrupt[7]=0;assert(!restore(corrupt,false));unchanged();
 fail_commit=true;assert(!restore("BK 1 1\nQ BG9NEW 1800000000 1800000001 1\nS BG9NEW G001 0\n",false));
 fail_commit=false;unchanged();
 fail_sync=true;assert(!restore(text,false));fail_sync=false;unchanged();
 for(unsigned fail:{1u,500u,1100u}){writes=0;fail_write_at=fail;assert(!restore(text,false));fail_write_at=0;unchanged();}
 fail_read=true;assert(!restore(text,false));fail_read=false;unchanged();
 fail_mount=true;assert(!restore(text,false));fail_mount=false;unchanged();
 local_fail=true;assert(!restore(text));local_fail=false;unchanged();
 // Real local pages beyond the RAM working set also participate.
 for(unsigned i=0;i<100;++i){
  Contact c{};snprintf(c.callsign,sizeof(c.callsign),"BG7L%u",i);c.first_seen=c.last_seen=1800000000;c.receptions=2;local_book.push_back(c);
  PeerStampEntry e{};strcpy(e.callsign,c.callsign);strcpy(e.style_id,"G003");local_styles.push_back(e);
 }
 {CloudSpool spool;assert(spool.ready()&&spool.commit());assert(!spool.commit());}
 assert(cloud_total(false)==485&&cloud_total(true)==485);
 assert(cloud_qso_find("BG7L99",&result,&found)==CloudLoad::Ready&&found&&result.count==2);
 assert(cloud_style_find("BG7L99",&style,&found)==CloudLoad::Ready&&found&&!strcmp(style.style_id,"G003"));
 local_book.clear();local_styles.clear();data.clear();
 for(auto &p:std::filesystem::directory_iterator("."))if(p.path().filename().string().find("fmo-")==0)std::filesystem::remove(p);
 Input fullq,fulls;fill(fullq,"BG8Q",272);fill(fulls,"BG8T",272);text=backup(fullq,fulls);
 read_bytes=0;guard=true;assert(restore(text,false,512));guard=false;
 const auto restore_reads=read_bytes;
 fprintf(stderr,"cloud retention restore reads: %zu\n",restore_reads);
 // Linear I/O bound: the old whole-spool replay read >120 MB here. Include
 // relocation readback, both replay passes and destination verification.
 assert(restore_reads<30000000);
 assert(cloud_total(false)==1000&&cloud_total(true)==1000);
 CloudQso page[8];n=0;assert(cloud_qso_page(999,page,8,&n)==CloudLoad::Ready&&n==1000);
 assert(!strcmp(page[0].callsign,(char*)fullq.buckets[3][183].data()));
 assert(cloud_qso_find(page[0].callsign,&result,&found)==CloudLoad::Ready&&found&&result.count==5);
 struct Seen {Input *input;unsigned at[kKeyedBuckets]{};unsigned count=0;} seenq{&fullq},seens{&fulls};
 read_bytes=0;
 assert(cloud_qso_visit(&seenq,[](void *p,const CloudQso &q){
  auto &v=*static_cast<Seen *>(p);auto b=keyed_bucket(q.callsign);
  assert(!strcmp(q.callsign,(char*)v.input->buckets[b][v.at[b]++].data()));
  assert(q.first==1800000000&&q.last==1800000010&&q.count==5);++v.count;return true;
 },&n)==CloudLoad::Ready&&n==1000&&seenq.count==n);
 assert(cloud_style_visit(&seens,[](void *p,const PeerStampEntry &s){
  auto &v=*static_cast<Seen *>(p);auto b=keyed_bucket(s.callsign);
  assert(!strcmp(s.callsign,(char*)v.input->buckets[b][v.at[b]++].data()));
  assert(!strcmp(s.style_id,"C001"));++v.count;return true;
 },&n)==CloudLoad::Ready&&n==1000&&seens.count==n);
 assert(read_bytes<1300000);
 n=99;assert(cloud_qso_visit(nullptr,[](void *,const CloudQso &){return false;},&n)==CloudLoad::Unavailable&&n==99);
 // Unordered replay of a full archive includes existing cloud styles too:
 // 544 source records can collapse into one 272-key style bucket. The group
 // index cannot mistake input record count for unique bucket capacity.
 auto no_op_index=data.at("cloud_pair");committed=commits;
 std::vector<std::string> lines;size_t at=text.find('\n')+1,header_end=at;
 while(at<text.size()){auto end=text.find('\n',at);assert(end!=std::string::npos);lines.push_back(text.substr(at,end+1-at));at=end+1;}
 std::mt19937 random(618);std::shuffle(lines.begin(),lines.end(),random);
 std::string shuffled=text.substr(0,header_end);for(const auto &line:lines)shuffled+=line;
 read_bytes=0;guard=true;assert(restore(shuffled,false,512));guard=false;
 assert(read_bytes<30000000&&data.at("cloud_pair")==no_op_index&&commits==committed);
 // A newer QSO replaces a tied old row; its style is retained ahead of
 // standalone old styles even when the style snapshot is already at 1000.
 assert(restore("BK 1 1\nQ BG9NEW 1700000000 1900000000 99\nS BG9NEW G001 0\n",false));
 assert(cloud_total(false)==1000&&cloud_total(true)==1000);
 assert(cloud_qso_find("BG9NEW",&result,&found)==CloudLoad::Ready&&found&&result.count==99);
 assert(cloud_style_find("BG9NEW",&style,&found)==CloudLoad::Ready&&found&&!strcmp(style.style_id,"G001"));
 // A hash collision must not reduce the promised 1000-record capacity.
 data.clear();
 for(auto &p:std::filesystem::directory_iterator("."))if(p.path().filename().string().find("fmo-")==0)std::filesystem::remove(p);
 std::vector<std::string> collision_calls;
 text="BK 1001 1001\n";
 for(unsigned i=0;collision_calls.size()<1001;++i){
  char call[13];snprintf(call,sizeof(call),"BG0C%u",i);if(keyed_bucket(call)!=0)continue;
  collision_calls.emplace_back(call);
  text+="Q "+std::string(call)+" 1800000000 "+std::to_string(1800000000+collision_calls.size())+" 1\n";
  text+="S "+std::string(call)+" G001 0\n";
 }
 guard=true;assert(restore(text,false));guard=false;
 assert(cloud_total(false)==1000&&cloud_total(true)==1000);
 assert(cloud_qso_find(collision_calls.front().c_str(),&result,&found)==CloudLoad::Ready&&!found);
 assert(cloud_qso_find(collision_calls.back().c_str(),&result,&found)==CloudLoad::Ready&&found);
 {
  CloudSpool old;const std::string input="BK 1 1\nQ BG0OLD 1700000000 1700000000 1\nS BG0OLD G001 0\n";
  assert(old.ready()&&old.feed(input.data(),input.size())&&old.finish_input()&&old.commit(false));
  assert(old.qso_count()==1&&old.retained_qso_count()==0&&old.retained_style_count()==0);
 }
 // Two distinct valid callsigns have the same complete FNV-1a fingerprint.
 // Only the style belonging to the retained QSO may consume its reserved slot.
 auto hash=[](const char *p){uint32_t h=2166136261u;for(;*p;++p){h^=uint8_t(*p);h*=16777619u;}return h;};
 assert(hash("BG7G98GH7X")==hash("BG7R8WBSA7"));
 assert(restore("BK 1 2\nQ BG7G98GH7X 1800000000 1900000000 1\nS BG7G98GH7X G001 0\nS BG7R8WBSA7 G001 0\n",false));
 assert(cloud_total(false)==1000&&cloud_total(true)==1000);
 assert(cloud_style_find("BG7G98GH7X",&style,&found)==CloudLoad::Ready&&found);
 assert(cloud_style_find("BG7R8WBSA7",&style,&found)==CloudLoad::Ready&&!found);
 assert(!mounts&&!std::filesystem::exists("./fmo-cloud-stage.bin"));
 printf("FMO cloud full stream/migration/local precedence/atomic faults/linear visits PASS (peak %zu, restore reads %zu)\n",peak,restore_reads);
}
'''
source = source.replace("PRODUCTION", production)
with tempfile.TemporaryDirectory(prefix="fmo-cloud-flash-") as td:
    p = Path(td)
    (p / "nvs.h").write_text(constants["header"])
    (p / "test.cc").write_text(source)
    subprocess.run([
        "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-misleading-indentation",
        "-g", '-DFMO_KEYED_BASE="."', '-DFMO_CLOUD_BASE="."', "-I" + td,
        "-Icomponents/passport_fmo/src", "-Itests/vendor/cjson", str(p / "test.cc"),
        "components/passport_fmo/src/fmo_cloud_flash.cc",
        "components/passport_fmo/src/fmo_cloud.cc",
        "components/passport_fmo/src/fmo_keyed_flash.cc",
        "components/passport_fmo/src/fmo_wire.cc", "tests/vendor/cjson/cJSON.c",
        "-Wl,--wrap=fwrite", "-Wl,--wrap=fread", "-Wl,--wrap=fsync",
        "-o", str(p / "test"),
    ], cwd=root, check=True)
    subprocess.run([str(p / "test")], cwd=p, check=True)
