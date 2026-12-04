// ots_editor: a browser editor for native routes (docs/route-format.md "브라우저 편집기").
//
//   ots_editor <route.json> [--port 8090]
//
// Serves a local page (127.0.0.1 only) with the route file's text, the built route's plan and
// profile, and buttons that check (build without saving) and save it (the old file kept as
// .bak). Clicking the plan inserts a structure or station at that chainage. Building is the
// game's own buildNativeRoute, so what the page shows is what the game will load; its design
// rule warnings come back with it.
#include "bve/ObjectLibrary.hpp"
#include "net/HTTPServer.hpp"
#include "phx/core/Log.hpp"
#include "route/NativeRoute.hpp"
#include "util/JSON.hpp"
#include "util/Text.hpp"

#include <chrono>
#include <csignal>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace ots;

namespace {

extern const char* const kPage;

std::string q(std::string_view s) {
    std::string o = "\"";
    for (const char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) o += std::format("\\u{:04x}", int(c));
            else o += c;
        }
    }
    return o + "\"";
}
std::string n(double v) { return std::isfinite(v) ? std::format("{:.2f}", v) : "null"; }

struct Collected {
    std::vector<std::string> lines;
};
void collect(void* user, phx::log::Level level, std::string_view msg) {
    if (level >= phx::log::Level::Warn) static_cast<Collected*>(user)->lines.emplace_back(msg);
}

// The route built from `text`: {"ok", "error", "warnings", "length", "line": [[x, z, y, s]…], "stations", "limits"}.
std::string build(const std::string& text, const std::filesystem::path& file) {
    auto j = JSON::parse(text);
    if (!j) return std::format("{{\"ok\":false,\"error\":{}}}", q("JSON: " + j.error()));
    ObjectLibrary lib;
    Collected warnings;
    phx::log::setHook(&collect, &warnings);
    auto r = buildNativeRoute(*j, file, lib);
    phx::log::setHook(nullptr, nullptr);
    if (!r) return std::format("{{\"ok\":false,\"error\":{}}}", q(r.error()));
    const Route& route = r->route;
    const double len = route.endPosition();
    std::string o = std::format("{{\"ok\":true,\"length\":{},\"line\":[", n(len));
    const double step = std::max(10.0, len / 4000.0);
    for (double s = 0.0; s <= len; s += step) {
        const TrackPose p = route.poseAt(s);
        o += std::format("{}[{},{},{},{}]", s > 0.0 ? "," : "", n(p.position.x), n(p.position.z), n(p.position.y), n(s));
    }
    o += "],\"stations\":[";
    bool first = true;
    for (const Station& st : route.stations) {
        o += std::format("{}{{\"name\":{},\"at\":{}}}", first ? "" : ",", q(st.shownName()), n(st.trackPos));
        first = false;
    }
    o += "],\"limits\":[";
    first = true;
    for (const SpeedLimit& l : route.limits) {
        o += std::format("{}[{},{}]", first ? "" : ",", n(l.trackPos), std::isfinite(l.speed) ? n(l.speed * 3.6) : "null");
        first = false;
    }
    o += "],\"warnings\":[";
    first = true;
    for (const std::string& w : warnings.lines) {
        o += (first ? "" : ",") + q(w);
        first = false;
    }
    return o + "]}";
}

volatile std::sig_atomic_t gStop = 0;

} // namespace

int main(int argc, char** argv) {
    std::filesystem::path file;
    unsigned short port = 8090;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--port" && i + 1 < argc) port = static_cast<unsigned short>(std::atoi(argv[++i]));
        else file = a;
    }
    if (file.empty() || !std::filesystem::exists(file)) {
        std::fprintf(stderr, "usage: ots_editor <route.json> [--port 8090]\n");
        return 2;
    }
    file = std::filesystem::absolute(file);
    auto server = net::HTTPServer::start(
        "127.0.0.1", port,
        [&](const net::HTTPServer::Request& r) -> net::HTTPServer::Response {
            if (r.method == "GET" && (r.path == "/" || r.path == "/index.html")) return {200, "text/html; charset=utf-8", kPage};
            // the page's own requests only (a header other sites cannot send without asking)
            if (r.header("x-ots-editor") != "1") return {403, "text/plain", "forbidden"};
            if (r.method == "GET" && r.path == "/api/file") {
                const auto text = readTextFile(file);
                return {200, "application/json; charset=utf-8", std::format("{{\"name\":{},\"text\":{}}}", q(file.filename().string()), q(text.value_or("")))};
            }
            if (r.method == "POST" && r.path == "/api/check") return {200, "application/json; charset=utf-8", build(r.body, file)};
            if (r.method == "POST" && r.path == "/api/save") {
                const std::string result = build(r.body, file);
                if (result.starts_with("{\"ok\":false")) return {200, "application/json; charset=utf-8", result}; // not saved
                std::error_code ec;
                std::filesystem::copy_file(file, file.string() + ".bak", std::filesystem::copy_options::overwrite_existing, ec);
                std::ofstream out(file, std::ios::binary | std::ios::trunc);
                out << r.body;
                if (!out) return {500, "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"cannot write the file\"}"};
                phx::log::info("Saved {} ({} bytes)", file.string(), r.body.size());
                return {200, "application/json; charset=utf-8", result};
            }
            return {404, "text/plain", "not found"};
        },
        16u << 20);
    if (!server) return phx::log::error("ots_editor: {}", server.error()), 1;
    phx::log::info("Route editor: http://127.0.0.1:{}/  ({})", (*server)->port(), file.string());
    std::signal(SIGINT, [](int) { gStop = 1; });
    while (!gStop) {
        (*server)->poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return 0;
}

namespace {
const char* const kPage = R"PAGE(<!doctype html>
<html lang="ko"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>openTrainSim 노선 편집기</title>
<style>
:root{--bg:#14171b;--panel:#1d2127;--line:#2c323a;--text:#d8dde3;--dim:#8a939e;--accent:#4aa3ff;--warn:#e0a83a;--err:#ef5b5b;--ok:#5bc97a}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--text);font:14px/1.45 system-ui,"Noto Sans KR",sans-serif;display:grid;grid-template-columns:minmax(360px,42%) 1fr;grid-template-rows:auto 1fr auto;height:100vh}
header{grid-column:1/3;display:flex;gap:8px;align-items:center;padding:8px 12px;border-bottom:1px solid var(--line);background:var(--panel)}
header h1{font-size:15px;margin:0 12px 0 0;font-weight:600}header .file{color:var(--dim);margin-right:auto}
button{background:#2a3038;color:var(--text);border:1px solid var(--line);border-radius:6px;padding:5px 12px;cursor:pointer;font:inherit}button:hover{border-color:var(--accent)}button.primary{background:var(--accent);border-color:var(--accent);color:#06121f}
textarea{width:100%;height:100%;resize:none;border:0;border-right:1px solid var(--line);background:#101317;color:var(--text);font:13px/1.5 ui-monospace,"JetBrains Mono",monospace;padding:10px;tab-size:2;outline:none}
#views{display:grid;grid-template-rows:2fr 1fr;min-height:0}canvas{width:100%;height:100%;display:block;cursor:crosshair}
#plan{border-bottom:1px solid var(--line)}
footer{grid-column:1/3;padding:6px 12px;border-top:1px solid var(--line);background:var(--panel);max-height:22vh;overflow:auto;font-size:13px}
.ok{color:var(--ok)}.err{color:var(--err)}.warn{color:var(--warn)}
#menu{position:fixed;display:none;background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:6px;box-shadow:0 6px 24px #0008;z-index:2}
#menu div{padding:4px 10px;border-radius:4px;cursor:pointer}#menu div:hover{background:#2a3038}#menu .at{color:var(--dim);cursor:default}
</style></head><body>
<header><h1>노선 편집기</h1><span class="file" id="file"></span>
<button id="reload" title="파일을 다시 읽음">다시 읽기</button><button id="check" title="Ctrl+Enter">미리보기</button><button class="primary" id="save" title="Ctrl+S">저장</button></header>
<textarea id="text" spellcheck="false"></textarea>
<div id="views"><canvas id="plan"></canvas><canvas id="profile"></canvas></div>
<footer id="status">불러오는 중…</footer>
<div id="menu"></div>
<script>
const H={'X-OTS-Editor':'1'};const $=id=>document.getElementById(id);
let route=null,view={cx:0,cz:0,scale:0.05},drag=null;
async function api(path,body){const r=await fetch(path,{method:body===undefined?'GET':'POST',headers:H,body});return r.json();}
function status(html){$('status').innerHTML=html;}
function esc(s){return s.replace(/[&<>]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;'}[c]));}
function show(r,saved){
  if(!r.ok){status(`<span class="err">오류: ${esc(r.error)}</span>`);return;}
  route=r;const w=r.warnings.length;
  status(`<span class="ok">${saved?'저장함':'빌드됨'}</span> · 길이 ${(r.length/1000).toFixed(3)} km · 역 ${r.stations.length}`+(w?` · <span class="warn">설계기준 경고 ${w}</span><br>`+r.warnings.map(x=>`<span class="warn">· ${esc(x)}</span>`).join('<br>'):''));
  if(!saved)fit();draw();
}
function fit(){if(!route)return;let a=[1e18,1e18,-1e18,-1e18];for(const p of route.line){a[0]=Math.min(a[0],p[0]);a[1]=Math.min(a[1],p[1]);a[2]=Math.max(a[2],p[0]);a[3]=Math.max(a[3],p[1]);}
  const c=$('plan');view.cx=(a[0]+a[2])/2;view.cz=(a[1]+a[3])/2;view.scale=0.9*Math.min(c.clientWidth/Math.max(50,a[2]-a[0]),c.clientHeight/Math.max(50,a[3]-a[1]));}
function sizeCanvas(c){const d=devicePixelRatio||1;c.width=c.clientWidth*d;c.height=c.clientHeight*d;const g=c.getContext('2d');g.setTransform(d,0,0,d,0,0);return g;}
const toScreen=(x,z,c)=>[c.clientWidth/2+(x-view.cx)*view.scale,c.clientHeight/2-(z-view.cz)*view.scale];
const toWorld=(sx,sy,c)=>[view.cx+(sx-c.clientWidth/2)/view.scale,view.cz-(sy-c.clientHeight/2)/view.scale];
function draw(){
  const c=$('plan'),g=sizeCanvas(c);g.fillStyle='#14171b';g.fillRect(0,0,c.clientWidth,c.clientHeight);if(!route)return;
  // grid every 1 km (or 100 m when zoomed in)
  const step=view.scale>0.2?100:1000;g.strokeStyle='#1f242b';g.lineWidth=1;g.beginPath();
  const [x0,z1]=toWorld(0,0,c),[x1,z0]=toWorld(c.clientWidth,c.clientHeight,c);
  for(let x=Math.floor(x0/step)*step;x<x1;x+=step){const [sx]=toScreen(x,0,c);g.moveTo(sx,0);g.lineTo(sx,c.clientHeight);}
  for(let z=Math.floor(z0/step)*step;z<z1;z+=step){const [,sy]=toScreen(0,z,c);g.moveTo(0,sy);g.lineTo(c.clientWidth,sy);}g.stroke();
  g.strokeStyle='#4aa3ff';g.lineWidth=2;g.beginPath();route.line.forEach((p,i)=>{const [sx,sy]=toScreen(p[0],p[1],c);i?g.lineTo(sx,sy):g.moveTo(sx,sy);});g.stroke();
  g.font='12px system-ui';g.textBaseline='middle';
  for(const p of route.line){if(Math.abs(p[3]%1000)<(route.line[1]?route.line[1][3]:10)-1e-6&&p[3]>0){const [sx,sy]=toScreen(p[0],p[1],c);g.fillStyle='#8a939e';g.fillRect(sx-2,sy-2,4,4);g.fillText((p[3]/1000).toFixed(0)+'k',sx+6,sy);}}
  for(const s of route.stations){const p=at(s.at);if(!p)continue;const [sx,sy]=toScreen(p[0],p[1],c);g.fillStyle='#5bc97a';g.beginPath();g.arc(sx,sy,5,0,7);g.fill();g.fillStyle='#d8dde3';g.fillText(s.name,sx+8,sy-10);}
  drawProfile();
}
function at(s){if(!route)return null;let best=null;for(const p of route.line)if(!best||Math.abs(p[3]-s)<Math.abs(best[3]-s))best=p;return best;}
function drawProfile(){
  const c=$('profile'),g=sizeCanvas(c);g.fillStyle='#14171b';g.fillRect(0,0,c.clientWidth,c.clientHeight);if(!route)return;
  let lo=1e18,hi=-1e18;for(const p of route.line){lo=Math.min(lo,p[2]);hi=Math.max(hi,p[2]);}const pad=Math.max(5,(hi-lo)*0.15);lo-=pad;hi+=pad;
  const W=c.clientWidth-50,Hh=c.clientHeight-24,X=s=>40+s/route.length*W,Y=y=>8+(hi-y)/(hi-lo)*Hh;
  g.strokeStyle='#2c323a';g.fillStyle='#8a939e';g.font='11px system-ui';for(let k=0;k<=4;k++){const y=lo+(hi-lo)*k/4;g.beginPath();g.moveTo(40,Y(y));g.lineTo(40+W,Y(y));g.stroke();g.fillText(y.toFixed(0)+' m',2,Y(y));}
  g.strokeStyle='#e0a83a';g.lineWidth=2;g.beginPath();route.line.forEach((p,i)=>i?g.lineTo(X(p[3]),Y(p[2])):g.moveTo(X(p[3]),Y(p[2])));g.stroke();
  // speed limits as steps along the bottom
  g.fillStyle='#8a939e';for(const l of route.limits)if(l[1]!==null)g.fillText(l[1].toFixed(0),X(l[0])+2,c.clientHeight-6);
  for(const s of route.stations){g.fillStyle='#5bc97a';g.fillRect(X(s.at)-1,8,2,Hh);}
}
// pan, zoom, click to insert
const plan=$('plan');
plan.addEventListener('wheel',e=>{e.preventDefault();const [wx,wz]=toWorld(e.offsetX,e.offsetY,plan);view.scale*=Math.exp(-e.deltaY*0.0015);const [nx,nz]=toWorld(e.offsetX,e.offsetY,plan);view.cx+=wx-nx;view.cz+=wz-nz;draw();},{passive:false});
plan.addEventListener('mousedown',e=>{drag={x:e.offsetX,y:e.offsetY,moved:false};});
plan.addEventListener('mousemove',e=>{if(!drag)return;const dx=e.offsetX-drag.x,dy=e.offsetY-drag.y;if(Math.abs(dx)+Math.abs(dy)>3)drag.moved=true;view.cx-=dx/view.scale;view.cz+=dy/view.scale;drag.x=e.offsetX;drag.y=e.offsetY;draw();});
plan.addEventListener('mouseup',e=>{const d=drag;drag=null;if(!d||d.moved||!route)return;
  const [wx,wz]=toWorld(e.offsetX,e.offsetY,plan);let best=null,bd=1e18;for(const p of route.line){const dd=(p[0]-wx)**2+(p[1]-wz)**2;if(dd<bd){bd=dd;best=p;}}
  if(!best||Math.sqrt(bd)*view.scale>30)return hideMenu();menuAt(e.clientX,e.clientY,Math.round(best[3]));});
document.addEventListener('keydown',e=>{if(e.key==='Escape')hideMenu();if((e.ctrlKey||e.metaKey)&&e.key==='s'){e.preventDefault();save();}if((e.ctrlKey||e.metaKey)&&e.key==='Enter'){e.preventDefault();check();}});
function hideMenu(){$('menu').style.display='none';}
const items=s=>[
  ['역',`{ "name": "새 역", "at": ${s}, "departure": "09:00:00", "platform": "right" }`,'stations'],
  ['교량 (200 m)',`{ "type": "bridge", "from": ${s}, "to": ${s+200}, "height": 12 }`,'structures'],
  ['방음벽 (300 m, 왼쪽)',`{ "type": "noiseBarrier", "from": ${s}, "to": ${s+300}, "side": "left", "height": 3 }`,'structures'],
  ['터널 갱문 (입구)',`{ "type": "portal", "at": ${s} }`,'structures'],
  ['터널 갱문 (출구)',`{ "type": "portal", "at": ${s}, "exit": true }`,'structures'],
  ['역사 (오른쪽)',`{ "type": "stationBuilding", "at": ${s}, "side": "right" }`,'structures'],
  ['건널목',`{ "type": "levelCrossing", "at": ${s} }`,'structures'],
  ['속도 제한',`{ "at": ${s}, "kmh": 80 }`,'speedLimits']];
function menuAt(x,y,s){const m=$('menu');m.innerHTML=`<div class="at">${(s/1000).toFixed(3).replace('.','k')} 에 추가</div>`;
  for(const [label,snippet,key] of items(s)){const d=document.createElement('div');d.textContent=label;d.onclick=()=>{insert(key,snippet);hideMenu();check();};m.appendChild(d);}
  m.style.left=x+'px';m.style.top=y+'px';m.style.display='block';}
// textual insertion keeps the file's comments and layout: after "key": [ , else a new key before the last }
function insert(key,snippet){const t=$('text');let s=t.value;const re=new RegExp('"'+key+'"\\s*:\\s*\\[');const m=re.exec(s);
  if(m){const i=m.index+m[0].length;const rest=s.slice(i);const empty=/^\s*\]/.test(rest);s=s.slice(0,i)+'\n    '+snippet+(empty?'\n  ':',')+rest;}
  else{const i=s.lastIndexOf('}');s=s.slice(0,i).replace(/\s*$/,'')+`,\n  "${key}": [\n    ${snippet}\n  ]\n`+s.slice(i);}
  t.value=s;}
async function load(){const f=await api('/api/file');$('file').textContent=f.name;$('text').value=f.text;check();}
async function check(){show(await api('/api/check',$('text').value),false);}
async function save(){const r=await api('/api/save',$('text').value);if(r.ok)show(r,true);else status(`<span class="err">저장하지 않음: ${esc(r.error)}</span>`);}
$('reload').onclick=load;$('check').onclick=check;$('save').onclick=save;addEventListener('resize',draw);load();
</script></body></html>)PAGE";
} // namespace
