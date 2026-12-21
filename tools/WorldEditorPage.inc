R"PAGE(<!doctype html>
<html lang="ko"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover, interactive-widget=resizes-content">
<title>openTrainSim 세계 편집기</title>
<style>
:root{--bg:#14171b;--panel:#1d2127;--line:#2c323a;--text:#d8dde3;--dim:#8a939e;--accent:#4aa3ff;--warn:#e0a83a;--err:#ef5b5b;--ok:#5bc97a}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--text);font:13px/1.45 system-ui,"Noto Sans KR",sans-serif;display:grid;grid-template-columns:230px 1fr 290px;grid-template-rows:auto 1fr auto;height:100vh}
header{grid-column:1/4;display:flex;gap:6px;align-items:center;padding:6px 10px;border-bottom:1px solid var(--line);background:var(--panel);flex-wrap:wrap}
header h1{font-size:14px;margin:0 10px 0 0;font-weight:600}#part{color:var(--dim);margin-right:auto}
button,select,input{background:#2a3038;color:var(--text);border:1px solid var(--line);border-radius:5px;padding:4px 9px;font:inherit}
button{cursor:pointer}button:hover{border-color:var(--accent)}button.on{background:var(--accent);color:#06121f;border-color:var(--accent)}button.primary{background:#2f6f3f;border-color:#3d8f52}
input[type=number]{width:80px}input[type=checkbox]{width:auto}
#left{border-right:1px solid var(--line);overflow:auto;padding:6px}#left input{width:100%;margin-bottom:6px}
#parts div{padding:2px 6px;border-radius:4px;cursor:pointer;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}#parts div:hover{background:#2a3038}#parts div.cur{background:#24405f}
#parts .sec{color:var(--dim)}
canvas{width:100%;height:100%;display:block;background:#0f1215}
#right{border-left:1px solid var(--line);overflow:auto;padding:8px}#right h3{margin:4px 0 8px;font-size:13px}
#right label{display:flex;justify-content:space-between;align-items:center;gap:6px;margin:4px 0}#right label span{color:var(--dim)}
#right .row{display:flex;gap:6px;flex-wrap:wrap;margin-top:8px}
footer{grid-column:1/4;padding:4px 10px;border-top:1px solid var(--line);background:var(--panel);max-height:20vh;overflow:auto;font-size:12px}
.ok{color:var(--ok)}.err{color:var(--err)}.warn{color:var(--warn)}.dim{color:var(--dim)}
#legend{position:absolute;left:240px;bottom:60px;background:#1d2127cc;border:1px solid var(--line);border-radius:6px;padding:4px 8px;font-size:11px;color:var(--dim);pointer-events:none}
body{height:100dvh;grid-template-rows:auto minmax(0,1fr) auto;grid-template-columns:230px minmax(0,1fr) 290px;touch-action:manipulation}
canvas{touch-action:none;min-width:0;min-height:0;user-select:none;-webkit-user-select:none;-webkit-touch-callout:none}
.mobile,.compact{display:none}
@media(max-width:1000px),(any-pointer:coarse){
  .mobile:not([hidden]){display:flex;align-items:center;gap:6px}
  button,input,select,#parts div{min-height:44px;min-width:44px}
  input,select{font-size:16px;max-width:70%}
  #left input{max-width:100%}#parts div{line-height:40px}
  header{flex-wrap:nowrap;overflow-x:auto;white-space:nowrap;scroll-padding:10px}
  header>*{flex:none}header h1,header>.dim,#legend{display:none}
  #part{order:1}#spacing{width:130px}
  #right{overflow-wrap:anywhere}
}
@media(max-width:1000px){
  body{grid-template-columns:minmax(0,1fr);padding:env(safe-area-inset-top) env(safe-area-inset-right) env(safe-area-inset-bottom) env(safe-area-inset-left)}
  header,footer{grid-column:1}
  .compact{display:block}
  #left,#right{display:none;position:fixed;z-index:2;top:58px;bottom:env(safe-area-inset-bottom);background:var(--panel);width:min(92vw,360px);box-shadow:0 10px 30px #0009;overscroll-behavior:contain}
  #left{left:env(safe-area-inset-left)}#right{right:env(safe-area-inset-right)}
  #left.open,#right.open{display:block;top:calc(58px + env(safe-area-inset-top))}
  .close{float:right;position:sticky;top:0;z-index:1}
  #left input{width:calc(100% - 58px)}
  #right h3:first-child{min-height:44px;line-height:44px}
}
</style></head><body>
<header><h1>세계 편집기</h1><span id="part">시설을 고르세요</span>
<button class="compact" data-panel="left" aria-expanded="false">시설</button>
<button class="compact" data-panel="right" aria-expanded="false">속성</button>
<button id="finish" hidden>끝내기</button>
<span class="dim">도구</span>
<button data-mode="select" class="on" title="고르기·끌기 (Esc)">고르기</button>
<button data-mode="signal" title="선로를 눌러 신호기">신호기</button>
<button data-mode="platform" title="선로를 따라 끌어 승강장">승강장</button>
<button data-mode="turnout" title="선로를 눌러 분기기">분기기</button>
<button data-mode="neutral" title="선로를 따라 끌어 절연구간">절연구간</button>
<button data-mode="sign" title="선로를 눌러 표지">표지</button>
<button data-mode="object" title="눌러서 오브젝트">오브젝트</button>
<button data-mode="track" title="눌러 점을 찍고 두 번 눌러 끝">선로</button>
<button id="blocks" title="신호기 자리에서 선로를 나누고 폐색을 다시 묶음">폐색 계산</button>
<button id="undo" title="Ctrl+Z">되돌리기</button>
<button id="fit" title="전체 보기 (F)">전체</button>
<button class="primary" id="save" title="Ctrl+S">저장</button>
<button class="mobile" id="cancel">취소</button><button class="mobile" id="deleteSel">지우기</button>
<label class="mobile">선로 간격 <input id="spacing" type="range" min="1" max="40" step="0.1"><output id="factor"></output></label></header>
<div id="left"><button class="compact close">닫기</button><input id="filter" placeholder="시설 찾기"><div id="parts"></div></div>
<canvas id="plan"></canvas>
<div id="right"><button class="compact close">닫기</button><h3>속성</h3><div id="props" class="dim">고른 것이 없습니다.</div></div>
<footer id="status">불러오는 중…</footer>
<div id="legend">휠: 확대 · Shift+휠: 선로 간격 늘이기 · 오른쪽 끌기: 이동 · Del: 지우기 · 색: 폐색</div>
<script>
'use strict';
window.onerror=(m,src,l,c)=>{document.getElementById('status').innerHTML='<span class="err">스크립트 오류: '+m+' ('+l+':'+c+')</span>';};
const H={'X-OTS-Editor':'1'},$=id=>document.getElementById(id);
const FILES=['topology.json','geometry.json','signals.json','signs.json','platforms.json','blocks.json','objects.json','attributes.json','ports.json','interlocking.json','references.json'];
const KEY={'topology.json':'edges','signals.json':'signals','signs.json':'signs','platforms.json':'platforms','blocks.json':'blocks','objects.json':'objects','ports.json':'ports','interlocking.json':'routes'};
// turnout grade (번수) → lead radius (√(R/2G)) and the diverging speed (km/h)
const GRADES={8:25,10:35,12:45,15:55,18:70,20:80};const GAUGE=1.435;
let parts=[],part=null,model=null,heads={},assets=[],geo=null,undo=[],mode='select',sel=null,dragging=null,pending=null;
let view={x:0,y:0,s:1,r:0,k:1},cv=$('plan'),cx=cv.getContext('2d');
async function api(path,body){const r=await fetch(path,{method:body===undefined?'GET':'POST',headers:H,body:body===undefined?undefined:JSON.stringify(body)});return r.json();}
function status(html){$('status').innerHTML=html;}
function esc(s){return String(s).replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]));}

// ---------------------------------------------------------------- files ↔ model
function parse(text){ // JSON with // comments (whole lines and after values outside strings)
  if(!text.trim())return null;
  let out='',inStr=false;
  for(let i=0;i<text.length;i++){const c=text[i];
    if(inStr){out+=c;if(c==='\\'){out+=text[++i];}else if(c==='"')inStr=false;continue;}
    if(c==='"'){inStr=true;out+=c;continue;}
    if(c==='/'&&text[i+1]==='/'){while(i<text.length&&text[i]!=='\n')i++;out+='\n';continue;}
    out+=c;}
  return JSON.parse(out.replace(/,\s*([\]}])/g,'$1'));}
function header(text){const m=text.match(/^(\s*\/\/[^\n]*\n)+/);return m?m[0]:'';}
function compact(o){return JSON.stringify(o).replace(/":/g,'": ').replace(/,"/g,', "').replace(/^\{/,'{ ').replace(/\}$/,' }');}
function serialize(name){
  const d=model[name];if(!d)return '';
  let body='{\n',keys=Object.keys(d);
  keys.forEach((k,i)=>{const v=d[k];body+='  '+JSON.stringify(k)+': ';
    if(Array.isArray(v))body+=v.length?'[\n'+v.map(x=>'    '+compact(x)).join(',\n')+'\n  ]':'[]';
    else if(v&&typeof v==='object'&&(name==='geometry.json'||k==='edges'))body+='{\n'+Object.entries(v).map(([a,b])=>'    '+JSON.stringify(a)+': '+compact(b)).join(',\n')+'\n  }';
    else body+=compact(v);
    body+=i+1<keys.length?',\n':'\n';});
  return (heads[name]||'')+body+'}\n';}
function files(){const f={};for(const n of FILES){if(model[n]!==undefined)f[n]=model[n]?serialize(n):'';}return f;}
function arr(name){const k=KEY[name];if(!model[name])model[name]={};if(!model[name][k])model[name][k]=[];return model[name][k];}
function snapshot(){undo.push(JSON.stringify(model));if(undo.length>100)undo.shift();}

// ---------------------------------------------------------------- loading, preview
async function loadParts(){const r=await api('/api/parts');parts=r.parts;document.title='세계 편집기 — '+r.world;listParts();status('세계 '+esc(r.world)+': 부분 '+parts.length+'개');}
function listParts(){const f=$('filter').value.trim().toLowerCase();$('parts').innerHTML=parts.filter(p=>!f||p.id.toLowerCase().includes(f)).map(p=>`<div class="${p.section?'sec':''} ${part&&part.id===p.id?'cur':''}" data-id="${esc(p.id)}" title="${esc(p.id)}">${esc(p.id.split('.').pop())}</div>`).join('');}
$('filter').oninput=listParts;
$('parts').onclick=e=>{const d=e.target.closest('[data-id]');if(d){panel(null);openPart(d.dataset.id);}};
async function openPart(id){
  if(part&&undo.length&&!confirm('저장하지 않은 편집을 버릴까요?'))return;
  const r=await api('/api/part?id='+encodeURIComponent(id));dragging=null;part=r;assets=r.assets;model={};heads={};undo=[];sel=null;
  for(const n of FILES){const t=r.files[n]||'';heads[n]=header(t)||'';try{model[n]=parse(t);}catch(e){model[n]=null;status('<span class="err">'+n+': '+esc(e.message)+'</span>');}}
  $('part').textContent=r.id+'  ('+r.dir+')';listParts();geo=null;await preview(true);
  // every edge's start written out (as compiled): one that took its start from a neighbour would
  // move with it when the neighbour is split or bent
  const ge=model['geometry.json']?.edges;if(ge&&geo?.edges)for(const [name,g] of Object.entries(geo.edges)){const x=ge[name];if(x&&!x.start){x.start=g.start.map(v=>round(v,4));x.azimuth=round(g.azimuth,8);}}
  props();}
// positions a few mm past an edge's end (a split's rounding: rail and plan lengths) back onto it
function clampOffsets(){if(!geo?.edges)return false;let n=0;const len=e=>geo.edges[e]?.length;
  const fix=(o,keys)=>{const L=len(o.edge);if(L===undefined)return;for(const k of keys)if(o[k]!==undefined&&o[k]>L&&o[k]<=L+0.05){o[k]=Math.floor(L*1000)/1000;n++;}};
  for(const x of model['signals.json']?.signals||[])fix(x,['offset']);for(const x of model['signs.json']?.signs||[])fix(x,['offset']);
  for(const x of model['objects.json']?.objects||[])fix(x,['offset','to']);for(const x of model['platforms.json']?.platforms||[])fix(x,['from','to']);
  for(const x of model['signs.json']?.neutralSections||[])fix(x,['from','to']);
  for(const r of model['references.json']?.references||[])for(const iv of r.intervals||[])fix(iv,['lo','hi']);
  return n>0;}
let previewVersion=0;
async function preview(fit){
  if(!part)return;
  const version=++previewVersion;
  let r=await api('/api/preview',{id:part.id,files:files()});
  if(version!==previewVersion)return;
  if(r.edges&&Object.keys(r.edges).length){
    geo=r;
    if(clampOffsets()){
      r=await api('/api/preview',{id:part.id,files:files()});
      if(version!==previewVersion)return;
      if(r.edges&&Object.keys(r.edges).length)geo=r;}
  }else if(!geo)geo=r;
  if(r.ok)stale.clear();lastOk=!!r.ok;
  if(sel?.kind==='edge'&&!$('props').contains?.(document.activeElement))props();
  if(fit)fitView();
  let h=(r.ok?'<span class="ok">컴파일 성공</span>':'<span class="err">컴파일 실패</span>')+` <span class="dim">(${r.ms} ms`+(r.otherErrors||r.otherWarnings?`, 다른 부분 오류 ${r.otherErrors} · 경고 ${r.otherWarnings}`:'')+')</span>';
  for(const e of r.errors)h+='<div class="err">'+esc(e)+'</div>';
  for(const w of r.warnings)h+='<div class="warn">'+esc(w)+'</div>';
  status(h);draw();}
function schedule(){previewVersion++;clearTimeout(pending);pending=setTimeout(()=>preview(false),350);}
function changed(){draw();props();schedule();}

// ---------------------------------------------------------------- geometry helpers (plane: x east, y north)
function E(name){return geo&&geo.edges[name];}
function edgeNames(){return (model['topology.json']?.edges||[]).map(e=>e.id);}
function interp(edge,s){ // position, heading (unit) and plan distance at rail distance s
  const g=E(edge);if(!g)return null;const p=g.pts;s=Math.max(0,Math.min(g.length,s));
  let i=0;while(i<p.length-2&&p[i+1][2]<s)i++;
  const a=p[i],b=p[i+1]||a,t=b[2]>a[2]?(s-a[2])/(b[2]-a[2]):0;
  let dx=b[0]-a[0],dy=b[1]-a[1];const l=Math.hypot(dx,dy)||1;dx/=l;dy/=l;
  return {x:a[0]+(b[0]-a[0])*t,y:a[1]+(b[1]-a[1])*t,dx,dy,plan:a[3]+(b[3]-a[3])*t};}
function nearest(x,y,maxDist){ // the nearest edge point: {edge,s,dist,side(+1 right of forward)}
  let best=null;if(!geo)return null;
  for(const [name,g] of Object.entries(geo.edges)){const p=g.pts;
    for(let i=0;i+1<p.length;i++){const ax=p[i][0],ay=p[i][1],bx=p[i+1][0],by=p[i+1][1];
      const vx=bx-ax,vy=by-ay,l2=vx*vx+vy*vy;let t=l2>0?((x-ax)*vx+(y-ay)*vy)/l2:0;t=Math.max(0,Math.min(1,t));
      const fx=ax+vx*t,fy=ay+vy*t,d=Math.hypot(x-fx,y-fy);
      if(!best||d<best.dist){const cross=vx*(y-ay)-vy*(x-ax);best={edge:name,s:p[i][2]+(p[i+1][2]-p[i][2])*t,dist:d,side:cross>0?-1:1};}}}
  return best&&best.dist<=maxDist?best:null;}
function at(edge,s,lateral){const q=interp(edge,s);if(!q)return null;return {x:q.x+q.dy*lateral,y:q.y-q.dx*lateral,dx:q.dx,dy:q.dy};} // lateral + right of forward
function nodeOf(edge,end){const e=(model['topology.json']?.edges||[]).find(x=>x.id===edge);return e?(end==='start'?e.from:e.to):null;}
function nodePos(node){for(const e of model['topology.json']?.edges||[]){const g=E(e.id);if(!g)continue;
  if(e.from===node)return {x:g.pts[0][0],y:g.pts[0][1]};if(e.to===node){const l=g.pts[g.pts.length-1];return {x:l[0],y:l[1]};}}return null;}
function isPort(node){return (model['ports.json']?.ports||[]).some(p=>{const [e,end]=p.at.split('.');return nodeOf(e,end)===node;});}
function nextId(list,prefix){let n=1;const ids=new Set(list.map(x=>x.id));while(ids.has(prefix+n))n++;return prefix+n;}
function nextNode(){const used=new Set();for(const e of model['topology.json']?.edges||[]){used.add(e.from);used.add(e.to);}let n=1;while(used.has('n'+n))n++;return 'n'+n;}

// geometry.json horizontal elements ⇄ curvature: radius > 0 bends right
function elemsOf(edge){return (model['geometry.json']?.edges?.[edge]?.horizontal)||[];}
function headingAt(list,az0deg,p){ // radians clockwise from north at plan distance p (curvature 1/radius, + right)
  let th=az0deg*Math.PI/180,acc=0;for(const el of list){const L=Math.min(el.length,Math.max(0,p-acc));if(L<=0)break;
    if(el.type==='arc')th+=L/el.radius;else if(el.type==='clothoid'){const k0=el.radius0?1/el.radius0:0,k1=el.radius1?1/el.radius1:0;th+=k0*L+(k1-k0)*L*L/(2*el.length);}
    acc+=el.length;}return th;}
function splitElems(list,p){ // at plan distance p → [before, after]
  const a=[],b=[];let acc=0;
  for(const el of list){const L=el.length;
    if(acc+L<=p+1e-9){a.push(el);}else if(acc>=p-1e-9){b.push(el);}
    else{const t=p-acc;
      if(el.type==='clothoid'){const k0=el.radius0?1/el.radius0:0,k1=el.radius1?1/el.radius1:0,km=k0+(k1-k0)*t/L;const rm=Math.abs(km)<1e-12?0:1/km;
        a.push({type:'clothoid',length:t,radius0:el.radius0,radius1:rm});b.push({type:'clothoid',length:L-t,radius0:rm,radius1:el.radius1});}
      else{a.push({...el,length:t});b.push({...el,length:L-t});}}
    acc+=L;}
  return [a,b];}
function splitVertical(list,p){const a=[],b=[];let acc=0;
  for(const el of list||[]){const L=el.length;
    if(acc+L<=p+1e-9)a.push(el);else if(acc>=p-1e-9)b.push(el);
    else{const t=p-acc;if(el.permille!==undefined){a.push({...el,length:t});b.push({...el,length:L-t});}
      else{const m=el.permille0+(el.permille1-el.permille0)*t/L;a.push({length:t,permille0:el.permille0,permille1:m});b.push({length:L-t,permille0:m,permille1:el.permille1});}}
    acc+=L;}
  return [a,b];}
function splitCant(list,p){if(!list||!list.length)return [undefined,undefined];
  const v=x=>{let i=0;while(i<list.length-1&&list[i+1][0]<x)i++;const a=list[i],b=list[i+1]||a;return b[0]>a[0]?a[1]+(b[1]-a[1])*(x-a[0])/(b[0]-a[0]):a[1];};
  const a=list.filter(c=>c[0]<p).concat([[p,v(p)]]),b=[[0,v(p)]].concat(list.filter(c=>c[0]>p).map(c=>[c[0]-p,c[1]]));return [a,b];}
// an arc chain through points (plane), from a start heading: each arc ends exactly at the next point
function fitChain(pts,az0,precision){ // az: radians clockwise from north
  const el=[];let th=az0;
  for(let i=0;i+1<pts.length;i++){const dx=pts[i+1][0]-pts[i][0],dy=pts[i+1][1]-pts[i][1],c=Math.hypot(dx,dy);if(c<1e-6)continue;
    const phi=Math.atan2(dx,dy);let d=phi-th;while(d>Math.PI)d-=2*Math.PI;while(d<-Math.PI)d+=2*Math.PI;const D=2*d;
    if(Math.abs(D)<1e-7){el.push({type:'straight',length:+c.toFixed(precision??4)});}
    else{const L=c*D/(2*Math.sin(D/2));el.push({type:'arc',length:+L.toFixed(precision??4),radius:+(L/D).toFixed(precision??3)});}
    th+=D;}
  return {elems:el,end:th};}
function round(v,d){return +(+v).toFixed(d===undefined?2:d);}
// A smooth alignment through points: every ~10 m kept (the 2 m samples carry rounding and a drag's
// unevenness; an arc chain through each of them swung back and forth), a tangent at each (the
// given headings at the two ends, else the direction from the point before to the point after),
// and between two points a biarc — two arcs meeting with one heading, ending exactly on the next
// point with its tangent. The heading never jumps, and the ends keep their place and direction.
function fitSmooth(pts,az0,az1,precision){
  if(pts.length<2)return [];
  const d=[0];for(let i=1;i<pts.length;i++)d.push(d[i-1]+Math.hypot(pts[i][0]-pts[i-1][0],pts[i][1]-pts[i-1][1]));
  const L=d.at(-1),n=Math.max(1,Math.round(L/10)),P=[];
  for(let k=0,j=0;k<=n;k++){const t=L*k/n;while(j<pts.length-2&&d[j+1]<t)j++;const f=d[j+1]>d[j]?(t-d[j])/(d[j+1]-d[j]):0;
    P.push([pts[j][0]+(pts[j+1][0]-pts[j][0])*f,pts[j][1]+(pts[j+1][1]-pts[j][1])*f]);}
  for(let pass=0;pass<2&&P.length>3;pass++)for(let i=1;i<P.length-1;i++)for(const c of [0,1])P[i][c]=(P[i-1][c]+2*P[i][c]+P[i+1][c])/4;
  const th=P.map((p,i)=>i===0?az0:i===P.length-1?(az1??Math.atan2(p[0]-P[i-1][0],p[1]-P[i-1][1])):Math.atan2(P[i+1][0]-P[i-1][0],P[i+1][1]-P[i-1][1]));
  const wrap=a=>{while(a>Math.PI)a-=2*Math.PI;while(a<-Math.PI)a+=2*Math.PI;return a;},out=[],pr=precision??9;
  const arc=(p,t,q)=>{const wx=q[0]-p[0],wy=q[1]-p[1],c=Math.hypot(wx,wy);if(c<1e-6)return;const phi=wrap(Math.atan2(wx,wy)-t),D=2*phi;
    if(Math.abs(D)<1e-9)out.push({type:'straight',length:+c.toFixed(pr)});else{const len=c*D/(2*Math.sin(D/2));out.push({type:'arc',length:+len.toFixed(pr),radius:+(len/D).toFixed(pr)});}};
  for(let i=0;i+1<P.length;i++){const p1=P[i],p2=P[i+1],t1=[Math.sin(th[i]),Math.cos(th[i])],t2=[Math.sin(th[i+1]),Math.cos(th[i+1])];
    const v=[p2[0]-p1[0],p2[1]-p1[1]],vv=v[0]*v[0]+v[1]*v[1],vt=v[0]*(t1[0]+t2[0])+v[1]*(t1[1]+t2[1]),a=2*(1-(t1[0]*t2[0]+t1[1]*t2[1]));
    const dd=Math.abs(a)<1e-9?vv/(2*Math.max(vt,1e-9)):(-vt+Math.sqrt(vt*vt+a*vv))/a; // equal legs of the biarc
    const m=[(p1[0]+dd*t1[0]+p2[0]-dd*t2[0])/2,(p1[1]+dd*t1[1]+p2[1]-dd*t2[1])/2];
    arc(p1,th[i],m);const tm=Math.atan2(m[0]-(p1[0]+dd*t1[0]),m[1]-(p1[1]+dd*t1[1]));
    arc(m,Math.hypot(m[0]-p1[0]-dd*t1[0],m[1]-p1[1]-dd*t1[1])<1e-9?th[i]:tm,p2);}
  return out;}

// ---------------------------------------------------------------- edits
function startHeight(edge){const g=model['geometry.json']?.edges?.[edge];return g&&g.start?g.start[2]:null;}
function heightAt(edge){ // the start height of an edge, following inherited starts back
  const seen=new Set();let e=edge;while(e&&!seen.has(e)){seen.add(e);const h=startHeight(e);if(h!==null)return h;
    const n=nodeOf(e,'start');const prev=(model['topology.json'].edges||[]).find(x=>x.to===n||x.from===n&&x.id!==e);e=prev?prev.id:null;}
  return 0;}
// splits `edge` at rail distance s: [first, second] names; every reference follows
let stale=new Set(); // edges whose lines are older than their geometry (until the next good preview)
function splitEdge(edge,s){
  if(stale.has(edge)){status('<span class="warn">'+edge+': 미리보기가 끝난 뒤 다시 해 주세요</span>');return null;}
  const g=E(edge),topo=model['topology.json'],t=topo.edges.find(x=>x.id===edge);if(!g||!t)return null;
  if(s<0.5||s>g.length-0.5)return null;
  const q=interp(edge,s),p=q.plan,nb=nextId(topo.edges,'e'),node=nextNode();
  const ge=model['geometry.json'].edges,old=ge[edge]||{};
  const [ha,hb]=splitElems(old.horizontal||[],p),[va,vb]=splitVertical(old.vertical,p),[ca,cb]=splitCant(old.cant,p);
  const h0=old.start?old.start[2]:heightAt(edge);let hgt=h0;
  for(const v of va){hgt+=v.permille!==undefined?v.length*v.permille/1000:v.length*(v.permille0+v.permille1)/2000;}
  ge[edge]={...old,horizontal:ha};if(va.length)ge[edge].vertical=va;else delete ge[edge].vertical;if(ca)ge[edge].cant=ca;
  const g0=E(edge),az0=old.azimuth!==undefined?old.azimuth:g0.azimuth;
  const azS=headingAt(old.horizontal||[],az0,p);
  ge[nb]={start:[round(q.x,4),round(q.y,4),round(hgt,4)],azimuth:round(azS*180/Math.PI,8),horizontal:hb};
  if(vb.length)ge[nb].vertical=vb;if(cb)ge[nb].cant=cb;
  stale.add(edge);stale.add(nb);
  const to=t.to;t.to=node;topo.edges.splice(topo.edges.indexOf(t)+1,0,{id:nb,from:node,to});
  const ren=port=>port===edge+'.end'?nb+'.end':port;
  for(const w of topo.switches||[])for(const k of ['toe','normal','reverse'])if(w[k])w[k]=ren(w[k]);
  for(const x of topo.transitions||[]){x.from=ren(x.from);x.to=ren(x.to);}
  for(const x of model['ports.json']?.ports||[])x.at=ren(x.at);
  // (rail and plan lengths: the two parts come out a few mm off s, so what stands at the split
  // keeps 1–2 cm inside either part)
  const lenB=g.length-s-0.02,inA=v=>Math.min(v,Math.floor((s-0.01)*100)/100),inB=v=>Math.max(0,Math.min(lenB,v));
  const move=(x,key)=>{if(x.edge!==edge)return;if(x[key]>s){x.edge=nb;x[key]=round(inB(x[key]-s));}else x[key]=round(inA(x[key]));};
  for(const x of model['signals.json']?.signals||[])move(x,'offset');
  for(const x of model['signs.json']?.signs||[])move(x,'offset');
  for(const x of model['objects.json']?.objects||[]){if(x.edge!==edge)continue;
    if(x.to!==undefined&&x.offset<s&&x.to>s){ // a run across the split: two runs
      const every=x.every||0,k=every>0?Math.ceil((s-x.offset)/every):0,first=x.offset+k*every;
      if(first<=x.to){const y={...x,id:nextId(model['objects.json'].objects,'o'),edge:nb,offset:round(first-s),to:round(x.to-s)};model['objects.json'].objects.push(y);}
      x.to=round(first-every);}
    else if(x.offset>s){x.edge=nb;x.offset=round(inB(x.offset-s));if(x.to!==undefined)x.to=round(inB(x.to-s));}else if(x.to!==undefined)x.to=round(inA(x.to));}
  for(const x of model['platforms.json']?.platforms||[]){if(x.edge!==edge)continue;
    if(x.from>=s){x.edge=nb;x.from=round(inB(x.from-s));x.to=round(inB(x.to-s));}else if(x.to>s){ // across: keep the longer side
      if(s-x.from>=x.to-s)x.to=round(inA(s));else{x.edge=nb;x.from=0;x.to=round(inB(x.to-s));}}}
  for(const x of model['signs.json']?.neutralSections||[]){if(x.edge!==edge)continue;
    if(x.from>=s){x.edge=nb;x.from=round(inB(x.from-s));x.to=round(inB(x.to-s));}
    else if(x.to>s){model['signs.json'].neutralSections.push({id:nextId(model['signs.json'].neutralSections,'n'),edge:nb,from:0,to:round(inB(x.to-s))});x.to=round(inA(s));}}
  for(const b of model['blocks.json']?.blocks||[])if(b.edges.includes(edge))b.edges.push(nb);
  // routes: the two parts in the way the path runs (from the edge before it, or for the first
  // edge from its entry signal's facing — and only the part from the signal on)
  const from0=t.from;
  for(const r of model['interlocking.json']?.routes||[]){const i=r.path.indexOf(edge);if(i<0)continue;
    let forward,parts;
    if(i>0){const prev=r.path[i-1];forward=nodeOf(prev,'end')===from0||nodeOf(prev,'start')===from0;parts=forward?[edge,nb]:[nb,edge];}
    else{const sg=(model['signals.json']?.signals||[]).find(x=>x.id===r.entry);forward=!sg||sg.facing!=='backward';
      const on=sg?sg.edge:edge;parts=forward?(on===nb?[nb]:[edge,nb]):(on===edge?[edge]:[nb,edge]);}
    if(i===r.path.length-1&&i>0){} // (the last edge: both parts, the path runs to its end)
    r.path.splice(i,1,...parts);}
  const at_=model['attributes.json'];if(at_&&at_.edges&&at_.edges[edge])at_.edges[nb]={...at_.edges[edge]};
  for(const ref of model['references.json']?.references||[]){const add=[];
    for(const iv of ref.intervals||[]){if(iv.edge!==edge)continue;const lo=iv.lo??0,hi=iv.hi??g.length,toEnd=iv.hi===undefined||hi>=g.length-0.02;
      const cAt=x=>iv.c0+(iv.c1-iv.c0)*(x-lo)/(hi-lo);
      if(hi<=s){if(hi>=s-0.02)iv.hi=round(inA(hi));continue;}
      if(lo>=s){iv.edge=nb;iv.lo=round(inB(lo-s));if(toEnd)delete iv.hi;else iv.hi=round(inB(hi-s));if(!iv.lo)delete iv.lo;continue;}
      const cs=round(cAt(s),6),y={...iv,edge:nb,c0:cs,c1:iv.c1};delete y.lo;if(toEnd)delete y.hi;else y.hi=round(inB(hi-s));add.push(y);iv.hi=round(inA(s));iv.c1=cs;}
    ref.intervals.push(...add);}
  return [edge,nb,node];}
// removes an edge and what stands on it
function deleteEdge(edge){
  const topo=model['topology.json'];topo.edges=topo.edges.filter(e=>e.id!==edge);delete model['geometry.json'].edges[edge];
  const on=x=>x.edge!==edge,port=p=>!p||!p.startsWith(edge+'.');
  if(topo.switches)topo.switches=topo.switches.filter(w=>port(w.toe)&&port(w.normal)&&port(w.reverse));
  if(topo.transitions)topo.transitions=topo.transitions.filter(x=>port(x.from)&&port(x.to));
  for(const [f,k] of [['signals.json','signals'],['signs.json','signs'],['objects.json','objects'],['platforms.json','platforms']])if(model[f]?.[k])model[f][k]=model[f][k].filter(on);
  if(model['signs.json']?.neutralSections)model['signs.json'].neutralSections=model['signs.json'].neutralSections.filter(on);
  if(model['ports.json']?.ports)model['ports.json'].ports=model['ports.json'].ports.filter(p=>port(p.at));
  for(const b of model['blocks.json']?.blocks||[])b.edges=b.edges.filter(e=>e!==edge);
  if(model['blocks.json']?.blocks)model['blocks.json'].blocks=model['blocks.json'].blocks.filter(b=>b.edges.length);
  if(model['interlocking.json']?.routes)model['interlocking.json'].routes=model['interlocking.json'].routes.filter(r=>!r.path.includes(edge));
  if(model['attributes.json']?.edges)delete model['attributes.json'].edges[edge];
  for(const ref of model['references.json']?.references||[])ref.intervals=(ref.intervals||[]).filter(on);}
// a turnout at rail distance s of `edge`: the diverging track leaves forward (or backward) to the right (or left)
function addTurnout(edge,s,grade,way,side,straight){
  const sp=splitEdge(edge,s);if(!sp)return status('<span class="err">선로 끝에서 0.5 m 안에는 분기기를 놓을 수 없습니다</span>');
  const [a,b,node]=sp,topo=model['topology.json'],ge=model['geometry.json'].edges;
  const q=interp(edge,s),R=2*GAUGE*grade*grade,ang=Math.atan(1/grade),lead=R*ang,nc=nextId(topo.edges,'e'),end=nextNode()+'x';
  const az=ge[b].azimuth*Math.PI/180+(way>0?0:Math.PI),sign=side;const sq=ge[b].start;
  const hb=ge[b].start[2];
  ge[nc]={start:[sq[0],sq[1],hb],azimuth:round(az*180/Math.PI,8),horizontal:[{type:'arc',length:round(lead,4),radius:round(sign*R,3)},{type:'straight',length:straight}]};
  topo.edges.push({id:nc,from:node,to:nextNode()});
  for(const bk of model['blocks.json']?.blocks||[])if(bk.edges.includes(a)){bk.edges.push(nc);break;} // (in the toe's block)
  if(!topo.switches)topo.switches=[];
  const w={id:nextId(topo.switches,'w'),toe:way>0?a+'.end':b+'.start',normal:way>0?b+'.start':a+'.end',reverse:nc+'.start',grade};
  topo.switches.push(w);
  if(!model['attributes.json'])model['attributes.json']={default:{}};if(!model['attributes.json'].edges)model['attributes.json'].edges={};
  model['attributes.json'].edges[nc]={...(model['attributes.json'].edges[a]||{}),maxSpeedKmh:GRADES[grade]||Math.round(grade*3.5)};
  delete model['attributes.json'].edges[nc].direction;
  return w;}
// moves a node: the edges at it bend smoothly to the new place (their far ends stay)
function keepV(old,newPlan){
  if(!old.vertical)return undefined;
  const total=old.vertical.reduce((a,v)=>a+v.length,0)||1;
  // lengths stretched, grades eased by as much: the end height stays (the node's neighbours meet it)
  const k=newPlan/total,g=x=>x===undefined?undefined:round(x/k,6);
  return old.vertical.map(v=>({...v,length:round(v.length*k,6),...(v.permille!==undefined?{permille:g(v.permille)}:{}),...(v.permille0!==undefined?{permille0:g(v.permille0),permille1:g(v.permille1)}:{})}));}
function minRadius(edge){
  let r=Infinity;
  for(const e of elemsOf(edge)){
    const radii=e.type==='arc'?[e.radius]:e.type==='clothoid'?[e.radius0,e.radius1]:[];
    for(const v of radii)if(v)r=Math.min(r,Math.abs(v));}
  return Number.isFinite(r)?round(r,3):'∞ (직선)';}
function reshapeEdge(edge,build){
  if(stale.has(edge)){status('<span class="warn">미리보기가 끝난 뒤 다시 해 주세요</span>');return false;}
  const g=E(edge),old=model['geometry.json']?.edges?.[edge];
  if(!old||!g||g.pts.length<2)return false;
  const azimuth=old.azimuth??g.azimuth,start=old.start??g.start;
  const horizontal=build(g.pts,azimuth);
  if(!horizontal?.length||horizontal.some(e=>!(e.length>0&&Number.isFinite(e.length))||e.type==='arc'&&!e.radius))return false;
  const vertical=keepV(old,horizontal.reduce((a,e)=>a+e.length,0));
  snapshot();
  model['geometry.json'].edges[edge]={start,azimuth,horizontal,vertical};
  stale.add(edge);changed();return true;}
function bentPoints(pts,s,dx,dy){
  const L=pts.at(-1)[2];
  if(!(s>0&&s<L)||(!dx&&!dy))return [];
  const moved=pts.map(([x,y,t])=>{
    const u=t<=s?t/s:(L-t)/(L-s),w=(u*u*(3-2*u))**2;
    return [x+w*dx,y+w*dy];});
  // Include the grab between samples, even on an edge shorter than the sample spacing.
  const i=pts.findIndex(p=>p[2]>=s),a=pts[i-1],b=pts[i];
  if(s-a[2]>1e-6&&b[2]-s>1e-6){
    const f=(s-a[2])/(b[2]-a[2]);
    moved.splice(i,0,[a[0]+(b[0]-a[0])*f+dx,a[1]+(b[1]-a[1])*f+dy]);}
  return moved;}
function bendEdge(edge,s,dx,dy){
  return reshapeEdge(edge,(pts,az)=>fitSmooth(bentPoints(pts,s,dx,dy),az*Math.PI/180,headingAt(elemsOf(edge),az,Infinity)));}
function smoothEdge(edge){
  return reshapeEdge(edge,(pts,az)=>{
    if(pts.length<3)return [];
    for(let pass=0;pass<6;pass++)pts=pts.map((p,i)=>i===0||i===pts.length-1?p:
      [0,1].map(k=>(pts[i-1][k]+2*p[k]+pts[i+1][k])/4));
    return fitSmooth(pts,az*Math.PI/180,headingAt(elemsOf(edge),az,Infinity));});}
function straightenEdge(edge){
  return reshapeEdge(edge,(pts,az)=>{
    const a=az*Math.PI/180,b=headingAt(elemsOf(edge),az,Infinity);
    const dx=pts.at(-1)[0]-pts[0][0],dy=pts.at(-1)[1]-pts[0][1];
    // Trim the same distance on both sides of each tangent intersection.
    const t=Math.min(30,Math.hypot(dx,dy)/8);
    if(t<1e-5)return [];
    const x=dx-t*(Math.sin(a)+Math.sin(b)),y=dy-t*(Math.cos(a)+Math.cos(b));
    const mid=Math.atan2(x,y),line={type:'straight',length:Math.hypot(x,y)-2*t};
    function fillet(angle){
      const turn=Math.atan2(Math.sin(angle),Math.cos(angle));
      if(Math.abs(turn)<1e-10){line.length+=2*t;return [];}
      const radius=t/Math.tan(turn/2);
      if(Math.abs(radius)<0.001)return null;
      return [{type:'arc',radius,length:radius*turn}];}
    const first=fillet(mid-a),last=fillet(b-mid);
    if(!first||!last){status('<span class="warn">끝 방향이 반대여서 원호를 연결할 수 없습니다</span>');return [];}
    return [...first,line,...last];});}
function moveNode(node,nx,ny){
  const topo=model['topology.json'],ge=model['geometry.json'].edges;
  for(const e of topo.edges){const g=E(e.id);if(!g||(e.from!==node&&e.to!==node))continue;
    if(stale.has(e.id))return status('<span class="warn">미리보기가 끝난 뒤 다시 해 주세요</span>');stale.add(e.id);
    const atStart=e.from===node,pts=g.pts.map(p=>[p[0],p[1]]),n=pts.length-1,L=g.pts[n][2]||1;
    const dx=nx-(atStart?pts[0][0]:pts[n][0]),dy=ny-(atStart?pts[0][1]:pts[n][1]);
    const moved=pts.map((p,i)=>{const w=atStart?1-g.pts[i][2]/L:g.pts[i][2]/L,ww=w*w*(3-2*w);return [p[0]+dx*ww,p[1]+dy*ww];});
    const old=ge[e.id]||{},h=old.start?old.start[2]:heightAt(e.id);
    // both ends keep their headings (the neighbours stay joined smoothly), the moved one its new place
    const az0=(old.azimuth??g.azimuth)*Math.PI/180,az1=headingAt(old.horizontal||[],old.azimuth??g.azimuth,Infinity);
    const el=fitSmooth(moved,az0,az1);
    ge[e.id]={start:[round(moved[0][0],4),round(moved[0][1],4),h],azimuth:round(az0*180/Math.PI,8),horizontal:el};
    const v=keepV(old,el.reduce((a,x)=>a+x.length,0));if(v)ge[e.id].vertical=v;
    // (a fixed start keeps its place; explicit so the edge no longer inherits a moved neighbour's)
    if(!ge[e.id].start[0]&&!ge[e.id].start[1])ge[e.id].start=[round(moved[0][0],4),round(moved[0][1],4),h];}
}
// a new track through clicked points (smoothed), its ends on nodes when clicked on them
function addTrack(points,fromNode,toNode){
  const topo=model['topology.json'],ge=model['geometry.json'].edges,id=nextId(topo.edges,'e');
  let p=points.map(q=>[q.x,q.y]);for(let k=0;k<3&&p.length>2;k++){const r=[p[0]];for(let i=0;i+1<p.length;i++){const a=p[i],b=p[i+1];r.push([a[0]*.75+b[0]*.25,a[1]*.75+b[1]*.25],[a[0]*.25+b[0]*.75,a[1]*.25+b[1]*.75]);}r.push(p[p.length-1]);p=r;}
  if(points[0].snap)p[0]=[points[0].x,points[0].y];
  const az0=Math.atan2(p[1][0]-p[0][0],p[1][1]-p[0][1]),f=fitChain(p,az0),from=fromNode||nextNode();
  topo.edges.push({id,from,to:'?'});const to=toNode||nextNode();topo.edges[topo.edges.length-1].to=to;
  const h=fromNode?heightAtNode(fromNode):0;
  ge[id]={start:[round(p[0][0],4),round(p[0][1],4),h],azimuth:round(az0*180/Math.PI,8),horizontal:f.elems};return id;}
function heightAtNode(node){for(const e of model['topology.json'].edges){const g=model['geometry.json'].edges[e.id];if(e.from===node&&g?.start)return g.start[2];}
  for(const e of model['topology.json'].edges)if(e.to===node||e.from===node)return heightAt(e.id);return 0;}
// blocks: every signal splits its edge (not at an end) and the edges between signals are a block
function autoBlocks(){
  snapshot();let n=0;const cut=new Set(),topo0=model['topology.json'];
  for(const sg of (model['signals.json']?.signals||[]).slice()){const g=E(sg.edge);if(!g||stale.has(sg.edge))continue;const t=topo0.edges.find(e=>e.id===sg.edge);
    if(sg.offset<=1)cut.add(t.from);else if(sg.offset>=g.length-1)cut.add(t.to);
    else{const sp=splitEdge(sg.edge,sg.offset);if(sp){n++;cut.add(sp[2]);}}} // (the signal stays at the end of the first part)
  const after=()=>{ // edges grouped through nodes that are not block limits
    const topo=model['topology.json'];
    for(const p of model['ports.json']?.ports||[]){const [e,end]=p.at.split('.');const nd=nodeOf(e,end);if(nd)cut.add(nd);}
    const parent={};const f=x=>parent[x]===x?x:(parent[x]=f(parent[x]));for(const e of topo.edges)parent[e.id]=e.id;
    const byNode={};for(const e of topo.edges)for(const nd of [e.from,e.to])(byNode[nd]=byNode[nd]||[]).push(e.id);
    for(const [nd,list] of Object.entries(byNode))if(!cut.has(nd))for(let i=1;i<list.length;i++)parent[f(list[i])]=f(list[0]);
    const groups={};for(const e of topo.edges)(groups[f(e.id)]=groups[f(e.id)]||[]).push(e.id);
    if(!model['blocks.json'])model['blocks.json']={};
    model['blocks.json'].blocks=Object.values(groups).map((edges,i)=>({id:'b'+(i+1),edges}));
    status(`폐색 ${model['blocks.json'].blocks.length}개 (신호기 자리에서 선로 ${n}개를 나눔)`);changed();};
  if(n)preview(false).then(after);else after();}

// ---------------------------------------------------------------- PSD objects of a platform
function psdObjects(pf,on){
  const objs=arr('objects.json'),frame=assets.find(a=>a.endsWith('/psd_frame.csv')),leaves=assets.find(a=>a.endsWith('/psd_leaves.animated'));
  model['objects.json'].objects=objs.filter(o=>!(o.platform===pf.id&&o.file.includes('psd_'))&&!(o.edge===pf.edge&&o.file===frame&&o.offset>=pf.from-10&&o.offset<=pf.to+10));
  if(!on||!frame||!leaves)return !!frame;
  const right=pf.side==='right'||pf.side==='both',n=Math.floor((pf.to-pf.from)/10);if(n<1)return true;
  const from=pf.to-10*n,first=right?from:from+10,last=right?pf.to-10:pf.to;
  const list=model['objects.json'].objects;
  list.push({id:nextId(list,'o'),file:frame,edge:pf.edge,offset:round(first),to:round(last),every:10,facing:right?'forward':'backward',x:1.7,y:1.15});
  list.push({id:nextId(list,'o'),file:leaves,edge:pf.edge,offset:round(first),to:round(last),every:10,facing:right?'forward':'backward',x:1.7,y:1.15,platform:pf.id});
  return true;}

// ---------------------------------------------------------------- drawing
// the view turned by view.r so the layout's main direction runs across (a track diagram)
function W(x,y){const dx=x-view.x,dy=y-view.y,c=Math.cos(view.r),s=Math.sin(view.r);return [(dx*c-dy*s)*view.s+cv.width/2,cv.height/2-(dx*s+dy*c)*view.s*view.k];}
function P(px,py){const u=(px-cv.width/2)/view.s,v=(cv.height/2-py)/(view.s*view.k),c=Math.cos(view.r),s=Math.sin(view.r);return {x:u*c+v*s+view.x,y:-u*s+v*c+view.y};}
function size(){const w=Math.max(1,Math.round(cv.clientWidth*devicePixelRatio)),h=Math.max(1,Math.round(cv.clientHeight*devicePixelRatio));if(cv.width!==w||cv.height!==h){cv.width=w;cv.height=h;}}
function fitView(){if(!geo||!geo.edges)return;size();
  // the main direction: the principal axis of all the points
  let n=0,mx=0,my=0;const all=[];for(const g of Object.values(geo.edges))for(const p of g.pts){all.push(p);mx+=p[0];my+=p[1];n++;}if(!n)return;mx/=n;my/=n;
  let sxx=0,syy=0,sxy=0;for(const p of all){const dx=p[0]-mx,dy=p[1]-my;sxx+=dx*dx;syy+=dy*dy;sxy+=dx*dy;}
  view.r=-0.5*Math.atan2(2*sxy,sxx-syy);view.s=1;view.k=1;view.x=mx;view.y=my;
  let a=[1e18,1e18,-1e18,-1e18];for(const p of all){const [u,v]=W(p[0],p[1]);a[0]=Math.min(a[0],u);a[1]=Math.min(a[1],v);a[2]=Math.max(a[2],u);a[3]=Math.max(a[3],v);}
  const c=P((a[0]+a[2])/2,(a[1]+a[3])/2);view.x=c.x;view.y=c.y;view.s=Math.min(cv.width/(a[2]-a[0]+60),cv.height/(a[3]-a[1]+60));
  // across stretched (a diagram: parallel tracks a few metres apart stand apart), at most 12×
  view.k=Math.max(1,Math.min(12,(cv.height*0.8)/((a[3]-a[1]+1)*view.s)));draw();}
function color(i){const h=(i*137.508)%360;return `hsl(${h},60%,62%)`;}
function blockOf(){const m={};(geo?.blocks||[]).forEach((b,i)=>b.edges.forEach(e=>m[e]=i));return m;}
function poly(edge,from,to,lat){const g=E(edge);if(!g)return [];const r=[];const s0=Math.max(0,from),s1=Math.min(g.length,to);
  const N=Math.max(2,Math.ceil((s1-s0)/2));for(let i=0;i<=N;i++){const q=at(edge,s0+(s1-s0)*i/N,lat);if(q)r.push(W(q.x,q.y));}return r;}
function stroke(pts,col,w,dash){if(pts.length<2)return;cx.beginPath();cx.moveTo(...pts[0]);for(const p of pts.slice(1))cx.lineTo(...p);cx.strokeStyle=col;cx.lineWidth=w;cx.setLineDash(dash||[]);cx.stroke();cx.setLineDash([]);}
function isSel(kind,obj){return sel&&sel.kind===kind&&sel.obj===obj;}
function draw(){
  $('spacing').value=view.k;$('factor').value=view.k.toFixed(1)+'×';
  $('deleteSel').disabled=!sel||sel.kind==='node';
  $('finish').disabled=dragging?.kind!=='track'||dragging.points.length<2;
  size();cx.setTransform(1,0,0,1,0,0);cx.clearRect(0,0,cv.width,cv.height);
  if(!geo||!model)return;const dpr=devicePixelRatio,bl=blockOf(),m=Math.max(1,view.s);
  // grid scale bar
  cx.fillStyle='#5a636e';cx.font=`${11*dpr}px system-ui`;let sb=10;while(sb*view.s<80*dpr)sb*=sb%3===1?2.5:2;cx.fillRect(20*dpr,cv.height-20*dpr,sb*view.s,2*dpr);cx.fillText(sb+' m',20*dpr,cv.height-26*dpr);
  // platforms (a band beside the track)
  for(const pf of model['platforms.json']?.platforms||[]){const sides=pf.side==='both'?[1,-1]:[pf.side==='right'?1:-1];
    for(const sd of sides){const a=poly(pf.edge,pf.from,pf.to,sd*3.7);cx.globalAlpha=0.55;stroke(a,isSel('platform',pf)?'#ffd166':'#8d99a6',Math.max(2,4*view.s));cx.globalAlpha=1;
      if(pf.screenDoors)stroke(poly(pf.edge,pf.from,pf.to,sd*1.7),'#4aa3ff',Math.max(1.5,0.4*view.s*dpr));}}
  // neutral sections
  for(const ns of model['signs.json']?.neutralSections||[])stroke(poly(ns.edge,ns.from,ns.to,0),isSel('neutral',ns)?'#fff':'#f2d14b',Math.max(4,1.2*view.s*dpr));
  // edges, coloured by block
  for(const [name,g] of Object.entries(geo.edges)){const pts=g.pts.map(p=>W(p[0],p[1]));const b=bl[name];
    stroke(pts,isSel('edge',name)?'#ffffff':b===undefined?'#c9d1d9':color(b),Math.max(1.5,(isSel('edge',name)?3:2)*dpr));
    if(view.s>0.6){const q=interp(name,g.length/2);if(q){const [x,y]=W(q.x,q.y);cx.fillStyle='#7f8a96';cx.fillText(name,x+4*dpr,y-4*dpr);}}}
  // nodes, ports, switches
  const nodes=new Set();for(const e of model['topology.json']?.edges||[]){nodes.add(e.from);nodes.add(e.to);}
  for(const nd of nodes){const p=nodePos(nd);if(!p)continue;const [x,y]=W(p.x,p.y);cx.fillStyle=isSel('node',nd)?'#ffd166':'#3a4350';cx.beginPath();cx.arc(x,y,3.2*dpr,0,7);cx.fill();}
  for(const pt of model['ports.json']?.ports||[]){const [e,end]=pt.at.split('.');const p=nodePos(nodeOf(e,end));if(!p)continue;const [x,y]=W(p.x,p.y);cx.strokeStyle='#4aa3ff';cx.lineWidth=1.5*dpr;cx.strokeRect(x-5*dpr,y-5*dpr,10*dpr,10*dpr);if(view.s>0.3){cx.fillStyle='#4aa3ff';cx.fillText(pt.name,x+7*dpr,y+12*dpr);}}
  for(const w of model['topology.json']?.switches||[]){if(!w.toe)continue;const [e,end]=w.toe.split('.');const p=nodePos(nodeOf(e,end));if(!p)continue;const [x,y]=W(p.x,p.y);
    cx.fillStyle=isSel('switch',w)?'#ffd166':'#ff8f5a';cx.beginPath();cx.moveTo(x,y-6*dpr);cx.lineTo(x+5*dpr,y+4*dpr);cx.lineTo(x-5*dpr,y+4*dpr);cx.fill();
    cx.fillText(w.id+(w.grade?' '+w.grade+'#':''),x+7*dpr,y-6*dpr);}
  // signals (a head on the left of the way it faces, a stem to the track)
  for(const sg of model['signals.json']?.signals||[]){const g=E(sg.edge);if(!g)continue;const f=sg.facing==='backward'?-1:1;
    const base=at(sg.edge,sg.offset,0),head=at(sg.edge,sg.offset,-f*2.8);if(!base)continue;const [bx,by]=W(base.x,base.y),[hx,hy]=W(head.x,head.y);
    cx.strokeStyle='#ddd';cx.lineWidth=1*dpr;cx.beginPath();cx.moveTo(bx,by);cx.lineTo(hx,hy);cx.stroke();
    const c={home:'#ef5b5b',starting:'#5bc97a',block:'#e0a83a',shunt:'#b38cff'}[sg.kind]||'#aaa',r=Math.max(3.5*dpr,1.2*view.s*dpr);
    cx.fillStyle=isSel('signal',sg)?'#ffffff':c;cx.beginPath();cx.arc(hx,hy,r,0,7);cx.fill();
    const [ax,ay]=W(head.x+head.dx*f*3,head.y+head.dy*f*3);cx.strokeStyle=c;cx.beginPath();cx.moveTo(hx,hy);cx.lineTo(ax,ay);cx.stroke();
    if(view.s>0.4){cx.fillStyle='#cfd6dd';cx.fillText(sg.id,hx+5*dpr,hy-5*dpr);}}
  for(const sn of model['signs.json']?.signs||[]){const f=sn.facing==='backward'?-1:1,q=at(sn.edge,sn.offset,-f*2.2);if(!q)continue;const [x,y]=W(q.x,q.y);
    cx.fillStyle=isSel('sign',sn)?'#fff':'#9fd3ff';cx.fillRect(x-3*dpr,y-3*dpr,6*dpr,6*dpr);if(view.s>0.8)cx.fillText(sn.kind+(sn.text?' '+sn.text:''),x+5*dpr,y+4*dpr);}
  for(const o of model['objects.json']?.objects||[]){const f=o.facing==='backward'?-1:1;const offs=o.every>0&&o.to!==undefined?Array.from({length:Math.floor((o.to-o.offset)/o.every)+1},(_,i)=>o.offset+i*o.every):[o.offset];
    for(const s of offs){const q=at(o.edge,s,f*(o.x||0));if(!q)continue;const [x,y]=W(q.x,q.y);cx.fillStyle=isSel('object',o)?'#fff':'#c77dff';cx.beginPath();cx.arc(x,y,2.4*dpr,0,7);cx.fill();}}
  // the track being drawn
  if(dragging?.kind==='bend'&&dragging.points)stroke(dragging.points.map(p=>W(...p)),'#ffd166',3*dpr);
  if(dragging&&dragging.kind==='track'){const pts=dragging.points.map(p=>W(p.x,p.y));if(dragging.hover)pts.push(W(dragging.hover.x,dragging.hover.y));stroke(pts,'#7cf',2*dpr,[6,4]);}
  if(dragging&&dragging.span){const d=dragging;stroke(poly(d.edge,Math.min(d.s0,d.s1),Math.max(d.s0,d.s1),d.kind==='platform'?d.side*3.7:0),'#ffd166',6*dpr);}
}
window.onresize=draw;
new ResizeObserver(draw).observe(cv);

// ---------------------------------------------------------------- picking and dragging
// what is under the pointer: everything measured on screen (the view is stretched across); ends
// of platforms and neutral sections first, then signals, signs, switches, objects, nodes; else the
// span of a platform or a neutral section, else the track
function pick(x,y,touch=false){const [mx,my]=W(x,y),tol=(touch?22:9)*devicePixelRatio;let best=null;
  const order={platform:0,neutral:0,signal:1,sign:1,switch:2,object:3,node:4};
  const cand=(kind,obj,wx,wy,extra)=>{const [px,py]=W(wx,wy),d=Math.hypot(px-mx,py-my);if(d>tol)return;
    const score=d+order[kind]*2.5;if(!best||score<best.score)best={kind,obj,d,score,...extra};};
  for(const pf of model['platforms.json']?.platforms||[]){const sides=pf.side==='both'?[1,-1]:[pf.side==='right'?1:-1];
    for(const sd of sides){const a=at(pf.edge,pf.from,sd*3.7),b=at(pf.edge,pf.to,sd*3.7);if(a)cand('platform',pf,a.x,a.y,{end:'from'});if(b)cand('platform',pf,b.x,b.y,{end:'to'});}}
  for(const ns of model['signs.json']?.neutralSections||[]){const a=at(ns.edge,ns.from,0),b=at(ns.edge,ns.to,0);if(a)cand('neutral',ns,a.x,a.y,{end:'from'});if(b)cand('neutral',ns,b.x,b.y,{end:'to'});}
  for(const sg of model['signals.json']?.signals||[]){const f=sg.facing==='backward'?-1:1,h=at(sg.edge,sg.offset,-f*2.8);if(h)cand('signal',sg,h.x,h.y);}
  for(const sn of model['signs.json']?.signs||[]){const f=sn.facing==='backward'?-1:1,h=at(sn.edge,sn.offset,-f*2.2);if(h)cand('sign',sn,h.x,h.y);}
  for(const w of model['topology.json']?.switches||[]){if(!w.toe)continue;const [e,end]=w.toe.split('.');const p=nodePos(nodeOf(e,end));if(p)cand('switch',w,p.x,p.y);}
  for(const o of model['objects.json']?.objects||[]){const f=o.facing==='backward'?-1:1,h=at(o.edge,o.offset,f*(o.x||0));if(h)cand('object',o,h.x,h.y);}
  for(const nd of new Set((model['topology.json']?.edges||[]).flatMap(e=>[e.from,e.to]))){const p=nodePos(nd);if(p)cand('node',nd,p.x,p.y);}
  if(best)return best;
  const nr=nearest(x,y,1e9);if(nr){const q=at(nr.edge,nr.s,0),[px,py]=W(q.x,q.y);
    for(const pf of model['platforms.json']?.platforms||[]){if(pf.edge!==nr.edge||nr.s<pf.from||nr.s>pf.to)continue;const sd=pf.side==='right'?1:-1,c=at(pf.edge,nr.s,sd*3.7),[cx_,cy_]=W(c.x,c.y);if(Math.hypot(cx_-mx,cy_-my)<tol*1.5)return {kind:'platform',obj:pf,end:'body'};}
    for(const ns of model['signs.json']?.neutralSections||[])if(ns.edge===nr.edge&&nr.s>=ns.from&&nr.s<=ns.to&&Math.hypot(px-mx,py-my)<tol)return {kind:'neutral',obj:ns,end:'body'};
    if(Math.hypot(px-mx,py-my)<tol)return {kind:'edge',obj:nr.edge};}
  return null;}
let pan=null;
cv.oncontextmenu=e=>e.preventDefault();
cv.onwheel=e=>{e.preventDefault();const r=cv.getBoundingClientRect(),px=(e.clientX-r.left)*devicePixelRatio,py=(e.clientY-r.top)*devicePixelRatio,a=P(px,py);
  if(e.shiftKey)view.k=Math.max(1,Math.min(40,view.k*Math.exp(-e.deltaY*0.0015)));else view.s*=Math.exp(-e.deltaY*0.0015);const b=P(px,py);view.x+=a.x-b.x;view.y+=a.y-b.y;draw();};
function mouse(e){const r=cv.getBoundingClientRect();return P((e.clientX-r.left)*devicePixelRatio,(e.clientY-r.top)*devicePixelRatio);}
function beginEdit(e){const m=mouse(e),touch=e.pointerType==='touch';
  if(e.button===2||e.button===1){pan={x:e.clientX,y:e.clientY,vx:view.x,vy:view.y};return;}
  const nr0=nearest(m.x,m.y,1e9),nr=nr0&&(()=>{const q=at(nr0.edge,nr0.s,0),[a,b]=W(q.x,q.y),[c,d]=W(m.x,m.y);return Math.hypot(a-c,b-d)<(touch?24:12)*devicePixelRatio?nr0:null;})();
  if(mode==='select'){const p=pick(m.x,m.y,touch);sel=p?{kind:p.kind,obj:p.obj}:null;
    if(p&&p.kind==='node'&&isPort(p.obj)){status('<span class="warn">경계 포트의 노드는 옮길 수 없습니다(이웃 부분과 이어진 자리)</span>');props();draw();return;}
    if(p?.kind==='edge'){
      if(stale.has(p.obj))status('<span class="warn">미리보기가 끝난 뒤 다시 해 주세요</span>');
      else dragging={kind:'bend',edge:p.obj,s:nr0.s,start:m};}
    if(p&&['signal','sign','object','platform','neutral','node'].includes(p.kind)){dragging={kind:'move',what:p,start:m,orig:JSON.parse(JSON.stringify(p.obj&&typeof p.obj==='object'?p.obj:{})),s0:nr0?.s??0};}
    props();draw();return;}
  if(mode==='track'){const node=pickNode(m,touch);const pt=node?{...nodePos(node),snap:true,node}:{x:m.x,y:m.y};
    if(!dragging||dragging.kind!=='track')dragging={kind:'track',points:[pt]};else dragging.points.push(pt);
    if(dragging.points.length>1&&node){finishTrack();}draw();return;}
  if(!nr)return status('<span class="warn">선로 위를 누르세요</span>');
  if(mode==='platform'||mode==='neutral'){dragging={kind:mode,span:true,edge:nr.edge,s0:nr.s,s1:nr.s,side:nr.side};return;}
  snapshot();
  if(mode==='signal'){const list=arr('signals.json'),f=nr.side>0?'backward':'forward';const sg={id:nextId(list,'s'),edge:nr.edge,offset:round(nr.s),facing:f,kind:'block',aspects:5};list.push(sg);sel={kind:'signal',obj:sg};}
  else if(mode==='sign'){const list=arr('signs.json');const sn={id:nextId(list,'g'),edge:nr.edge,offset:round(nr.s),facing:nr.side>0?'backward':'forward',kind:'stop'};list.push(sn);sel={kind:'sign',obj:sn};}
  else if(mode==='object'){const file=$('objFile')?.value||assets[0];if(!file)return status('<span class="err">이 패키지의 assets/에 모델이 없습니다</span>');
    const list=arr('objects.json'),q=interp(nr.edge,nr.s),lat=nr.side*nr.dist;const o={id:nextId(list,'o'),file,edge:nr.edge,offset:round(nr.s),facing:'forward',x:round(lat),y:0};list.push(o);sel={kind:'object',obj:o};}
  else if(mode==='turnout'){const g=+($('tGrade')?.value||10),way=+($('tWay')?.value||1),side=+($('tSide')?.value||1),len=+($('tLen')?.value||40);const w=addTurnout(nr.edge,nr.s,g,way,side,len);if(w)sel={kind:'switch',obj:w};}
  changed();};
function pickNode(m,touch){const tol=(touch?22:10)*devicePixelRatio,[x,y]=W(m.x,m.y);let best=null;for(const nd of new Set((model['topology.json']?.edges||[]).flatMap(e=>[e.from,e.to]))){const p=nodePos(nd);if(!p)continue;const [u,v]=W(p.x,p.y),d=touch?Math.hypot(u-x,v-y):Math.hypot(p.x-m.x,p.y-m.y)*view.s;if(d<tol&&(!best||d<best.d))best={nd,d};}return best?.nd;}
function finishTrack(){const d=dragging;dragging=null;if(!d||d.points.length<2)return draw();snapshot();
  const id=addTrack(d.points,d.points[0].node,d.points[d.points.length-1].node);sel={kind:'edge',obj:id};changed();}
function moveEdit(e){if(pan){const du=(e.clientX-pan.x)*devicePixelRatio/view.s,dv=(e.clientY-pan.y)*devicePixelRatio/view.s,c=Math.cos(view.r),s=Math.sin(view.r);view.x=pan.vx-(du*c-dv*s/view.k);view.y=pan.vy-(-du*s-dv*c/view.k);draw();return;}
  if(!dragging||!model)return;const m=mouse(e);
  if(dragging.kind==='bend'){
    const d=dragging;d.dx=m.x-d.start.x;d.dy=m.y-d.start.y;
    d.points=bentPoints(E(d.edge).pts,d.s,d.dx,d.dy);draw();return;}
  if(dragging.kind==='track'){dragging.hover=m;draw();return;}
  if(dragging.span){const nr=nearest(m.x,m.y,1e9);if(nr&&nr.edge===dragging.edge)dragging.s1=nr.s;draw();return;}
  if(dragging.kind==='move'){const w=dragging.what,o=w.obj;
    if(w.kind==='node'){dragging.to=m;draw();const p=W(m.x,m.y);cx.fillStyle='#ffd166';cx.beginPath();cx.arc(p[0],p[1],5*devicePixelRatio,0,7);cx.fill();return;}
    const nr=nearest(m.x,m.y,1e9);if(!nr)return;
    if(['signal','sign','object'].includes(w.kind)){if(w.kind!=='object'||nr.edge===o.edge||true){o.edge=nr.edge;const d=nr.s-o.offset;o.offset=round(nr.s);if(o.to!==undefined)o.to=round(o.to+d);}}
    else if(nr.edge===o.edge){const g=E(o.edge);const key=w.end==='body'?null:w.end;
      if(key){o[key]=round(Math.max(0,Math.min(g.length,nr.s)));if(o.from>o.to)[o.from,o.to]=[o.to,o.from];}
      else{const d=nr.s-dragging.s0,len=dragging.orig.to-dragging.orig.from,f=Math.max(0,Math.min(g.length-len,dragging.orig.from+d));o.from=round(f);o.to=round(f+len);}}
    dragging.moved=true;draw();props();}};
function endEdit(){if(pan){pan=null;return;}const d=dragging;if(!d||d.kind==='track')return;dragging=null;
  if(d.kind==='bend'){if(!d.points?.length||!bendEdge(d.edge,d.s,d.dx,d.dy))draw();return;}
  if(d.span){if(Math.abs(d.s1-d.s0)<2)return draw();snapshot();const from=round(Math.min(d.s0,d.s1)),to=round(Math.max(d.s0,d.s1));
    if(d.kind==='platform'){const list=arr('platforms.json');const pf={id:nextId(list,'p'),edge:d.edge,from,to,side:d.side>0?'right':'left'};list.push(pf);sel={kind:'platform',obj:pf};}
    else{const s=model['signs.json']||(model['signs.json']={});if(!s.neutralSections)s.neutralSections=[];const ns={id:nextId(s.neutralSections,'n'),edge:d.edge,from,to};s.neutralSections.push(ns);sel={kind:'neutral',obj:ns};}
    changed();return;}
  if(d.kind==='move'){if(d.what.kind==='node'&&d.to){snapshot();moveNode(d.what.obj,d.to.x,d.to.y);changed();return;}
    if(d.moved){
      const obj=d.what.obj,edited={...obj};
      Object.assign(obj,d.orig);snapshot();Object.assign(obj,edited);
      const pf=d.what.kind==='platform'&&d.what.obj;if(pf&&pf.screenDoors)psdObjects(pf,true);changed();}}};
// Defer touch taps until release. Once multiple contacts meet, all must lift before editing.
const pointers=new Map();
let press=null,hold=null,navigating=false;
function rollbackDrag(){
  pan=null;
  if(dragging?.kind==='track')return;
  if(dragging?.kind==='move'){
    if(dragging.moved)Object.assign(dragging.what.obj,dragging.orig);
    props();
  }
  dragging=null;draw();
}
function abortGesture(){
  clearTimeout(hold);press=null;pointers.clear();navigating=false;rollbackDrag();
}
function pair(){
  const [a,b]=pointers.values(),r=cv.getBoundingClientRect();
  return {x:((a.clientX+b.clientX)/2-r.left)*devicePixelRatio,
          y:((a.clientY+b.clientY)/2-r.top)*devicePixelRatio,
          distance:Math.max(1,Math.hypot(a.clientX-b.clientX,a.clientY-b.clientY))};
}
cv.onpointerdown=e=>{
  if(!model)return;
  cv.setPointerCapture(e.pointerId);
  pointers.set(e.pointerId,e);
  if(pointers.size>1){
    clearTimeout(hold);press=null;navigating=true;rollbackDrag();return;
  }
  if(e.pointerType!=='touch'){beginEdit(e);return;}
  e.preventDefault();
  press=e;
  hold=setTimeout(()=>{press=null;navigating=true;sel=null;props();draw();},550);
};
cv.onpointermove=e=>{
  if(!pointers.has(e.pointerId)){
    if(!pointers.size&&e.pointerType!=='touch'&&dragging?.kind==='track')moveEdit(e);
    return;
  }
  const old=pointers.size===2?pair():null;
  pointers.set(e.pointerId,e);
  if(navigating){
    if(!old)return;
    const next=pair(),anchor=P(old.x,old.y);
    view.s=Math.max(1e-6,Math.min(1e6,view.s*next.distance/old.distance));
    const current=P(next.x,next.y);
    view.x+=anchor.x-current.x;view.y+=anchor.y-current.y;draw();return;
  }
  if(press){
    if(Math.hypot(e.clientX-press.clientX,e.clientY-press.clientY)<6)return;
    clearTimeout(hold);
    if(['select','platform','neutral'].includes(mode))beginEdit(press);
    press=null;
  }
  moveEdit(e);
};
cv.onpointerup=e=>{
  if(!pointers.delete(e.pointerId))return;
  clearTimeout(hold);
  if(navigating){if(!pointers.size)navigating=false;return;}
  if(press){beginEdit(press);press=null;}
  endEdit();
};
cv.onpointercancel=cv.onlostpointercapture=e=>{
  if(pointers.has(e.pointerId))abortGesture();
};
window.addEventListener('blur',abortGesture);
cv.ondblclick=e=>{
  if(e.pointerType==='touch'||dragging?.kind!=='track')return;
  const pts=dragging.points;
  if(pts.length>2)pts.pop(); // The first click already placed the endpoint.
  finishTrack();
};
window.onkeydown=e=>{if(e.target.tagName==='INPUT'||e.target.tagName==='SELECT')return;
  if(e.key==='Escape')cancelEdit();
  if(e.key==='Enter'&&dragging?.kind==='track')finishTrack();
  if((e.key==='Delete'||e.key==='Backspace')&&sel){remove();e.preventDefault();}
  if(e.key==='f'||e.key==='F')fitView();
  if(e.ctrlKey&&e.key==='z'){doUndo();e.preventDefault();}
  if(e.ctrlKey&&e.key==='s'){doSave();e.preventDefault();}};
function remove(){if(!sel)return;snapshot();const o=sel.obj;
  const drop=(file,key)=>{if(model[file]?.[key])model[file][key]=model[file][key].filter(x=>x!==o);};
  if(sel.kind==='signal')drop('signals.json','signals');else if(sel.kind==='sign')drop('signs.json','signs');else if(sel.kind==='object')drop('objects.json','objects');
  else if(sel.kind==='neutral')drop('signs.json','neutralSections');
  else if(sel.kind==='platform'){psdObjects(o,false);drop('platforms.json','platforms');}
  else if(sel.kind==='switch')drop('topology.json','switches');
  else if(sel.kind==='edge')deleteEdge(o);
  sel=null;changed();}
function doUndo(){if(!undo.length)return;
  const before=model['geometry.json']?.edges;
  model=JSON.parse(undo.pop());
  for(const [id,g] of Object.entries(model['geometry.json']?.edges||{}))
    if(JSON.stringify(g)!==JSON.stringify(before?.[id]))stale.add(id);
  sel=null;changed();}
let lastOk=true;
async function doSave(){if(!part)return;if(!lastOk&&!confirm('컴파일 오류가 있습니다. 그래도 저장할까요?'))return;const r=await api('/api/save',{id:part.id,files:files()});
  if(r.ok){undo=[];status('<span class="ok">저장했습니다</span> '+(r.written.length?esc(r.written.join(', ')):'(바뀐 파일 없음)')+' <span class="dim">— 이전 파일은 패키지 옆 &lt;패키지&gt;.bak/</span>');}else status('<span class="err">'+esc(r.error)+'</span>');}
$('undo').onclick=doUndo;$('save').onclick=doSave;$('fit').onclick=fitView;$('blocks').onclick=()=>model&&autoBlocks();
function panel(id){
  for(const b of document.querySelectorAll('[data-panel]')){
    const open=b.dataset.panel===id;
    $(b.dataset.panel).classList.toggle('open',open);
    b.setAttribute('aria-expanded',String(open));
  }
}
for(const b of document.querySelectorAll('[data-panel]'))b.onclick=()=>panel($(b.dataset.panel).classList.contains('open')?null:b.dataset.panel);
for(const b of document.querySelectorAll('.close'))b.onclick=()=>panel(null);
$('spacing').oninput=e=>{view.k=+e.target.value;draw();};
$('deleteSel').onclick=remove;
$('finish').onclick=finishTrack;
function cancelEdit(){panel(null);setMode('select');}
$('cancel').onclick=cancelEdit;
function setMode(m){abortGesture();mode=m;dragging=null;
  $('finish').hidden=m!=='track';
  if(m==='track')$('finish').scrollIntoView({inline:'nearest',block:'nearest'});
  draw();for(const b of document.querySelectorAll('[data-mode]'))b.classList.toggle('on',b.dataset.mode===m);props();}
for(const b of document.querySelectorAll('[data-mode]'))b.onclick=()=>setMode(b.dataset.mode);

// ---------------------------------------------------------------- properties panel
function field(label,key,obj,type,opts){const v=obj[key];
  if(type==='select')return `<label><span>${label}</span><select data-k="${key}">${opts.map(o=>`<option value="${esc(o[0])}" ${String(v)===String(o[0])?'selected':''}>${esc(o[1])}</option>`).join('')}</select></label>`;
  if(type==='check')return `<label><span>${label}</span><input type="checkbox" data-k="${key}" ${v?'checked':''}></label>`;
  return `<label><span>${label}</span><input data-k="${key}" type="${type||'text'}" step="any" value="${v===undefined?'':esc(v)}"></label>`;}
function props(){const el=$('props');
  if(!model){el.innerHTML='시설을 고르세요.';return;}
  let h='';
  if(mode==='turnout')h+=`<h3>새 분기기</h3><label><span>번수</span><select id="tGrade">${Object.keys(GRADES).map(g=>`<option ${g==='10'?'selected':''} value="${g}">${g}번 (분기 ${GRADES[g]} km/h)</option>`).join('')}</select></label>
    <label><span>갈래 방향</span><select id="tWay"><option value="1">edge 정방향</option><option value="-1">역방향</option></select></label>
    <label><span>갈래 쪽</span><select id="tSide"><option value="1">오른쪽</option><option value="-1">왼쪽</option></select></label>
    <label><span>뒤 직선 (m)</span><input id="tLen" type="number" value="40"></label><p class="dim">선로를 누르면 그 자리에서 나누고 분기선을 냅니다. 리드 반경 = 2·궤간·번수².</p>`;
  if(mode==='object')h+=`<h3>새 오브젝트</h3><label><span>모델</span><select id="objFile">${assets.map(a=>`<option>${esc(a)}</option>`).join('')}</select></label><p class="dim">누른 자리(선로에서 옆 거리 x)에 놓습니다.</p>`;
  if(mode==='track')h+='<p class="dim">점을 차례로 누르고, 끝내기 버튼이나 Enter, 마우스 더블클릭으로 끝냅니다. 노드를 누르면 거기에 잇습니다(분기는 분기기 도구로).</p>';
  if(mode==='platform'||mode==='neutral')h+='<p class="dim">선로를 따라 끌어서 만듭니다. 승강장은 누른 쪽에 생깁니다.</p>';
  if(mode==='signal')h+='<p class="dim">선로를 누르면 신호기를 놓습니다. 누른 쪽의 반대 방향을 향합니다(신호기는 진행 방향 왼쪽).</p>';
  if(!sel){el.innerHTML=h||'고른 것이 없습니다.';bind();return;}
  const o=sel.obj;
  if(sel.kind==='signal')h+='<h3>신호기 '+esc(o.id)+'</h3>'+field('id','id',o)+field('선로','edge',o,'select',edgeNames().map(e=>[e,e]))+field('위치 (m)','offset',o,'number')+field('향함','facing',o,'select',[['forward','정방향'],['backward','역방향']])+field('종류','kind',o,'select',[['home','장내'],['starting','출발'],['block','폐색'],['shunt','입환']])+field('현시 수','aspects',o,'select',[[2,'2'],[3,'3'],[4,'4'],[5,'5']])+field('선번호','track',o);
  else if(sel.kind==='sign')h+='<h3>표지 '+esc(o.id)+'</h3>'+field('위치 (m)','offset',o,'number')+field('향함','facing',o,'select',[['forward','정방향'],['backward','역방향']])+field('종류','kind',o,'select',[['stop','정지위치'],['speed','속도제한'],['neutral_warning','절연구간 예고'],['neutral_off','타행'],['neutral_start','절연구간'],['neutral_on','역행'],['buffer','차막이']])+field('글자','text',o);
  else if(sel.kind==='platform')h+='<h3>승강장 '+esc(o.id)+'</h3>'+field('선로','edge',o,'select',edgeNames().map(e=>[e,e]))+field('시작 (m)','from',o,'number')+field('끝 (m)','to',o,'number')+field('쪽','side',o,'select',[['left','왼쪽'],['right','오른쪽'],['both','양쪽']])+field('스크린도어','screenDoors',o,'check')+'<p class="dim">스크린도어를 켜면 이 패키지의 스크린도어 모델(psd_frame, psd_leaves)을 10 m마다 함께 놓고, 끄면 지웁니다.</p>';
  else if(sel.kind==='neutral')h+='<h3>절연구간 '+esc(o.id)+'</h3>'+field('선로','edge',o,'select',edgeNames().map(e=>[e,e]))+field('시작 (m)','from',o,'number')+field('끝 (m)','to',o,'number')+'<div class="row"><button id="nsSigns">예고·타행·역행 표지 놓기</button></div>';
  else if(sel.kind==='object')h+='<h3>오브젝트 '+esc(o.id)+'</h3>'+field('모델','file',o,'select',assets.map(a=>[a,a]))+field('위치 (m)','offset',o,'number')+field('되풀이 끝 (m)','to',o,'number')+field('간격 (m)','every',o,'number')+field('향함','facing',o,'select',[['forward','정방향'],['backward','역방향']])+field('옆 x (m)','x',o,'number')+field('높이 y (m)','y',o,'number')+field('회전 yaw (°)','yaw',o,'number')+field('승강장 묶기','platform',o,'select',[['','없음'],...(model['platforms.json']?.platforms||[]).map(p=>[p.id,p.id])])+field('신호기 묶기','signal',o,'select',[['','없음'],...(model['signals.json']?.signals||[]).map(s=>[s.id,s.id])]);
  else if(sel.kind==='switch')h+='<h3>분기기 '+esc(o.id)+'</h3>'+field('번수','grade',o,'select',Object.keys(GRADES).map(g=>[g,g+'번']))+`<p class="dim">선단 ${esc(o.toe)} · 정위 ${esc(o.normal)} · 반위 ${esc(o.reverse)}</p><p class="dim">번수를 바꾸면 분기선 속도 제한(${esc(o.reverse.split('.')[0])})도 바뀝니다.</p>`;
  else if(sel.kind==='edge'){const g=E(o),a=model['attributes.json']?.edges?.[o]||{};h+='<h3>선로 '+esc(o)+'</h3>'+`<p class="dim">길이 ${g?g.length.toFixed(1):'?'} m · ${esc(nodeOf(o,'start'))} → ${esc(nodeOf(o,'end'))}</p>`+
    `<p>최소 곡선 반경 (m) ${minRadius(o)}</p><div class="row"><button id="straighten">곧게 펴기</button><button id="smooth">부드럽게</button></div>`+
    `<label><span>최고 속도 (km/h)</span><input data-a="maxSpeedKmh" type="number" value="${a.maxSpeedKmh??''}"></label><label><span>방향</span><select data-a="direction"><option value="">(기본)</option>${['both','forward','backward'].map(d=>`<option ${a.direction===d?'selected':''}>${d}</option>`).join('')}</select></label>`;}
  else if(sel.kind==='node')h+='<h3>노드 '+esc(o)+'</h3><p class="dim">끌어서 옮기면 닿은 선로가 따라 휩니다(먼 끝은 그대로).</p>';
  h+='<div class="row"><button id="del">지우기 (Del)</button></div>';el.innerHTML=h;bind();}
function bind(){const o=sel&&sel.obj;
  for(const inp of $('props').querySelectorAll('[data-k]'))inp.onchange=()=>{snapshot();const k=inp.dataset.k;let v=inp.type==='checkbox'?inp.checked:inp.value;
    if(inp.type==='number'){v=inp.value===''?undefined:+inp.value;}if(['aspects','grade'].includes(k))v=+v;
    if(v===undefined||v==='')delete o[k];else o[k]=v;
    if(sel.kind==='platform'&&k==='screenDoors'){if(!v)delete o.screenDoors;if(!psdObjects(o,!!v)&&v)status('<span class="warn">이 패키지에 스크린도어 모델(psd_frame.csv)이 없어 승강장 표시만 켰습니다</span>');}
    if(sel.kind==='switch'&&k==='grade'){const e=o.reverse.split('.')[0];const at_=model['attributes.json']||(model['attributes.json']={});if(!at_.edges)at_.edges={};at_.edges[e]={...(at_.edges[e]||{}),maxSpeedKmh:GRADES[v]};}
    changed();};
  for(const inp of $('props').querySelectorAll('[data-a]'))inp.onchange=()=>{snapshot();const at_=model['attributes.json']||(model['attributes.json']={});if(!at_.edges)at_.edges={};const a=at_.edges[o]||(at_.edges[o]={});const k=inp.dataset.a;
    if(inp.value==='')delete a[k];else a[k]=inp.type==='number'?+inp.value:inp.value;if(!Object.keys(a).length)delete at_.edges[o];changed();};
  if($('straighten'))$('straighten').onclick=()=>straightenEdge(o);
  if($('smooth'))$('smooth').onclick=()=>smoothEdge(o);
  if($('del'))$('del').onclick=remove;
  if($('nsSigns'))$('nsSigns').onclick=()=>{snapshot();const ns=o,list=arr('signs.json'),g=E(ns.edge);
    for(const [off,kind] of [[ns.from-200,'neutral_warning'],[ns.from-50,'neutral_off'],[ns.from,'neutral_start'],[ns.to+50,'neutral_on']])if(off>=0&&off<=g.length)list.push({id:nextId(list,'g'),edge:ns.edge,offset:round(off),facing:'forward',kind});changed();};
  for(const id of ['tGrade','tWay','tSide','tLen','objFile'])if($(id))$(id).onchange=()=>{};}

window.dbg=()=>({model,geo});
loadParts().then(()=>{const id=decodeURIComponent(location.hash.slice(1));if(id)openPart(id);});
</script></body></html>)PAGE"
