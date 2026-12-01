"""Exercise actual native gallery parser, CRC and streaming color conversion."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[3]
s=(root/'components/passport_fmo/src/fmo_gallery.cc').read_text()
def function(signature):
    start=s.index(signature);p=s.index('{',start)+1;depth=1
    while depth:depth+=(s[p]=='{')-(s[p]=='}');p+=1
    return s[start:p]
production='\n'.join(function(sig) for sig in ['uint32_t update_crc(','bool file_crc(','std::string display_path(','bool display_read(','void display_write(','bool row(','unsigned bucket(','void bucket_rgb(','int GalleryList::find(','bool gallery_id_valid(','bool parse_gallery_ids(','bool gallery_render('])
source=r'''
#include "fmo_gallery.h"
#include "fmo_wire.h"
#include <algorithm>
#include <mutex>
#include <memory>
#include <cstring>
#include <cstdio>
#include <climits>
#include <cassert>
#include <vector>
constexpr int ESP_OK=0;
size_t free_space=100000;
int esp_spiffs_info(const char *,size_t *total,size_t *used){*total=100000;*used=*total-free_space;return ESP_OK;}
namespace fmo {
constexpr unsigned side=104,pixels=side*side;std::mutex mutex;unsigned native_readers=0;
GalleryList selected;std::string directory;
struct Mount {bool ok=true;};
bool load_locked(GalleryList *out){*out=selected;return true;}
std::string image_path(const char *id,uint32_t revision=0){return directory+"/fmo-g-"+id+"-"+std::to_string(revision)+".bin";}
PRODUCTION
}
int main(int argc,char **argv){
 assert(argc==2);using namespace fmo;directory=argv[1];GalleryList a;
 std::string ids="mine=C001\npub=P001\never=C001\nall=C001,P001\nbk=-1\nrev=C001:1234,P001:abcdef\n";
 assert(parse_gallery_ids(ids.data(),ids.size(),&a));assert(a.count==2&&a.entries[0].mine&&a.entries[0].ever&&a.entries[1].pub&&a.entries[1].revision==0xabcdef);
 for(std::string bad:{"mine=\npub=\n","mine=X001\nall=C001\nrev=C001:1234\n","mine=\nall=C001,C001\nrev=C001:1234\n","mine=\nall=C001\nrev=C001:xyz\n","mine=\nall=C001\n","mine=\nall=C001\nrev=C001:0\n","mine=\nall=../x\nrev=../x:1234\n"}){
  auto before=a;assert(!parse_gallery_ids(bad.data(),bad.size(),&a));assert(!memcmp(&before,&a,sizeof(a)));
 }
 std::vector<uint8_t> native(pixels*3,255);
 for(unsigned y=0;y<side;++y)for(unsigned x=0;x<side;++x){unsigned i=y*side+x;uint16_t v=x<side/2?0xf800:0x001f;native[i*2]=v;native[i*2+1]=v>>8;}
 native[pixels*2]=0;
 selected.count=1;strcpy(selected.entries[0].id,"P001");selected.entries[0].revision=crc32(native.data(),native.size());
 auto path=image_path("P001",selected.entries[0].revision);FILE *file=fopen(path.c_str(),"wb");assert(file&&fwrite(native.data(),1,native.size(),file)==native.size());fclose(file);
 uint8_t image[kStampImageBytes]{};assert(gallery_render("P001",image));assert((image[kStampPaletteBytes]>>4)==0);
 unsigned red=image[kStampPaletteBytes+40/2]>>4,blue=image[kStampPaletteBytes+90/2]>>4;
 assert(red&&blue&&red!=blue&&image[red*4+2]==255&&image[red*4]==0&&image[blue*4]==255&&image[blue*4+2]==0);
 const auto before=std::vector<uint8_t>(image,image+sizeof(image));selected.entries[0].revision^=1;assert(!gallery_render("P001",image)&&std::equal(before.begin(),before.end(),image));
 selected.entries[0].revision^=1;
 const auto cached=display_path("P001",selected.entries[0].revision);
 assert(!remove(path.c_str()));assert(gallery_render("P001",image)); // no source read or conversion
 file=fopen(cached.c_str(),"r+b");assert(file);fseek(file,20,SEEK_SET);const int byte=fgetc(file);fseek(file,20,SEEK_SET);fputc(byte^1,file);fclose(file);
 assert(!gallery_render("P001",image)); // corrupt derived and missing source
 file=fopen(path.c_str(),"wb");fwrite(native.data(),1,native.size(),file);fclose(file);
 assert(gallery_render("P001",image)); // rebuild corrupt derived
 assert(display_read(cached,selected.entries[0].revision,image));
 assert(!remove(cached.c_str()));native[42]^=1;file=fopen(path.c_str(),"wb");fwrite(native.data(),1,native.size(),file);fclose(file);assert(!gallery_render("P001",image));
 native.assign(pixels,255);selected.entries[0].revision=crc32(native.data(),native.size());path=image_path("P001",selected.entries[0].revision);file=fopen(path.c_str(),"wb");fwrite(native.data(),1,native.size(),file);fclose(file);free_space=1000;assert(gallery_render("P001",image));
 assert(!display_read(display_path("P001",selected.entries[0].revision),selected.entries[0].revision,image)); // reserve protected
 unsigned white=image[kStampPaletteBytes]>>4;assert(white&&image[white*4]==255&&image[white*4+1]==255&&image[white*4+2]==255);
 puts("FMO gallery list/CRC/native color streaming regression OK");
}
'''
with tempfile.TemporaryDirectory(prefix='fmo-gallery-') as d:
    p=Path(d);(p/'test.cc').write_text(source.replace('PRODUCTION',production))
    subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-Wno-misleading-indentation','-fsanitize=address,undefined','-g','-Imain','-Icomponents/passport_fmo/src','-Itests/vendor/cjson',str(p/'test.cc'),'components/passport_fmo/src/fmo_wire.cc','tests/vendor/cjson/cJSON.c','-o',str(p/'test')],cwd=root,check=True)
    subprocess.run([str(p/'test'),d],cwd=root,check=True)

# Run the real dual-bank selection and cache update code with transactional
# NVS faults and a local download substitute; no network or device is required.
storage_production='\n'.join(function(sig) for sig in [
    'uint32_t update_crc(', 'bool file_crc(', 'std::string image_path(',
    'const char *bank_path(', 'int read_selector(', 'bool load_locked(',
    'int GalleryList::find(', 'bool gallery_id_valid(', 'bool parse_gallery_ids(',
    'bool gallery_load_list(', 'bool gallery_sync(', 'bool gallery_pull(', 'bool gallery_prefetch('])
storage_source=r'''
#include "fmo_gallery.h"
#include "fmo_wire.h"
#include <algorithm>
#include <mutex>
#include <memory>
#include <cstring>
#include <cstdio>
#include <cassert>
#include <vector>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
using nvs_handle_t=int;
constexpr int ESP_OK=0,ESP_ERR_NVS_NOT_FOUND=1,NVS_READONLY=0,NVS_READWRITE=1;
std::vector<uint8_t> committed,pending;
bool fail_set=false,fail_commit=false;size_t free_space=100000;
int nvs_open(const char *,int,nvs_handle_t *h){*h=1;return ESP_OK;}
int nvs_get_blob(int,const char *,void *out,size_t *n){
 if(committed.empty())return ESP_ERR_NVS_NOT_FOUND;
 if(*n<committed.size())return 2;*n=committed.size();memcpy(out,committed.data(),*n);return ESP_OK;
}
int nvs_set_blob(int,const char *,const void *p,size_t n){
 if(fail_set)return 2;pending.assign((const uint8_t *)p,(const uint8_t *)p+n);return ESP_OK;
}
int nvs_commit(int){if(fail_commit)return 2;committed=pending;return ESP_OK;}
void nvs_close(int){pending.clear();}
int esp_spiffs_info(const char *,size_t *total,size_t *used){*total=100000;*used=*total-free_space;return ESP_OK;}
void write_file(const char *path,const std::string &body){
 FILE *f=fopen(path,"wb");assert(f);assert(fwrite(body.data(),1,body.size(),f)==body.size());assert(!fclose(f));
}
namespace fmo {
constexpr unsigned side=104,pixels=side*side;std::mutex mutex;unsigned native_readers=0;
constexpr const char *tmp_path="./fmo-gallery.tmp";
struct Mount {bool ok=true;Mount(bool=false){}};
std::string response;
StampLoad load_stamp_config(StampConfig *cfg){strcpy(cfg->style_id,"P002");return StampLoad::Ready;}
bool cloud_call_valid(const char *call){return call&&!strcmp(call,"BG1ABC");}
bool download(const char *,const char *path,size_t,std::string *){write_file(path,response);return true;}
PRODUCTION
}
int main(){
 using namespace fmo;std::string error;GalleryList list;
 const std::string original="all=C001\nmine=C001\nrev=C001:1234\n";
 response=original;assert(gallery_sync("BG1ABC",&error));assert(load_locked(&list)&&list.count==1);
 const auto first=committed;
 response="all=C002\nmine=C002\nrev=C002:5678\n";
 fail_set=true;assert(!gallery_sync("BG1ABC",&error));fail_set=false;
 assert(committed==first&&load_locked(&list)&&list.find("C001")==0);
 fail_commit=true;assert(!gallery_sync("BG1ABC",&error));fail_commit=false;
 assert(committed==first&&load_locked(&list)&&list.find("C001")==0);
 assert(!remove(bank_path(1)));assert(!mkdir(bank_path(1),0700));
 write_file("./fmo-gallery1.txt/block","x");
 assert(!gallery_sync("BG1ABC",&error)&&committed==first&&load_locked(&list));
 assert(!remove("./fmo-gallery1.txt/block"));assert(!rmdir(bank_path(1)));
 response="all=../x\nmine=\n";assert(!gallery_sync("BG1ABC",&error)&&committed==first);
 response="all=C002\nmine=C002\nrev=C002:5678\n";assert(gallery_sync("BG1ABC",&error));
 assert(load_locked(&list)&&list.find("C002")==0);
 write_file(bank_path(1),"corrupt");assert(!load_locked(&list));

 std::string image(pixels,char(255));const uint32_t revision=crc32((const uint8_t *)image.data(),image.size());
 char text[128];snprintf(text,sizeof(text),"all=P001\nmine=\npub=P001\nrev=P001:%08x\n",revision);
 response=text;assert(gallery_sync("BG1ABC",&error));
 const auto old=image_path("P001",123);write_file(old.c_str(),"old");
 for(unsigned i=0;i<23;++i){char name[80];snprintf(name,sizeof(name),"./fmo-g-C%03u-00001234.bin",i+1);write_file(name,"old");}
 response="wrong crc";assert(!gallery_pull("P001",&error)&&!access(old.c_str(),F_OK));
 response=image;assert(gallery_pull("P001",&error));assert(access(old.c_str(),F_OK)!=0);
 const auto current=image_path("P001",revision);assert(!access(current.c_str(),F_OK));
 free_space=0;response="should not be downloaded";assert(gallery_pull("P001",&error));
 free_space=100000;
 snprintf(text,sizeof(text),"all=C001,P002\nmine=C001\npub=P002\nrev=C001:%08x,P002:%08x\n",revision,revision);
 response=text;assert(gallery_sync("BG1ABC",&error));unsigned cursor=0;bool more=false;
 response="invalid";assert(!gallery_prefetch(&cursor,&more,&error)&&cursor==0&&!access(current.c_str(),F_OK));
 response=image;assert(gallery_prefetch(&cursor,&more,&error)&&cursor==1&&more);
 assert(!access(image_path("P002",revision).c_str(),F_OK)); // selected before mine; obsolete eviction after validation
 assert(gallery_prefetch(&cursor,&more,&error)&&cursor==2&&!more);
 assert(!access(image_path("C001",revision).c_str(),F_OK));
 assert(gallery_prefetch(&cursor,&more,&error)&&cursor==2&&!more);
 puts("FMO gallery NVS commit/rename/CRC failure and full-cache revision regression OK");
}
'''
with tempfile.TemporaryDirectory(prefix='fmo-gallery-storage-') as d:
    p=Path(d)
    (p/'test.cc').write_text(storage_source.replace('PRODUCTION',storage_production.replace('/storage/','./').replace('opendir("/storage")','opendir(".")')))
    subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-Wno-misleading-indentation','-fsanitize=address,undefined','-g','-Imain','-Icomponents/passport_fmo/src','-Itests/vendor/cjson',str(p/'test.cc'),'components/passport_fmo/src/fmo_wire.cc','tests/vendor/cjson/cJSON.c','-o',str(p/'test')],cwd=root,check=True)
    subprocess.run([str(p/'test')],cwd=d,check=True)
