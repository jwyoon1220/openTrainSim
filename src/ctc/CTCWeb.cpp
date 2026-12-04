#include "ctc/CTCWeb.hpp"

#include "net/Session.hpp"
#include "phx/core/Log.hpp"
#include "world/WorldRun.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>

namespace ots {

namespace {

// a JSON string literal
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
            if (u8(c) < 0x20) o += std::format("\\u{:04x}", int(c));
            else o += c;
        }
    }
    return o + "\"";
}
// a number (null when not finite)
std::string n(double v) { return std::isfinite(v) ? std::format("{:.6g}", v) : "null"; }
std::string pt(glm::dvec2 p) { return std::format("[{},{}]", n(p.x), n(p.y)); }
// "<a>.<b>.<c>" → "c" (an address' last name)
std::string lastName(std::string_view id) {
    const auto d = id.find_last_of('.');
    return std::string(d == std::string_view::npos ? id : id.substr(d + 1));
}
// %XX and + decoded (a train's key is UTF-8 Korean, encodeURIComponent'd by the page)
std::string urlDecode(std::string_view v) {
    std::string o;
    for (std::size_t i = 0; i < v.size(); ++i) {
        auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
        if (v[i] == '%' && i + 2 < v.size() && hex(v[i + 1]) >= 0 && hex(v[i + 2]) >= 0) o += char(hex(v[i + 1]) * 16 + hex(v[i + 2])), i += 2;
        else o += v[i] == '+' ? ' ' : v[i];
    }
    return o;
}
std::string param(const std::string& query, std::string_view key) {
    for (std::size_t a = 0; a < query.size();) {
        const std::size_t e = std::min(query.find('&', a), query.size());
        const std::string_view kv(query.data() + a, e - a);
        if (const auto eq = kv.find('='); eq != std::string_view::npos && urlDecode(kv.substr(0, eq)) == key) return urlDecode(kv.substr(eq + 1));
        a = e + 1;
    }
    return {};
}
std::optional<std::size_t> index(const std::string& query) {
    const std::string v = param(query, "i");
    std::size_t i = 0;
    if (v.empty() || std::from_chars(v.data(), v.data() + v.size(), i).ec != std::errc()) return std::nullopt;
    return i;
}
std::string clock(double t) {
    const int s = int(std::fmod(std::max(0.0, t), 86400.0));
    return std::format("{:02}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60);
}

extern const char* const kPage;

} // namespace

std::unique_ptr<CTCWeb> CTCWeb::start(const std::string& bindAddress, unsigned short port, Simulation& sim, world::WorldRun* world, net::SessionClient* session,
                                      std::function<void(std::string)> say) {
    auto w = std::unique_ptr<CTCWeb>(new CTCWeb(sim, world, session, std::move(say)));
    CTCWeb* self = w.get();
    auto server = net::HTTPServer::start(bindAddress, port, [self](const net::HTTPServer::Request& r) { return self->answer(r); });
    if (!server) {
        phx::log::warn("CTC web: {}", server.error());
        return nullptr;
    }
    w->server_ = std::move(*server);
    phx::log::info("CTC web: http://{}:{}/", bindAddress.empty() ? "127.0.0.1" : bindAddress, w->server_->port());
    return w;
}

net::HTTPServer::Response CTCWeb::answer(const net::HTTPServer::Request& r) {
    // a page elsewhere in the browser must not give orders: orders carry a header a plain form
    // or link cannot send (a cross-origin script would need a preflight this server never allows)
    if (r.method == "GET" && (r.path == "/" || r.path == "/index.html")) return {200, "text/html; charset=utf-8", kPage};
    if (r.method == "GET" && r.path == "/api/layout") return {200, "application/json; charset=utf-8", layoutJSON()};
    if (r.method == "GET" && r.path == "/api/state") return {200, "application/json; charset=utf-8", stateJSON()};
    if (r.path.starts_with("/api/")) {
        if (r.method != "POST") return {405, "text/plain", "POST"};
        if (r.header("x-ots-ctc") != "1") return {403, "text/plain", "missing X-OTS-CTC"};
        const std::string m = act(r.path.substr(5), r.query);
        if (!m.empty()) message_ = m, say_(m);
        return {200, "application/json; charset=utf-8", std::format("{{\"message\":{}}}", q(m))};
    }
    return {404, "text/plain", "not found"};
}

std::string CTCWeb::act(const std::string& what, const std::string& query) {
    if (session_ && session_->role() != net::Role::Dispatcher) return "관제 권한 없음 (관제사로 접속해야 합니다)";
    if (what == "train") { // an order to one train, any train (Simulation::trainKey)
        const std::string key = param(query, "key"), o = param(query, "order");
        TrainOrder order;
        std::string text;
        if (o == "stop") order.kind = TrainOrder::Kind::Stop, text = "정지";
        else if (o == "hold") order.kind = TrainOrder::Kind::Hold, text = "출발 보류";
        else if (o == "proceed") order.kind = TrainOrder::Kind::Proceed, text = "출발 허가";
        else if (o == "slow") order.speedLimit = 30.0 / 3.6, text = "서행 30";
        else if (o == "none") text = "지시 해제";
        else return "알 수 없는 지시";
        const u32 local = session_ ? session_->playerId() : 0;
        if (!applyTrainOrder(sim_, key, order, local)) return std::format("열차 {} 없음", key);
        if (session_) session_->sendTrainOrder(key, order); // to every game (the driver's HUD, the AI everywhere)
        return std::format("{}: {}", trainName(key), text);
    }
    const auto i = index(query);
    if (!i) return "번호 없음";
    if (world_) {
        world::WorldControl& c = *world_->control;
        if (what == "signal" && *i < world_->snapshot->signals.size()) return c.pressSignal(u32(*i));
        if (what == "switch" && *i < world_->snapshot->switches.size()) return c.throwSwitch(rail::SwitchHandle(u32(*i)));
        return "없는 대상";
    }
    if (what == "switch" && *i < sim_.switchPositions.size()) {
        const bool reverse = !sim_.switchPositions[*i];
        if (!sim_.setSwitch(*i, reverse)) return "전철기 쇄정 중 (열차 점유)";
        if (session_) session_->sendSwitch(u32(*i), reverse);
        return std::format("전철기 {} {}", sim_.route.network.switches[*i].name, reverse ? "반위" : "정위");
    }
    if (what == "dispatch" && *i < sim_.sections.size()) {
        const std::string o = param(query, "order");
        DispatchOrder order = DispatchOrder::None;
        std::optional<double> limit;
        std::string text;
        if (o == "proceed") order = DispatchOrder::Proceed, text = "출발 허가";
        else if (o == "hold") order = DispatchOrder::Hold, text = "보류";
        else if (o == "stop") order = DispatchOrder::Stop, text = "정지";
        else if (o == "slow") limit = 30.0 / 3.6, text = "서행 30";
        else if (o == "none") text = "해제";
        else return "알 수 없는 지시";
        if (session_) session_->sendDispatch(u32(*i), order, limit);
        else sim_.dispatch(*i, order, limit);
        const std::string& name = sim_.sections[*i].name;
        return std::format("구간 {}: {}", name.empty() ? std::to_string(*i) : name, text);
    }
    return "없는 대상";
}

std::string CTCWeb::trainName(const std::string& key) const {
    const u32 local = session_ ? session_->playerId() : 0;
    if (key == Simulation::trainKey(local)) return sim_.playerName;
    for (const PlayerTrain& p : sim_.players)
        if (key == Simulation::trainKey(p.id)) return p.name;
    for (const TrafficTrain& t : sim_.traffic)
        if (key == Simulation::trainKey(t)) return t.name();
    return key;
}

std::string CTCWeb::layoutJSON() const {
    std::string o;
    if (world_) {
        const rail::RailSnapshot& s = *world_->snapshot;
        const world::WorldControl& c = *world_->control;
        const rail::Schematic& L = c.layout();
        o = std::format("{{\"kind\":\"world\",\"name\":{},\"minX\":{},\"maxX\":{},\"minLane\":{},\"maxLane\":{},\"edges\":[", q(sim_.route.comment), n(L.minX), n(L.maxX), L.minLane,
                        L.maxLane);
        std::vector<int> drawn(s.edges.size(), -1); // per edge: its index in the list
        for (std::size_t k = 0; k < L.edges.size(); ++k) {
            const rail::SchematicEdge& e = L.edges[k];
            drawn[e.edge.index()] = int(k);
            o += std::format("{}{{\"e\":{},\"name\":{},\"pts\":[", k ? "," : "", e.edge.index(), q(s.edges[e.edge.index()].str()));
            for (std::size_t j = 0; j < e.polyline.size(); ++j) o += (j ? "," : "") + pt(e.polyline[j]);
            o += "]}";
        }
        o += "],\"signals\":[";
        for (u32 i = 0; i < s.signals.size(); ++i) {
            const auto p = c.boardPoint(s.signals[i].at.edge, s.signals[i].at.offset);
            o += std::format("{}{{\"i\":{},\"name\":{},\"at\":{},\"side\":{},\"entry\":{}}}", i ? "," : "", i, q(lastName(s.signals[i].id.str())), p ? pt(*p) : "null",
                             s.signals[i].facing == rail::Direction::Forward ? 1 : -1, c.routesFrom(i).empty() ? "false" : "true");
        }
        o += "],\"switches\":[";
        for (u32 i = 0; i < s.switches.size(); ++i) {
            const rail::PortHandle port = c.switchPort(rail::SwitchHandle(i));
            std::optional<glm::dvec2> p;
            if (port.valid()) {
                const rail::EdgeHandle e(port.index() / 2);
                p = c.boardPoint(e, port.index() % 2 ? s.topology.edge(e).length : 0.0);
            }
            o += std::format("{}{{\"i\":{},\"name\":{},\"at\":{}}}", i ? "," : "", i, q(lastName(s.switches[i].str())), p ? pt(*p) : "null");
        }
        o += "],\"platforms\":[";
        bool first = true;
        for (const rail::PlatformDef& pf : s.platforms) {
            const auto a = c.boardPoint(pf.edge, pf.from), b = c.boardPoint(pf.edge, pf.to);
            if (!a || !b) continue;
            o += std::format("{}{{\"name\":{},\"a\":{},\"b\":{}}}", first ? "" : ",", q(world_->catalog.name(s.parts[pf.part].id)), pt(*a), pt(*b));
            first = false;
        }
        return o + "]}";
    }
    // a route: rail 0's blocks in its normal direction
    const Route& route = sim_.route;
    double end = 1000.0;
    o = std::format("{{\"kind\":\"route\",\"name\":{},\"sections\":[", q(route.comment.empty() ? route.file.stem().string() : route.comment));
    bool first = true;
    for (std::size_t i = 0; i < sim_.sections.size(); ++i) {
        const Section& c = sim_.sections[i];
        if (c.line != 0 || c.dir != 1) continue;
        end = std::max(end, c.trackPos + 500.0);
        o += std::format("{}{{\"i\":{},\"x\":{},\"name\":{}}}", first ? "" : ",", i, n(c.trackPos), q(c.name));
        first = false;
    }
    o += "],\"stations\":[";
    first = true;
    for (const Station& st : route.stations) {
        if (st.line != 0) continue;
        end = std::max(end, st.trackPos + 500.0);
        o += std::format("{}{{\"name\":{},\"x\":{}}}", first ? "" : ",", q(st.shownName()), n(st.trackPos));
        first = false;
    }
    o += "],\"switches\":[";
    first = true;
    for (std::size_t k = 0; k < route.network.switches.size(); ++k) {
        const TrackSwitch& w = route.network.switches[k];
        if (w.node >= route.network.nodes.size() || route.network.nodes[w.node].line != 0) continue;
        o += std::format("{}{{\"i\":{},\"name\":{},\"x\":{}}}", first ? "" : ",", k, q(w.name), n(w.s(route.network.nodes)));
        first = false;
    }
    return o + std::format("],\"length\":{}}}", n(end));
}

std::string CTCWeb::stateJSON() const {
    std::string o = std::format("{{\"time\":{},\"message\":{},", q(clock(sim_.time)), q(message_));
    // every train alike: driven here, driven by another player, AI (waiting and done ones too)
    struct T {
        std::string key, name, kind, state;
        const TrainSim* train; // null: not on the track
        TrainOrder order;
    };
    std::vector<T> trains;
    const u32 local = session_ ? session_->playerId() : 0;
    auto running = [](const TrainSim& t) { return std::abs(t.speed) > 0.1 ? "운행" : "정차"; };
    if (sim_.playerOnTrack()) trains.push_back({Simulation::trainKey(local), sim_.playerName, "운전", running(*sim_.train), sim_.train.get(), sim_.playerOrder});
    for (const PlayerTrain& p : sim_.players)
        trains.push_back({Simulation::trainKey(p.id), p.name, "원격", p.present ? running(*p.train) : "접속 중", p.present ? p.train.get() : nullptr, p.order});
    for (const TrafficTrain& t : sim_.traffic) {
        const char* st = t.state() == TrafficTrain::State::Done ? "운행 종료" : t.state() == TrafficTrain::State::Waiting ? "출발 전" : running(t.train());
        trains.push_back({Simulation::trainKey(t), t.name(), "AI", st, t.active() ? &t.train() : nullptr, t.order});
    }
    // the list (the side panel): every train, where it is on the line and the order it holds
    o += "\"list\":[";
    for (std::size_t k = 0; k < trains.size(); ++k) {
        const T& t = trains[k];
        o += std::format("{}{{\"key\":{},\"name\":{},\"kind\":{},\"state\":{},\"kmh\":{:.0f},\"where\":{},\"order\":{}}}", k ? "," : "", q(t.key), q(t.name), q(t.kind),
                         q(t.state), t.train ? std::abs(t.train->speed) * 3.6 : 0.0, q(t.train ? sim_.kilometrePostOf(*t.train) : std::string()), q(orderText(t.order)));
    }
    o += "],";
    if (world_) {
        const rail::RailSnapshot& s = *world_->snapshot;
        const world::WorldControl& c = *world_->control;
        o += "\"edges\":[";
        for (u32 e = 0; e < s.edges.size(); ++e) o += std::format("{}{}", e ? "," : "", c.edgeOccupied(rail::EdgeHandle(e)) ? 1 : c.edgeInSetRoute(rail::EdgeHandle(e)) ? 2 : 0);
        o += "],\"aspects\":[";
        for (u32 i = 0; i < s.signals.size(); ++i) o += std::format("{}{}", i ? "," : "", c.aspect(i));
        o += "],\"switches\":[";
        for (u32 i = 0; i < s.switches.size(); ++i)
            o += std::format("{}[{},{}]", i ? "," : "", c.track().switches[i], c.interlocking().locked(rail::SwitchHandle(i)) ? 1 : 0);
        o += "],\"trains\":[";
        bool first = true;
        for (const T& t : trains) {
            if (!t.train) continue;
            const auto* f = dynamic_cast<const world::WorldFollower*>(t.train->follower());
            if (!f || f->chain().empty()) continue;
            const auto a = f->at(t.train->front).at;
            const auto p = c.boardPoint(a.edge, a.offset);
            if (!p) continue;
            o += std::format("{}{{\"key\":{},\"name\":{},\"at\":{},\"kmh\":{:.0f},\"order\":{}}}", first ? "" : ",", q(t.key), q(t.name), pt(*p), std::abs(t.train->speed) * 3.6,
                             q(orderText(t.order)));
            first = false;
        }
        return o + "]}";
    }
    // a route: per shown section its block's occupancy, aspect (0 stop, 1 caution, 2 clear) and order
    std::vector<std::size_t> shown;
    for (std::size_t i = 0; i < sim_.sections.size(); ++i)
        if (sim_.sections[i].line == 0 && sim_.sections[i].dir == 1) shown.push_back(i);
    std::vector<std::pair<double, double>> extents;
    for (const T& t : trains)
        if (t.train && sim_.lineOf(*t.train) == 0) extents.push_back(t.train->routeExtent());
    o += "\"sections\":[";
    for (std::size_t k = 0; k < shown.size(); ++k) {
        const Section& c = sim_.sections[shown[k]];
        const double a = c.trackPos, b = k + 1 < shown.size() ? sim_.sections[shown[k + 1]].trackPos : 1e18;
        const bool occ = std::ranges::any_of(extents, [&](const auto& e) { return e.first < b && e.second > a; });
        const int aspect = c.aspects.empty() ? 2 : c.currentAspect == 0 ? 0 : c.currentAspect >= c.aspects.back() ? 2 : 1;
        const SectionDispatch d = shown[k] < sim_.dispatchState.size() ? sim_.dispatchState[shown[k]] : SectionDispatch{};
        static constexpr const char* kOrder[] = {"", "hold", "proceed", "stop"};
        o += std::format("{}{{\"occ\":{},\"aspect\":{},\"order\":{},\"slow\":{}}}", k ? "," : "", occ ? 1 : 0, aspect, q(kOrder[std::size_t(d.order)]),
                         d.speedLimit ? n(*d.speedLimit * 3.6) : "null");
    }
    o += "],\"switches\":[";
    for (std::size_t k = 0; k < sim_.switchPositions.size(); ++k) o += std::format("{}{}", k ? "," : "", int(sim_.switchPositions[k]));
    o += "],\"trains\":[";
    bool first = true;
    for (const T& t : trains) {
        if (!t.train || sim_.lineOf(*t.train) != 0) continue;
        o += std::format("{}{{\"key\":{},\"name\":{},\"x\":{},\"kmh\":{:.0f},\"order\":{}}}", first ? "" : ",", q(t.key), q(t.name), n(t.train->routePosition(t.train->front)),
                         std::abs(t.train->speed) * 3.6, q(orderText(t.order)));
        first = false;
    }
    return o + "]}";
}

namespace {

const char* const kPage = R"OTSPAGE(<!doctype html>
<html lang="ko">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>openTrainSim 관제반</title>
<style>
  :root { color-scheme: dark; --bg:#0e1016; --panel:#171a22; --line:#2a2f3b; --text:#e6e9f0; --muted:#9097a6; --train:#fad246; }
  html,body { margin:0; height:100%; background:var(--bg); color:var(--text); font:14px/1.4 system-ui, "Noto Sans KR", sans-serif; }
  body { display:grid; grid-template-rows:auto 1fr auto; grid-template-columns:1fr 380px; height:100vh; }
  header { grid-column:1 / 3; display:flex; gap:16px; align-items:baseline; padding:10px 16px; background:var(--panel); border-bottom:1px solid var(--line); }
  header h1 { font-size:16px; margin:0; font-weight:600; }
  #clock { font-variant-numeric: tabular-nums; font-size:18px; }
  #msg { color:var(--muted); flex:1; text-align:right; }
  #board { width:100%; height:100%; display:block; cursor:grab; touch-action:none; min-height:0; }
  #board.drag { cursor:grabbing; }
  aside { border-left:1px solid var(--line); background:var(--panel); overflow:auto; min-height:0; }
  aside h2 { font-size:13px; font-weight:600; color:var(--muted); margin:12px 14px 6px; }
  table { width:100%; border-collapse:collapse; font-size:13px; }
  th { text-align:left; color:var(--muted); font-weight:500; padding:4px 8px; position:sticky; top:0; background:var(--panel); }
  td { padding:6px 8px; border-top:1px solid var(--line); vertical-align:top; }
  tr.row { cursor:pointer; }
  tr.row:hover td { background:#202533; }
  tr.sel td { background:#26304a; }
  .num { font-variant-numeric: tabular-nums; text-align:right; white-space:nowrap; }
  .where { color:var(--muted); font-size:12px; }
  .order { color:#f0aa28; font-weight:600; }
  .kind { color:var(--muted); font-size:11px; }
  footer { grid-column:1 / 3; padding:6px 16px; color:var(--muted); font-size:12px; border-top:1px solid var(--line); background:var(--panel); }
  .hit { cursor:pointer; }
  text { fill:var(--text); font-size:12px; }
  .lbl { fill:#aab9dc; }
  .tr { fill:var(--train); font-weight:600; }
  .tro { fill:#f0aa28; font-weight:600; }
  #menu { position:fixed; display:none; background:var(--panel); border:1px solid #39404f; border-radius:6px; padding:4px; box-shadow:0 6px 20px #0008; z-index:2; }
  #menu .title { padding:6px 12px; color:var(--muted); font-size:12px; }
  #menu button { display:block; width:100%; text-align:left; background:none; color:var(--text); border:0; padding:6px 12px; border-radius:4px; font:inherit; cursor:pointer; }
  #menu button:hover { background:#2a3040; }
</style>
</head>
<body>
<header><h1 id="title">관제반</h1><span id="clock">--:--:--</span><span id="msg"></span></header>
<svg id="board" xmlns="http://www.w3.org/2000/svg"></svg>
<aside>
  <h2>열차 <span id="count"></span></h2>
  <table><thead><tr><th>열차</th><th>위치</th><th class="num">km/h</th></tr></thead><tbody id="trains"></tbody></table>
</aside>
<footer id="help"></footer>
<div id="menu"></div>
<script>
"use strict";
const svg = document.getElementById("board"), NS = "http://www.w3.org/2000/svg";
let L = null, S = null, view = null, drag = null, selected = null;
const el = (tag, attrs, parent) => { const e = document.createElementNS(NS, tag); for (const k in attrs) e.setAttribute(k, attrs[k]); (parent || svg).appendChild(e); return e; };
const aspectColour = a => a === 0 ? "#e6322d" : a <= 2 ? "#f0be28" : a === 3 ? "#aadc3c" : "#3cd25a";
async function post(path) {
  const r = await fetch(path, { method: "POST", headers: { "X-OTS-CTC": "1" } });
  if (r.ok) { const j = await r.json(); if (j.message) document.getElementById("msg").textContent = j.message; }
  refresh();
}
function size() { const r = svg.getBoundingClientRect(); return { w: Math.max(100, r.width), h: Math.max(100, r.height) }; }
function sx(x) { const { w } = size(); return 40 + (x - view.from) / (view.to - view.from) * (w - 80); }
function syLane(l) { const { h } = size(); const lanes = Math.max(1, L.maxLane - L.minLane); const lh = Math.min(70, (h - 120) / lanes); return h / 2 + (L.maxLane + L.minLane) / 2 * lh - l * lh; }
function draw() {
  if (!L || !S) return;
  svg.replaceChildren();
  const { w, h } = size();
  svg.setAttribute("viewBox", `0 0 ${w} ${h}`);
  document.getElementById("clock").textContent = S.time;
  if (L.kind === "world") drawWorld(); else drawRoute(w, h);
  drawList();
}
// a train on the board: its marker and its number (with the order it holds); a click gives it one
function trainMark(t, x, y, boxes) {
  const g = el("g", { class: "hit" });
  el("rect", { x: x - 7, y: y - 7, width: 14, height: 14, rx: 3, fill: t.key === selected ? "#ffffff" : "#fad246", stroke: t.order ? "#f0aa28" : "none", "stroke-width": 2 }, g);
  let ty = y - 14; while (boxes.some(b => Math.abs(b.y - ty) < 14 && Math.abs(b.x - x) < 130)) ty -= 15; boxes.push({ x, y: ty });
  el("text", { x: x - 6, y: ty, class: t.order ? "tro" : "tr" }, g).textContent = `${t.name} ${t.kmh}${t.order ? " · " + t.order : ""}`;
  el("circle", { cx: x, cy: y, r: 16, fill: "transparent" }, g);
  g.addEventListener("click", ev => { ev.stopPropagation(); selected = t.key; trainMenu(ev, t); draw(); });
}
function drawWorld() {
  const P = p => [sx(p[0]), syLane(p[1])];
  for (const p of L.platforms) { const a = P(p.a), b = P(p.b); el("rect", { x: Math.min(a[0], b[0]), y: a[1] + 9, width: Math.abs(b[0] - a[0]) || 2, height: 5, fill: "#5a78be" });
    el("text", { x: Math.min(a[0], b[0]), y: a[1] + 30, class: "lbl" }).textContent = p.name; }
  L.edges.forEach(e => { const st = S.edges[e.e]; const pts = e.pts.map(P).map(p => p.join(",")).join(" ");
    el("polyline", { points: pts, fill: "none", stroke: st === 1 ? "#e63c32" : st === 2 ? "#46c85a" : "#969ca8", "stroke-width": 4, "stroke-linejoin": "round" }).appendChild(document.createElementNS(NS, "title")).textContent = e.name; });
  L.switches.forEach(s => { if (!s.at) return; const [x, y] = P(s.at); const [state, locked] = S.switches[s.i]; const c = locked ? "#f0aa28" : "#dce1eb";
    const g = el("g", { class: "hit" }); el("circle", { cx: x, cy: y, r: 6, fill: state ? c : "#0e1016", stroke: c, "stroke-width": 1.6 }, g);
    el("circle", { cx: x, cy: y, r: 14, fill: "transparent" }, g); el("title", {}, g).textContent = `전철기 ${s.name}: ${state ? "반위" : "정위"}${locked ? " (쇄정)" : ""}`;
    g.addEventListener("click", ev => { ev.stopPropagation(); post(`/api/switch?i=${s.i}`); }); });
  L.signals.forEach(s => { if (!s.at) return; const [x, y0] = P(s.at); const y = y0 - 11 * s.side; const g = el("g", { class: s.entry ? "hit" : "" });
    el("circle", { cx: x, cy: y, r: 6, fill: aspectColour(S.aspects[s.i]) }, g);
    if (s.entry) { el("circle", { cx: x, cy: y, r: 9, fill: "none", stroke: "#dce1eb", "stroke-width": 1.2 }, g); el("circle", { cx: x, cy: y, r: 14, fill: "transparent" }, g);
      g.addEventListener("click", ev => { ev.stopPropagation(); post(`/api/signal?i=${s.i}`); }); }
    el("title", {}, g).textContent = `신호 ${s.name}${s.entry ? " (클릭: 진로)" : ""}`; });
  const boxes = [];
  for (const t of S.trains) { const [x, y] = P(t.at); trainMark(t, x, y, boxes); }
}
function drawRoute(w, h) {
  const y = h / 2;
  const secs = L.sections;
  secs.forEach((c, k) => { const st = S.sections[k]; const x0 = sx(c.x), x1 = sx(k + 1 < secs.length ? secs[k + 1].x : L.length);
    const ln = el("line", { x1: x0, y1: y, x2: x1, y2: y, stroke: st.occ ? "#e63c32" : "#969ca8", "stroke-width": 8, class: "hit" });
    el("title", {}, ln).textContent = `구간 ${c.name || c.i}${st.order ? " · " + ({ hold: "보류", proceed: "출발 허가", stop: "정지" })[st.order] : ""}${st.slow ? " · 서행 " + st.slow : ""}`;
    ln.addEventListener("click", ev => { ev.stopPropagation(); sectionMenu(ev, c); });
    el("circle", { cx: x0, cy: y - 16, r: 6, fill: st.aspect === 0 ? "#e6322d" : st.aspect === 1 ? "#f0be28" : "#3cd25a" });
    if (st.order === "hold" || st.order === "stop") el("rect", { x: x0 + 4, y: y + 10, width: 10, height: 10, fill: st.order === "stop" ? "#e6322d" : "#f0aa28" });
    if (st.slow) el("text", { x: x0 + 18, y: y + 20, fill: "#f0aa28" }).textContent = `서행 ${st.slow}`; });
  for (const s of L.stations) { const x = sx(s.x); el("line", { x1: x, y1: y - 30, x2: x, y2: y + 30, stroke: "#5a78be", "stroke-width": 3 });
    el("text", { x: x + 4, y: y + 46, class: "lbl" }).textContent = s.name; }
  L.switches.forEach(s => { const x = sx(s.x); const st = S.switches[s.i]; const g = el("g", { class: "hit" });
    el("circle", { cx: x, cy: y, r: 6, fill: st ? "#dce1eb" : "#0e1016", stroke: "#dce1eb", "stroke-width": 1.6 }, g); el("circle", { cx: x, cy: y, r: 14, fill: "transparent" }, g);
    el("title", {}, g).textContent = `전철기 ${s.name}: ${st ? "반위" : "정위"}`; g.addEventListener("click", ev => { ev.stopPropagation(); post(`/api/switch?i=${s.i}`); }); });
  const boxes = [];
  for (const t of S.trains) trainMark(t, sx(t.x), y, boxes);
}
function drawList() {
  const body = document.getElementById("trains"); body.replaceChildren();
  document.getElementById("count").textContent = `${S.list.length}대`;
  for (const t of S.list) {
    const tr = document.createElement("tr"); tr.className = "row" + (t.key === selected ? " sel" : "");
    tr.innerHTML = `<td><div></div><div class="kind"></div></td><td><div class="where"></div><div class="order"></div></td><td class="num"></td>`;
    tr.children[0].children[0].textContent = t.name;
    tr.children[0].children[1].textContent = `${t.kind} · ${t.state}`;
    tr.children[1].children[0].textContent = t.where || "-";
    tr.children[1].children[1].textContent = t.order;
    tr.children[2].textContent = t.state === "출발 전" || t.state === "운행 종료" ? "-" : t.kmh;
    tr.addEventListener("click", ev => { ev.stopPropagation(); selected = t.key; trainMenu(ev, t); draw(); });
    body.appendChild(tr);
  }
}
function openMenu(ev, title, items) {
  const m = document.getElementById("menu"); m.replaceChildren();
  const h = document.createElement("div"); h.className = "title"; h.textContent = title; m.appendChild(h);
  for (const [label, path] of items) { const b = document.createElement("button"); b.textContent = label; b.onclick = e => { e.stopPropagation(); m.style.display = "none"; post(path); }; m.appendChild(b); }
  m.style.left = Math.min(ev.clientX, window.innerWidth - 220) + "px"; m.style.top = Math.min(ev.clientY, window.innerHeight - 240) + "px"; m.style.display = "block";
}
function trainMenu(ev, t) {
  const k = encodeURIComponent(t.key);
  openMenu(ev, `${t.name}${t.order ? " — " + t.order : ""}`, [["정지", `/api/train?key=${k}&order=stop`], ["출발 보류", `/api/train?key=${k}&order=hold`],
    ["출발 허가", `/api/train?key=${k}&order=proceed`], ["서행 30", `/api/train?key=${k}&order=slow`], ["지시 해제", `/api/train?key=${k}&order=none`]]);
}
function sectionMenu(ev, c) {
  openMenu(ev, `구간 ${c.name || c.i}`, [["출발 허가", `/api/dispatch?i=${c.i}&order=proceed`], ["보류", `/api/dispatch?i=${c.i}&order=hold`], ["정지", `/api/dispatch?i=${c.i}&order=stop`],
    ["서행 30", `/api/dispatch?i=${c.i}&order=slow`], ["해제", `/api/dispatch?i=${c.i}&order=none`]]);
}
document.addEventListener("click", () => document.getElementById("menu").style.display = "none");
svg.addEventListener("wheel", ev => { ev.preventDefault(); const { w } = size(); const at = view.from + (view.to - view.from) * Math.min(1, Math.max(0, (ev.offsetX - 40) / (w - 80)));
  const k = Math.pow(1.25, Math.sign(ev.deltaY)); const width = Math.min(view.full * 4, Math.max(view.full * 1e-3, (view.to - view.from) * k));
  view.from = at - (at - view.from) / (view.to - view.from) * width; view.to = view.from + width; draw(); }, { passive: false });
svg.addEventListener("pointerdown", ev => { drag = { x: ev.clientX }; svg.classList.add("drag"); });
window.addEventListener("pointermove", ev => { if (!drag) return; const { w } = size(); const per = (view.to - view.from) / (w - 80); view.from -= (ev.clientX - drag.x) * per; view.to -= (ev.clientX - drag.x) * per; drag.x = ev.clientX; draw(); });
window.addEventListener("pointerup", () => { drag = null; svg.classList.remove("drag"); });
window.addEventListener("resize", draw);
async function refresh() { try { const r = await fetch("/api/state"); S = await r.json(); if (S.message) document.getElementById("msg").textContent = S.message; draw(); } catch (e) { document.getElementById("msg").textContent = "연결 끊김"; } }
(async () => {
  L = await (await fetch("/api/layout")).json();
  document.getElementById("title").textContent = `관제반 — ${L.name}`;
  view = L.kind === "world" ? { from: L.minX, to: Math.max(L.minX + 1, L.maxX) } : { from: 0, to: L.length };
  view.full = view.to - view.from;
  document.getElementById("help").textContent = (L.kind === "world"
    ? "진입 신호(흰 테두리): 다음 진로 설정·해정 · 전철기: 전환 · ● 반위 ○ 정위 · 주황: 쇄정 · 빨강: 점유 · 초록: 진로"
    : "구간: 구간 지시 · 전철기: 전환 · 빨강: 점유") + " · 열차(표지·목록): 열차 지시(정지·출발 보류·출발 허가·서행·해제) · 휠: 확대 · 끌기: 이동";
  await refresh(); setInterval(refresh, 500);
})();
</script>
</body>
</html>
)OTSPAGE";

} // namespace

} // namespace ots
