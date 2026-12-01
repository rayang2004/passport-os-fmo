"""Phone full-cloud export keeps every source row before device retention."""
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[3]
html = (root / "components/passport_fmo/fmo_setup.html").read_text()
validation = html[html.index("function validFmoContact("):html.index("function showAprs(")]
export = html[html.index("function parseCloudExport("):html.index("async function loadGallery(")]
source = r'''
const assert=require('node:assert/strict');
const elements=new Map(),files=[],messages=[];
function $(id){if(!elements.has(id))elements.set(id,{});return elements.get(id)}
async function fmoOperation(fn){return fn()}
function say(id,text){messages.push(text)}
const window={__T:'private token'},document={createElement(){return {click(){files.push({name:this.download,url:this.href})}}}};
let blob,request,body,ok=true;
const URL={createObjectURL(b){blob=b;return 'blob:download'},revokeObjectURL(){}};
function setTimeout(fn){fn()}
async function fetch(url,options){request={url,options};return {ok,text:async()=>body}}
PRODUCTION
function full(n){
 let text=`BK ${n} ${n+1}\n`;
 for(let i=0;i<n;i++)text+=`Q BG9X${i} 1800000000 ${1800000000+i} 5\nS BG9X${i} G001 0\n`;
 return text+'S BG0STYLE C001 12\n';
}
(async()=>{
 body=full(1500);await $('fmoCloudExport').onclick();
 const saved=JSON.parse(await blob.text());
 assert.equal(saved.contacts.length,1500);assert.equal(saved.cloud_styles.length,1501);
 assert.equal(saved.contacts[1499].callsign,'BG9X1499');assert.equal(saved.contacts[1499].stamp_style,'G001');
 assert.equal(files[0].name,'passport-cloud-full.json');
 assert.equal(request.url,'/api/fmo?cloud_export=1&t=private%20token');
 assert.equal(request.options.cache,'no-store');
 assert.throws(()=>parseCloudExport(body.replace('BK 1500 1501','BK 1501 1501')),/不完整/);
 assert.throws(()=>parseCloudExport(body+'Q BG9X0 1800000000 1800000001 5\n'),/重复/);
 assert.throws(()=>parseCloudExport(body+'S BG0STYLE G001 0\n'),/无效/);
 assert.throws(()=>parseCloudExport('BK 1 0\nQ BAD<script> 1800000000 1800000001 1\n'),/无效/);
 const count=files.length;ok=false;body='{"message":"Wi-Fi未连接"}';
 await assert.rejects($('fmoCloudExport').onclick(),/Wi-Fi未连接/);assert.equal(files.length,count);
 ok=true;body='BK 1 0\n';await assert.rejects($('fmoCloudExport').onclick(),/不完整/);assert.equal(files.length,count);
 console.log('FMO phone cloud export: 1500 contacts + 1501 styles, authenticated URL, whole response validation and failures PASS');
})().catch(e=>{console.error(e);process.exitCode=1});
'''
subprocess.run(["node", "-e", source.replace("PRODUCTION", validation + export)], check=True)
