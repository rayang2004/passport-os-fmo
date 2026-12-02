const {readFileSync}=require('node:fs');
const {join}=require('node:path');
const vm=require('node:vm');
const assert=require('node:assert/strict');
const {File}=require('node:buffer');

const html=readFileSync(join(__dirname,'../fmo_setup.html'),'utf8');
require('node:test')('stamp catalog separates selectable galleries from the global revision index',()=>{
 const elements={
  fmoCloudStampChoice:{value:'P001'},
  fmoCloudStampPreview:{hidden:true},
  fmoUseCloudStamp:{disabled:true},
  fmoCloudStampImage:{removeAttribute(name){delete this[name]}}
 };
 const gallery=vm.createContext({URL,$:id=>elements[id]});
 vm.runInContext(html.slice(html.indexOf('function parseFmoCloudStamps('),html.indexOf("$('fmoCloudStampChoice').onchange")),gallery);
 const sample='mine=C089\r\npub=P001\r\never=\r\nall=C089,P001,P002\r\nbk=-1\r\nrev=C089:8c8aa60e,P001:9b66577,P002:29f494d5\r\n';
 const manifest=gallery.parseFmoCloudStamps(sample);
 assert.deepEqual([...manifest.mine],['C089']);
 assert.deepEqual([...manifest.pub],['P001']);
 assert.equal(manifest.revisions.get('P001'),'09b66577');
 gallery.manifest=manifest;
 vm.runInContext('fmoCloudStampCatalog=manifest',gallery);
 gallery.showFmoCloudStamp();
 assert.equal(elements.fmoCloudStampImage.src,'https://fmo.simy.live/stamp/img/P001.png?v=09b66577');
 assert.equal(elements.fmoCloudStampPreview.hidden,false);
 assert.equal(elements.fmoUseCloudStamp.disabled,false);
 elements.fmoCloudStampChoice.value='P002';
 gallery.showFmoCloudStamp();
 assert.equal(elements.fmoCloudStampImage.src,undefined);
 assert.equal(elements.fmoCloudStampPreview.hidden,true);
 assert.equal(elements.fmoUseCloudStamp.disabled,true);
 for(const bad of [sample+'pub=P001',sample.replace('P001:9b66577','P001:bad!'),
                   sample.replace('mine=C089','mine=C090'),sample.replace('pub=P001','pub=../../abc'),
                   sample.replace('pub=P001','pub=P001=evil'),sample+'x'.repeat(8192)]){
  assert.throws(()=>gallery.parseFmoCloudStamps(bad),/清单格式异常/);
 }
 const empty=gallery.parseFmoCloudStamps('mine=\npub=\nall=\nrev=\n');
 assert.equal(empty.mine.size+empty.pub.size,0);
});
require('node:test')('certificate status is read-only and ignores superseded or malformed results',async()=>{
 const warning={hidden:true};
 const requests=[],messages=[];
 const local=vm.createContext({
  URL,URLSearchParams,AbortController,TextDecoder,setTimeout,clearTimeout,
  $:id=>{assert.equal(id,'fmoCertHealth');return warning;},
  say:(...args)=>messages.push(args),
  fetch:(url,options)=>new Promise(resolve=>requests.push({url,options,resolve}))
 });
 vm.runInContext(html.slice(html.indexOf('let fmoHealthIdentity='),html.indexOf('async function fmoLocal()')),local);
 const pk='A'.repeat(43);
 const old={pubkey:pk,certificate_fp:'B'.repeat(43)};
 const current={pubkey:pk,certificate_fp:'C'.repeat(43),certificate_expired:true};
 await local.refreshFmoCertificateHealth({pubkey:pk});
 assert.equal(requests.length,0);
 const pending=local.refreshFmoCertificateHealth(old);
 await local.refreshFmoCertificateHealth(old);
 assert.equal(requests.length,1);
 const next=local.refreshFmoCertificateHealth(current);
 assert.equal(requests[0].options.signal.aborted,true);
 assert.equal(requests[1].url.href,`https://fmo.simy.live/ca/status?pk=${pk}&fp=${current.certificate_fp}`);
 assert.equal(requests[1].options.method,undefined);
 assert.equal(requests[1].options.credentials,'omit');
 assert.equal(requests[1].options.referrerPolicy,'no-referrer');
 requests[0].resolve(new Response('{"revoked":true}'));
 await pending;
 assert.equal(warning.hidden,true);
 requests[1].resolve(new Response('{"expired":true}'));
 await next;
 assert.equal(warning.hidden,false);
 assert.match(messages[0][1],/证书已过期/);
 const malformed=local.refreshFmoCertificateHealth({...current,certificate_fp:'D'.repeat(43)});
 requests[2].resolve(new Response('{"revoked":"false"}'));
 await malformed;
 assert.equal(warning.hidden,true);
 assert.equal(messages.length,1);
});
const start=html.indexOf('function makeFmoHeardCard(');
const end=html.indexOf('function renderFmoBook(',start);
assert.ok(start>=0&&end>start);
const drawn=[],downloads=[],reports=[],shared=[];
const canvas={
 getContext:()=>({fillRect(){},fillText:text=>drawn.push(text)}),
 toDataURL:type=>{
  assert.equal(type,'image/png');
  return 'data:image/png;base64,iVBORw0KGgo=';
 }
};
const navigator={};
const ctx=vm.createContext({
 navigator,File,atob,
 fmoCardObserver:'P-BI4TES',
 say:(...args)=>reports.push(args),
 api:()=>assert.fail('sharing issued a Passport API request'),
 fetch:()=>assert.fail('sharing issued a network request'),
 document:{createElement(tag){
  if(tag==='canvas')return canvas;
  assert.equal(tag,'a');
  return {click(){downloads.push(this)}};
 }}
});
vm.runInContext(html.slice(start,end),ctx);
const contact=Object.freeze({callsign:'BG5ABC/P',last_seen:1800000000});
(async()=>{
 await ctx.shareFmoHeardCard(contact);
 assert.equal(canvas.width,640);
 assert.equal(canvas.height,384);
 assert.ok(drawn.includes('SWL 抄收卡'));
 assert.ok(drawn.includes('收听者 · P-BI4TES'));
 assert.ok(drawn.includes('最近抄收 · 2027-01-15 08:00:00 UTC'));
 assert.equal(downloads[0].download,'passport-swl-BG5ABC-P-1800000000.png');
 assert.equal(reports.length,1);

 navigator.canShare=({files})=>files[0].type==='image/png';
 navigator.share=async({files})=>shared.push(files[0]);
 await ctx.shareFmoHeardCard(contact);
 assert.equal(shared.length,1);
 assert.equal(downloads.length,1);

 navigator.share=async()=>{throw {name:'AbortError'}};
 await ctx.shareFmoHeardCard(contact);
 assert.equal(downloads.length,1);

 navigator.share=async()=>{throw Error('sharing unsupported')};
 await ctx.shareFmoHeardCard(contact);
 assert.equal(downloads.length,2);
 console.log('FMO SWL card: UTC, accurate labeling, phone share, cancellation, download fallback and no API/MQTT side effects PASS');
})().catch(error=>{console.error(error);process.exitCode=1});

const qslStart=html.indexOf("const fmoQslOrigin=");
const qslEnd=html.indexOf("$('fmoRestoreBook').onclick",qslStart);
assert.ok(qslStart>=0&&qslEnd>qslStart);
const deliveries=[],requests=[],qslReports=[];
const frame={hidden:true,contentWindow:{postMessage:(data,origin)=>deliveries.push({data,origin})},
 removeAttribute(key){delete this[key]}};
const qslElements={fmoQslFrame:frame,fmoOpenQsl:{},fmoCloseQsl:{hidden:true}};
const sentFrom=(source,origin,type='fmo-ready')=>({source,origin,data:{type}});
let listener,qslTimeout;
const qslCtx=vm.createContext({
 URL,URLSearchParams,$:id=>qslElements[id],say:(...args)=>qslReports.push(args),
 setTimeout:fn=>{qslTimeout=fn;return 1},
 clearTimeout:()=>{qslTimeout=null},
 window:{addEventListener:(name,fn)=>{assert.equal(name,'message');listener=fn}},
 fmoOperation:fn=>fn(),
 api:async path=>{requests.push(path);return {ready:true,callsign:'P-BI4TES',pubkey:'A'.repeat(43)}},
 readFmoBook:async()=>({contacts:[{callsign:'BG5ABC',first_seen:1700000000,last_seen:1800000000,receptions:3,uid:88}]})
});
vm.runInContext(html.slice(qslStart,qslEnd),qslCtx);
(async()=>{
 assert.equal(requests.length,0);
 frame.onload();
 assert.equal(deliveries.length,0);
 await qslElements.fmoOpenQsl.onclick();
 assert.deepEqual(requests,['/api/fmo']);
 const url=new URL(frame.src);
 assert.equal(url.origin,'https://fmo.simy.live');
 assert.equal(url.pathname,'/qsl/');
 assert.equal(url.searchParams.get('call'),'BI4TES');
 assert.equal(url.searchParams.get('pk'),'A'.repeat(43));
 assert.deepEqual([...url.searchParams.keys()],['embed','call','pk']);
 listener(sentFrom(frame.contentWindow,'https://wrong.example'));
 listener(sentFrom({},url.origin));
 listener(sentFrom(frame.contentWindow,url.origin,'irrelevant'));
 assert.equal(deliveries.length,0);
 assert.equal(typeof qslTimeout,'function');
 listener(sentFrom(frame.contentWindow,url.origin));
 assert.equal(qslTimeout,null);
 assert.match(qslReports.at(-1)[1],/已就绪/);
 assert.equal(deliveries[0].origin,url.origin);
 assert.deepEqual(JSON.parse(JSON.stringify(deliveries[0].data)),{
  type:'fmo-qso',v:1,call:'BI4TES',qso:[{c:'BG5ABC',f:1700000000,l:1800000000,n:3}]
 });
 qslElements.fmoCloseQsl.onclick();
 frame.onload();
 listener(sentFrom(frame.contentWindow,url.origin));
 assert.equal(deliveries.length,1);
 assert.equal(frame.src,undefined);
 assert.equal(frame.hidden,true);
 await qslElements.fmoOpenQsl.onclick();
 qslTimeout();
 assert.match(qslReports.at(-1)[1],/尚未响应/);
 qslElements.fmoCloseQsl.onclick();
 qslCtx.api=async()=>({ready:false});
 await assert.rejects(qslElements.fmoOpenQsl.onclick(),/FMO 证书/);
 assert.equal(frame.hidden,true);
 console.log('FMO cloud QSL: explicit open, public identity only, bounded book summary, origin/window checks, close and unconfigured identity PASS');
})().catch(error=>{console.error(error);process.exitCode=1});

require('node:test').test('review workbench is loaded only after an explicit authorized ticket exchange',async()=>{
 const devicePage=readFileSync(join(__dirname,'../src/fmo_http.cc'),'utf8');
 const script=devicePage.match(/<script>\n(history\.replaceState[\s\S]*?)<\/script>/)[1];
 const review={hidden:true,removeAttribute(name){delete this[name]}};
 const elements={
  status:{},events:{},'open-review':{},'close-review':{hidden:true},review,'review-status':{},'mute-panel':{},'mute-status':{},'mute-list':{},'mute-submit':{},'mute-form':{}
 };
 const requests=[];
 const localProof='A'.repeat(139);
 let authorized=false;
 const context=vm.createContext({
  history:{replaceState(){}},location:{pathname:'/roll'},URL,URLSearchParams,
  document:{getElementById:id=>elements[id]},
  setTimeout(){},setInterval(){},
  fetch:async (url,options)=>{
   requests.push([url,options]);
   if(url.startsWith('/api/roll'))return {ok:true,json:async()=>({seq:0,evt:[]})};
   if(url==='/api/admin_ticket')return {ok:true,json:async()=>({ticket:localProof})};
   assert.equal(url,'https://fmo.simy.live/ca/ticket');
   assert.equal(options.method,'POST');
   assert.equal(options.redirect,'error');
   assert.equal(options.credentials,'omit');
   assert.deepEqual(JSON.parse(options.body),{ticket:localProof});
   return authorized?{ok:true,json:async()=>({token:'review+test/'})}:{ok:false,status:403};
  }
 });
 vm.runInContext(script,context);
 assert.deepEqual(requests.map(([url])=>url),['/api/roll?since=0']);
 await elements['open-review'].onclick();
 assert.equal(review.hidden,true);
 assert.match(elements['review-status'].textContent,/未授予/);
 authorized=true;
 await elements['open-review'].onclick();
 const url=new URL(review.src);
 assert.equal(url.origin,'https://fmo.simy.live');
 assert.equal(url.pathname,'/ca/workbench');
 assert.equal(url.searchParams.get('token'),'review+test/');
 assert.equal(url.searchParams.get('embed'),'1');
 assert.equal(review.hidden,false);
 elements['close-review'].onclick();
 assert.equal(review.hidden,true);
 assert.equal(review.src,undefined);
});

require('node:test')('FMO cloud backup and restore preserve existing records and use the local identity',async()=>{
 const start=html.indexOf('function parseFmoCloudBook(');
 const end=html.indexOf('async function fmoLocal()',start);
 assert.ok(start>=0&&end>start);
 const buttons={fmoRestoreCloudBook:{},fmoBackupCloudBook:{}},requests=[],writes=[],reports=[];
 const fixture='BK 1 2\r\nQ BG5ABC 1800000000 1800000001 5\r\nS BG5ABC G002 1800000001\r\nS BG5XYZ CUSTOM 1800000000\r\n';
 let chunks=[fixture.slice(0,19),fixture.slice(19)];
 let status=200,confirm=false;
 const ctx=vm.createContext({
  URL,URLSearchParams,TextDecoder,AbortController,setTimeout,clearTimeout,
  fmoBookCallPattern:/^[A-Z0-9/\-]{2,12}$/,fmoBookStylePattern:/^(?:CUSTOM|[A-Z](?!000)[0-9]{3})$/,
  fmoQslOrigin:'https://fmo.simy.live',$:id=>buttons[id],
  window:{confirm:()=>confirm},
  fmoOperation:fn=>fn(),say:(id,message)=>reports.push(message),
  api:async path=>{assert.equal(path,'/api/fmo');return {ready:true,callsign:'P-BI4TES',pubkey:'A'.repeat(43)}},
  restoreFmoBook:(contacts,styles,omitted)=>writes.push(JSON.parse(JSON.stringify({contacts,styles,omitted}))),
  readFmoBook:async includeStyles=>{
   assert.equal(includeStyles,true);
   return {contacts:[{callsign:'BG5ABC',first_seen:1800000001,last_seen:1800000005,receptions:6}],
           styles:[{callsign:'BG5ZZZ',stamp_style:'G001'}]};
  },
  fetch:async(url,options)=>{
   requests.push({url,options});
   if(options.method==='POST')return {ok:true,body:null};
   const pieces=chunks.slice();
   return {ok:status===200,status,body:{getReader:()=>({
    read:async()=>pieces.length?{value:Buffer.from(pieces.shift())}:{done:true},
    cancel:async()=>{},
   })}};
  },
 });
 vm.runInContext(html.slice(start,end),ctx);
 assert.equal(requests.length,0);
 const restore=buttons.fmoRestoreCloudBook.onclick,backup=buttons.fmoBackupCloudBook.onclick;
 await restore();
 assert.equal(requests[0].url.href,'https://fmo.simy.live/stamp/restore?call=BI4TES&pk='+'A'.repeat(43));
 assert.equal(requests[0].options.credentials,'omit');
 assert.equal(requests[0].options.redirect,'error');
 assert.deepEqual(writes[0].contacts,[{callsign:'BG5ABC',uid:0,relay_uid:0,first_seen:1800000000,last_seen:1800000001,receptions:5}]);
 assert.equal(writes[0].styles[1].stamp_style,'CUSTOM');
 chunks=[fixture.slice(0,fixture.lastIndexOf('S BG5XYZ'))];
 await assert.rejects(restore(),/格式/);
 await assert.rejects(backup(),/格式/);
 assert.equal(requests.some(request=>request.options.method==='POST'),false);
 chunks=['X'.repeat(32769)];
 await assert.rejects(restore(),/32 KiB/);
 assert.equal(writes.length,1);
 assert.throws(()=>ctx.parseFmoCloudBook(fixture.replace('S BG5XYZ','S BG5ABC')),/格式/);
 assert.throws(()=>ctx.parseFmoCloudBook(fixture.replace('1800000000 1800000001','1800000002 1800000001')),/格式/);
 chunks=[fixture];
 await assert.rejects(backup(),/回读/);
 const upload=requests.at(-2);
 assert.equal(upload.url.href,'https://fmo.simy.live/stamp/backup?call=BI4TES&pk='+'A'.repeat(43));
 assert.equal(upload.options.headers['Content-Type'],'application/json');
 assert.deepEqual(JSON.parse(upload.options.body),{
  v:1,qso:[{c:'BG5ABC',f:1800000000,l:1800000005,n:6}],
  style:[{c:'BG5ABC',id:'G002'},{c:'BG5XYZ',id:'CUSTOM'},{c:'BG5ZZZ',id:'G001'}],
 });
 chunks=['BK 1 3\nQ BG5ABC 1800000000 1800000005 6\nS BG5ABC G002 1800000001\nS BG5XYZ CUSTOM 1800000000\nS BG5ZZZ G001 1799999999\n'];
 await backup();
 assert.match(reports.at(-1),/云端已确认/);
 status=404;
 chunks=['{"ok":false,"error":"没有备份或无权读取"}'];
 const beforeCancel=requests.length;
 await backup();
 assert.equal(requests.length,beforeCancel+1);
 assert.match(reports.at(-1),/取消/);
 confirm=true;
 await assert.rejects(backup(),/回读/);
 assert.equal(requests.at(-2).options.method,'POST');
});

require('node:test')('cloud backup reads learned styles on pages beyond the end of the contact list',async()=>{
 const start=html.indexOf('const fmoBookCallPattern=');
 const end=html.indexOf("$('fmoReadBook').onclick",start);
 assert.ok(start>=0&&end>start);
 const calls=[],styles=Array.from({length:9},(_,i)=>({callsign:'BG5AB'+i,stamp_style:'G001'}));
 const ctx=vm.createContext({
  api:async path=>{
   const page=calls.length;
   calls.push(path);
   return {contacts_available:true,total:0,contacts_capacity:64,contacts:[],
           styles_available:true,styles_total:9,styles:styles.slice(page*8,page*8+8)};
  },
 });
 vm.runInContext(html.slice(start,end),ctx);
 const book=await ctx.readFmoBook(true);
 assert.equal(book.styles.length,9);
 assert.equal(book.contacts.length,0);
 assert.deepEqual(calls,['/api/fmo?book=0&styles=1','/api/fmo?book=1&styles=1']);
});

require('node:test')('outgoing Link JPEG is fitted and compressed before it reaches the device',async()=>{
 const start=html.indexOf('async function prepareLinkCard(');
 const end=html.indexOf("$('fmoLinkCardFile').onchange",start);
 assert.ok(start>=0&&end>start);
 const attempts=[],revoked=[];
 const canvas={getContext:()=>({fillRect(){},drawImage(){}})};
 class Image {
  naturalWidth=4000;
  naturalHeight=3000;
  set src(value){assert.equal(value,'blob:original');this.onload()}
 }
 const ctx=vm.createContext({
  Image,URL:{createObjectURL:()=>'blob:original',revokeObjectURL:url=>revoked.push(url)},
  document:{createElement:()=>canvas},
  encodeBackground:async(c,quality)=>{
   attempts.push([c.width,c.height,quality]);
   return {size:c.width>520?25000:13000,type:'image/jpeg'};
  },
 });
 vm.runInContext(html.slice(start,end),ctx);
 const jpeg=await ctx.prepareLinkCard({size:5000000});
 assert.equal(jpeg.size,13000);
 assert.deepEqual(attempts[0],[640,480,.84]);
 assert.deepEqual(attempts.at(-1),[480,360,.84]);
 assert.deepEqual(revoked,['blob:original']);
 await assert.rejects(ctx.prepareLinkCard({size:13*1024*1024}),/12 MiB/);
});

require('node:test')('QSO history presents peer confirmation separately from relay receipt',async()=>{
 const start=html.indexOf("$('fmoReadLinkQso').onclick");
 const end=html.indexOf('let localLinkCard',start);
 assert.ok(start>=0&&end>start);
 const button={},list={replaceChildren(...nodes){this.children=nodes}};
 const calls=[];
 const result=['peer_confirmed','reply_broker_ack'];
 const ctx=vm.createContext({
  $:id=>({fmoReadLinkQso:button,fmoLinkQsoRecords:list})[id],
  fmoOperation:fn=>fn(), say(){},
  document:{createElement:tag=>{assert.equal(tag,'li');return {}}},
  api:async path=>{
   calls.push(path);
   return {total:9,records:Array.from({length:calls.length===1?8:1},(_,i)=>({
    result:result[i%2],callsign:'BG5ABC',utc:1800000000,relay_uid:99,
   }))};
  },
 });
 vm.runInContext(html.slice(start,end),ctx);
 await button.onclick();
 assert.deepEqual(calls,['/api/fmo?qso=0','/api/fmo?qso=1']);
 assert.equal(list.children.length,9);
 assert.match(list.children[0].textContent,/对方已确认/);
 assert.match(list.children[1].textContent,/中继已收到本机回执/);
});
