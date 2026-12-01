"""Exercise independent full-capacity stores sharing one atomic selector."""
import ast
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[3]
# Reuse the real-file fault harness without running its single-store main.
fixture = ast.parse(Path(__file__).with_name("test_fmo_keyed_stream.py").read_text())
constants = {
    node.targets[0].id: ast.literal_eval(node.value)
    for node in fixture.body
    if isinstance(node, ast.Assign) and isinstance(node.value, ast.Constant)
}
source = constants["source"].split("int main(){")[0] + r'''
const KeyedPair pair{"pair_idx",spec,{"style_idx",21,valid,merge}};
unsigned pair_total(bool second){
 unsigned n=0;assert(keyed_pair_page(pair,second,0,nullptr,0,&n)==KeyedLoad::Ready);return n;
}
std::string pair_active(bool second,unsigned b){
 const auto &s=second?pair.second:pair.first;char p[80];
 snprintf(p,sizeof(p),"./fmo-%s-%02u-%u.bin",s.name,b,data.at(pair.name)[32+(second?588:0)+8+b*12]);
 return p;
}
void fill(Input &input,const char *prefix,unsigned capacity){
 unsigned added=0;
 for(unsigned i=0;added<48*capacity;++i){
  Row r{};snprintf((char*)r.data(),13,"%s%u",prefix,i);r[13]=3;auto b=keyed_bucket((char*)r.data());
  if(input.buckets[b].size()<capacity){input.buckets[b].push_back(r);++added;}
 }
 input.sort();
}
int main(){
 Input q,s;unsigned n=123;bool found=true;Row result{};
 assert(keyed_pair_page(pair,false,0,nullptr,0,&n)==KeyedLoad::Missing&&n==0);
 assert(keyed_pair_find(pair,true,"BG8T1",result.data(),&found)==KeyedLoad::Missing&&!found);
 fill(q,"BG8S",8);fill(s,"BG8T",8);
 guard=true;assert(keyed_save_pair_stream(pair,q.stream(),s.stream()));guard=false;
 assert(commits==1&&data.size()==1&&data.at(pair.name).size()==1212);
 assert(pair_total(false)==384&&pair_total(true)==384);
 const auto selector=data.at(pair.name);std::map<std::string,Blob> selected;
 for(bool second:{false,true})for(unsigned b=0;b<48;++b)selected[pair_active(second,b)]=bytes(pair_active(second,b));
 auto unchanged=[&](){
  assert(data.at(pair.name)==selector);
  for(const auto &v:selected)assert(bytes(v.first)==v.second);
 };
 Input uq,us;fill(uq,"BG8S",16);fill(us,"BG8T",16);
 // Failure in the second store after all first-store buckets were staged.
 us.error_bucket=47;assert(!keyed_save_pair_stream(pair,uq.stream(),us.stream()));us.error_bucket=-1;unchanged();
 us.reset_fail=47;assert(!keyed_save_pair_stream(pair,uq.stream(),us.stream()));us.reset_fail=-1;unchanged();
 us.mutate_bucket=47;assert(!keyed_save_pair_stream(pair,uq.stream(),us.stream()));us.mutate_bucket=-1;unchanged();
 auto row=us.buckets[47].back();us.buckets[47].push_back(row);
 assert(!keyed_save_pair_stream(pair,uq.stream(),us.stream()));us.buckets[47].pop_back();unchanged();
 for(unsigned fail:{1u,2u,900u}){writes=0;fail_write_at=fail;assert(!keyed_save_pair_stream(pair,uq.stream(),us.stream()));fail_write_at=0;unchanged();}
 fail_sync=true;assert(!keyed_save_pair_stream(pair,uq.stream(),us.stream()));fail_sync=false;unchanged();
 fail_commit=true;assert(!keyed_save_pair_stream(pair,uq.stream(),us.stream()));fail_commit=false;unchanged();
 fail_read=true;assert(!keyed_save_pair_stream(pair,uq.stream(),us.stream()));fail_read=false;unchanged();
 fail_mount=true;assert(!keyed_save_pair_stream(pair,uq.stream(),us.stream()));fail_mount=false;unchanged();
 // A selector binds both names and widths; corruption never resets a store.
 auto wrong=pair;wrong.second.name="wrong_idx";
 assert(keyed_pair_page(wrong,false,0,nullptr,0,&n)==KeyedLoad::Unavailable);
 wrong=pair;wrong.second.width=25;assert(!keyed_save_pair_stream(wrong,uq.stream(),us.stream()));
 wrong=pair;wrong.second.name=wrong.first.name;assert(!keyed_save_pair_stream(wrong,uq.stream(),us.stream()));
 wrong=pair;wrong.name=wrong.first.name;assert(!keyed_save_pair_stream(wrong,uq.stream(),us.stream()));
 auto damaged=selector;damaged[33]^=1;data[pair.name]=damaged;
 n=123;assert(keyed_pair_page(pair,false,0,nullptr,0,&n)==KeyedLoad::Unavailable&&n==123);
 assert(!keyed_save_pair_stream(pair,uq.stream(),us.stream()));data[pair.name]=selector;unchanged();
 // No-op replay still validates both sources, and makes no NVS commit.
 auto committed=commits;assert(keyed_save_pair_stream(pair,q.stream(),s.stream())&&commits==committed);
 s.mutate_bucket=47;assert(!keyed_save_pair_stream(pair,q.stream(),s.stream()));s.mutate_bucket=-1;unchanged();
 fail_commit=true;ambiguous=true;
 assert(!keyed_save_pair_stream(pair,uq.stream(),us.stream()));fail_commit=false;ambiguous=false;
 assert(pair_total(false)==768&&pair_total(true)==768);
 assert(keyed_save_pair_stream(pair,uq.stream(),us.stream()));
 // The two stores independently hold 13,056 disjoint keys.
 data.clear();for(auto &p:std::filesystem::directory_iterator("."))
  if(p.path().filename().string().find("fmo-")==0)std::filesystem::remove(p);
 Input fullq,fulls;fill(fullq,"BG8Q",272);fill(fulls,"BG8T",272);
 committed=commits;guard=true;assert(keyed_save_pair_stream(pair,fullq.stream(),fulls.stream()));guard=false;
 assert(commits==committed+1&&pair_total(false)==kKeyedCapacity&&pair_total(true)==kKeyedCapacity);
 for(bool second:{false,true}){
  auto &input=second?fulls:fullq;Row page[8]{};n=0;
  assert(keyed_pair_page(pair,second,kKeyedCapacity-1,page,8,&n)==KeyedLoad::Ready&&n==kKeyedCapacity);
  assert(page[0]==input.buckets[47].back());
  found=false;assert(keyed_pair_find(pair,second,(char*)page[0].data(),result.data(),&found)==KeyedLoad::Ready&&found&&result==page[0]);
  uint8_t packed[64*25];memset(packed,0xa5,sizeof(packed));
  const unsigned width=second?21:25;
  assert(keyed_pair_page(pair,second,0,packed,64,&n)==KeyedLoad::Ready);
  for(unsigned i=0;i<64;++i)assert(!memcmp(packed+i*width,input.buckets[0][i].data(),width));
  for(unsigned i=64*width;i<sizeof(packed);++i)assert(packed[i]==0xa5);
 }
 // A full visit validates every bucket before any output callback and uses
 // one selector. A failed callback/read leaves total untouched.
 for(bool second:{false,true}){
  unsigned seen=0;n=99;
  assert(keyed_pair_visit(pair,second,&seen,[](void *p,const uint8_t *){
   ++*static_cast<unsigned *>(p);return true;
  },&n)==KeyedLoad::Ready&&seen==kKeyedCapacity&&n==seen);
  n=99;
  assert(keyed_pair_visit(pair,second,nullptr,[](void *,const uint8_t *){return false;},&n)==KeyedLoad::Unavailable&&n==99);
  seen=0;
  assert(keyed_pair_visit(pair,second,&seen,[](void *p,const uint8_t *){
   ++*static_cast<unsigned *>(p);fail_read=true;return true;
  },&n)==KeyedLoad::Unavailable&&seen==1&&n==99);fail_read=false;
  const auto name=pair_active(second,47);const auto original=bytes(name);
  FILE *f=fopen(name.c_str(),"r+b");assert(f&&!fseek(f,21,SEEK_SET)&&fputc(4,f)!=EOF&&!fclose(f));
  seen=0;
  assert(keyed_pair_visit(pair,second,&seen,[](void *p,const uint8_t *){
   ++*static_cast<unsigned *>(p);return true;
  },&n)==KeyedLoad::Unavailable&&seen==0&&n==99);
  f=fopen(name.c_str(),"wb");assert(f&&fwrite(original.data(),1,original.size(),f)==original.size()&&!fclose(f));
 }
 // An overflow of only the second store cannot change either selector.
 Input empty,overflow;overflow.add(900000);
 const auto fullindex=data.at(pair.name);
 assert(!keyed_save_pair_stream(pair,empty.stream(),overflow.stream()));
 assert(data.at(pair.name)==fullindex&&pair_total(false)==kKeyedCapacity&&pair_total(true)==kKeyedCapacity);
 printf("FMO paired stream independent capacity/atomic/replay/fault PASS (peak allocation %zu)\n",peak);
}
'''
with tempfile.TemporaryDirectory(prefix="fmo-keyed-pair-") as td:
    p = Path(td)
    (p / "nvs.h").write_text(constants["header"])
    (p / "test.cc").write_text(source)
    subprocess.run([
        "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-misleading-indentation",
        "-g", '-DFMO_KEYED_BASE="."', "-I" + td, "-Icomponents/passport_fmo/src",
        "-Itests/vendor/cjson", str(p / "test.cc"),
        "components/passport_fmo/src/fmo_keyed_flash.cc", "components/passport_fmo/src/fmo_wire.cc",
        "tests/vendor/cjson/cJSON.c", "-Wl,--wrap=fwrite", "-Wl,--wrap=fread",
        "-Wl,--wrap=fsync", "-o", str(p / "test"),
    ], cwd=root, check=True)
    subprocess.run([str(p / "test")], cwd=p, check=True)
