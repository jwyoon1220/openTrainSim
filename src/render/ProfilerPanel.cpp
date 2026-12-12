#include "render/ProfilerPanel.hpp"
#include "phx/kernel/ThreadManager.hpp"
#include "phx/core/ThreadRole.hpp"

#include "util/JSON.hpp"
#include "util/Platform.hpp"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <format>
#include <map>
#include <thread>

namespace ots {

namespace {

using phx::f32;
using phx::i64;
using phx::u32;
using phx::u64;
using phx::u8;
using phx::u16;
using phx::ui::rgba;
namespace prof = phx::profile;

constexpr const char* kLevels[] = {"critical", "near", "view", "ahead", "far", "idle"};

u32 hashColour(std::string_view s) {
    u32 h = 2166136261u;
    for (const char c : s) h = (h ^ u8(c)) * 16777619u;
    const u32 r = 90 + (h & 0x7F), g = 90 + ((h >> 8) & 0x7F), b = 110 + ((h >> 16) & 0x7F);
    return rgba(u8(r), u8(g), u8(b));
}

std::string ms(double ns) { return std::format("{:.3f}", ns * 1e-6); }

} // namespace

void ProfilerPanel::setOpen(bool open) {
    if (open == open_) return;
    open_ = open;
    if (open) { // the timeline needs trace mode; the previous mode comes back on close
        previousMode_ = prof::mode();
        if (previousMode_ != PHX_PROFILE_TRACE) prof::setMode(PHX_PROFILE_TRACE);
        age_ = 1e9, paused_ = false, selected_ = 1;
    } else if (previousMode_ != PHX_PROFILE_TRACE) {
        prof::setMode(PhxProfileMode(previousMode_));
    }
}

bool ProfilerPanel::isKey(int k) {
    switch (k) {
    case GLFW_KEY_SPACE: case GLFW_KEY_LEFT: case GLFW_KEY_RIGHT: case GLFW_KEY_UP: case GLFW_KEY_DOWN: case GLFW_KEY_LEFT_BRACKET:
    case GLFW_KEY_RIGHT_BRACKET: case GLFW_KEY_T: case GLFW_KEY_S: case GLFW_KEY_D: case GLFW_KEY_F: case GLFW_KEY_O: case GLFW_KEY_C:
    case GLFW_KEY_E: return true;
    default: return false;
    }
}

bool ProfilerPanel::key(int k) {
    switch (k) {
    case GLFW_KEY_SPACE: paused_ = !paused_; break;
    case GLFW_KEY_LEFT: selected_ = std::min<int>(selected_ + 1, std::max<int>(1, int(frames_.size()) - 1)); break;
    case GLFW_KEY_RIGHT: selected_ = std::max(1, selected_ - 1); break;
    case GLFW_KEY_UP: zoom_ = std::min(zoom_ * 2.0f, 64.0f); break;
    case GLFW_KEY_DOWN: zoom_ = std::max(zoom_ * 0.5f, 0.25f), pan_ = std::min(pan_, std::max(0.0f, 1.0f - 1.0f / zoom_)); break;
    case GLFW_KEY_LEFT_BRACKET: pan_ = std::max(-0.5f, pan_ - 0.25f / zoom_); break;
    case GLFW_KEY_RIGHT_BRACKET: pan_ = std::min(1.0f, pan_ + 0.25f / zoom_); break;
    case GLFW_KEY_T: roleFilter_ = roleFilter_ >= int(phx::jobs::kThreadRoles) - 1 ? -1 : roleFilter_ + 1; break;
    case GLFW_KEY_S: sortExclusive_ = !sortExclusive_; break;
    case GLFW_KEY_D: maxDepth_ = maxDepth_ >= 16 ? 4 : maxDepth_ * 2; break;
    case GLFW_KEY_F: typing_ = true, filter_.clear(); break;
    case GLFW_KEY_O:
        if (file_) file_ = false, status_ = "live";
        else openNewestTrace();
        selected_ = 1;
        break;
    case GLFW_KEY_C:
        prof::startCapture(300, 0);
        status_ = "capturing 300 frames…";
        break;
    case GLFW_KEY_E: {
        // serialised and written off the frame (a big capture takes a while)
        const std::filesystem::path dir = userDataDir() / "profiles";
        std::thread([dir] {
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            const std::string j = prof::exportChromeTrace();
            const std::filesystem::path f = dir / std::format("trace-{}.json", prof::now() / 1000000);
            if (std::FILE* fp = std::fopen(f.string().c_str(), "wb")) std::fwrite(j.data(), 1, j.size(), fp), std::fclose(fp);
        }).detach();
        status_ = "export → " + (dir / "trace-*.json").string();
        break;
    }
    default: return false;
    }
    age_ = 1e9; // show the change now
    return true;
}

void ProfilerPanel::typeChar(unsigned cp) {
    if (cp >= 0x20 && cp < 0x7F) filter_ += char(cp); // (names are ASCII)
    age_ = 1e9;
}

void ProfilerPanel::typingKey(int k) {
    if (k == GLFW_KEY_BACKSPACE && !filter_.empty()) filter_.pop_back();
    else if (k == GLFW_KEY_ENTER || k == GLFW_KEY_KP_ENTER) typing_ = false;
    else if (k == GLFW_KEY_ESCAPE) typing_ = false, filter_.clear();
    age_ = 1e9;
}

bool ProfilerPanel::matches(const std::string& name) const {
    if (filter_.empty()) return true;
    const auto lower = [](std::string s) {
        for (char& c : s) c = char(std::tolower(u8(c)));
        return s;
    };
    return lower(name).find(lower(filter_)) != std::string::npos;
}

// The newest trace in <user data>/profiles (Alt+E writes them; phxctl's go wherever it was told).
void ProfilerPanel::openNewestTrace() {
    namespace fs = std::filesystem;
    const fs::path dir = userDataDir() / "profiles";
    fs::path newest;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec))
        if (e.path().extension() == ".json" && (newest.empty() || e.last_write_time() > fs::last_write_time(newest, ec))) newest = e.path();
    if (newest.empty()) return void(status_ = "no trace in " + dir.string());
    std::string text;
    if (std::FILE* f = std::fopen(newest.string().c_str(), "rb")) {
        char b[65536];
        for (std::size_t n; (n = std::fread(b, 1, sizeof b, f)) > 0;) text.append(b, n);
        std::fclose(f);
    }
    const auto j = JSON::parse(text);
    if (!j) return void(status_ = "not a trace: " + newest.filename().string());
    fileEvents_.clear(), fileFrames_.clear(), fileThreads_.clear(), fileStats_.clear();
    fileNames_.assign(1, "");
    std::map<std::string, u32> ids;
    auto id = [&](const std::string& n) {
        auto [it, fresh] = ids.try_emplace(n, u32(fileNames_.size()));
        if (fresh) fileNames_.push_back(n);
        return it->second;
    };
    std::map<std::string, prof::Stat> stats;
    for (const JSON& e : (*j)["traceEvents"].items()) {
        const std::string ph = e.str("ph"), name = e.str("name"), cat = e.str("cat");
        const u64 tid = u64(e.num("tid", 0)), t = u64(e.num("ts", 0) * 1000.0), dur = u64(e.num("dur", 0) * 1000.0);
        if (ph == "M" && name == "thread_name") {
            const std::string tn = e["args"].str("name");
            u32 role = 0;
            for (u32 r = 0; r < phx::jobs::kThreadRoles; ++r)
                if (tn.ends_with(std::string("(") + phx::jobs::threadRoleName(r) + ")")) role = r;
            fileThreads_.push_back({u32(fileThreads_.size()), tn.substr(0, tn.rfind(" (")), role, tid, false});
            continue;
        }
        if (ph != "X") continue;
        PhxProfileEvent v{};
        v.t = t, v.dur = dur;
        if (cat == "frame") {
            fileFrames_.push_back({u64(std::max(0.0, std::strtod(name.c_str() + 6, nullptr))), t, dur});
            continue;
        }
        if (cat == "gpu") v.type = PHX_EV_GPU, v.name = id(name), v.arg2 = tid == 2;
        else if (cat == "wait") v.type = PHX_EV_WAIT, v.name = id(name.substr(5));
        else if (cat == "lock") v.type = PHX_EV_LOCK, v.name = id(name.substr(5));
        else if (cat == "gc") v.type = PHX_EV_GC, v.name = id(name.substr(3));
        else if (cat == "job") v.type = PHX_EV_JOB_RUN, v.arg2 = u64(e["args"].num("queueWaitUs", 0) * 1000.0);
        else if (cat == "jobsys") v.type = PHX_EV_JOB_EXEC;
        else {
            v.type = PHX_EV_SCOPE, v.name = id(name);
            prof::Stat& s = stats[name];
            s.name = name, ++s.calls, s.inclusiveNs += dur, s.exclusiveNs += dur, s.maxNs = std::max(s.maxNs, dur);
            s.cpuNs += u64(e["args"].num("cpuUs", 0) * 1000.0);
        }
        fileEvents_.push_back({tid, v});
    }
    // depth and exclusive time from containment, per thread (events sorted by start)
    std::ranges::sort(fileEvents_, [](const prof::EventView& a, const prof::EventView& b) { return a.e.t != b.e.t ? a.e.t < b.e.t : a.e.dur > b.e.dur; });
    std::map<u64, std::vector<const PhxProfileEvent*>> open;
    for (auto& v : fileEvents_) {
        if (v.e.type != PHX_EV_SCOPE) continue;
        auto& st = open[v.thread];
        while (!st.empty() && st.back()->t + st.back()->dur <= v.e.t) st.pop_back();
        v.e.depth = u16(st.size());
        if (!st.empty()) stats[fileNames_[st.back()->name]].exclusiveNs -= std::min(stats[fileNames_[st.back()->name]].exclusiveNs, v.e.dur);
        st.push_back(&v.e);
    }
    for (auto& [n, s] : stats) fileStats_.push_back(s);
    std::ranges::sort(fileFrames_, [](const prof::FrameMark& a, const prof::FrameMark& b) { return a.startNs < b.startNs; });
    file_ = true, fileName_ = newest.filename().string();
    status_ = std::format("file {}: {} events, {} frames (Alt+O: live)", fileName_, fileEvents_.size(), fileFrames_.size());
}

ProfilerPanel::ProfilerPanel() : puller_([this] { pullerLoop(); }) {}

ProfilerPanel::~ProfilerPanel() {
    {
        std::lock_guard lock(pullMutex_);
        quit_ = true;
    }
    pullCv_.notify_all();
    puller_.join();
}

void ProfilerPanel::update(double dt) {
    if (!open_) return;
    { // what the last pull brought
        std::lock_guard lock(pullMutex_);
        if (pulled_) {
            Pulled p = std::move(*std::exchange(pulled_, std::nullopt));
            frames_ = std::move(p.frames), events_ = std::move(p.events), threads_ = std::move(p.threads), stats_ = std::move(p.stats);
            names_ = std::move(p.names), capture_ = p.capture, memory_ = std::move(p.memory);
            if (capture_.complete && status_.starts_with("capturing"))
                status_ = std::format("capture done: {} events, {} dropped", capture_.events, capture_.dropped);
        }
    }
    const bool forced = age_ > 1e8; // a key was pressed: re-read even while paused
    age_ += dt;
    if (!forced && (paused_ || age_ < 0.25)) return;
    age_ = 0.0;
    pull();
}

void ProfilerPanel::pull() {
    if (file_) return pullFile();
    std::lock_guard lock(pullMutex_);
    if (pulling_) { // (one at a time: asked again once it is back)
        age_ = 1e9;
        return;
    }
    request_ = PullRequest{paused_, sortExclusive_, selected_, zoom_, pan_, frames_};
    pulling_ = true;
    pullCv_.notify_one();
}

void ProfilerPanel::pullerLoop() {
    phx::kernel::ThreadManager::get().registerCurrent(phx::jobs::ThreadRole::Service, "profiler-panel");
    std::unique_lock lock(pullMutex_);
    for (;;) {
        pullCv_.wait(lock, [this] { return quit_ || request_.has_value(); });
        if (quit_) break;
        const PullRequest r = std::move(*std::exchange(request_, std::nullopt));
        lock.unlock();
        Pulled p = pullLive(r, memoryKind_);
        lock.lock();
        pulled_ = std::move(p);
        pulling_ = false;
    }
    lock.unlock();
    phx::kernel::ThreadManager::get().unregisterCurrent();
}

void ProfilerPanel::pullFile() { // an opened trace: the same views, from the file
    frames_ = fileFrames_, threads_ = fileThreads_, stats_ = fileStats_, names_ = fileNames_;
    std::ranges::sort(stats_, [&](const prof::Stat& a, const prof::Stat& b) { return sortExclusive_ ? a.exclusiveNs > b.exclusiveNs : a.inclusiveNs > b.inclusiveNs; });
    events_.clear();
    if (frames_.size() > std::size_t(selected_)) {
        const prof::FrameMark& f = frames_[frames_.size() - 1 - std::size_t(selected_)];
        const u64 span = u64(double(f.durNs) / zoom_), from = u64(std::max<i64>(0, i64(f.startNs) + i64(pan_ * float(f.durNs))));
        for (const auto& v : fileEvents_)
            if (v.e.t <= from + span && v.e.t + v.e.dur >= from) events_.push_back(v);
    }
    memory_.clear();
}

ProfilerPanel::Pulled ProfilerPanel::pullLive(const PullRequest& r, std::vector<u8>& memoryKind) {
    PHX_PROFILE_SCOPE("ProfilerPanel::pull");
    Pulled p;
    p.frames = !r.paused || r.frames.empty() ? prof::recentFrames(240) : r.frames;
    p.threads = prof::threads();
    p.stats = prof::stats();
    p.names = prof::names();
    p.capture = prof::captureStatus();
    std::ranges::sort(p.stats, [&](const prof::Stat& a, const prof::Stat& b) { return r.sortExclusive ? a.exclusiveNs > b.exclusiveNs : a.inclusiveNs > b.inclusiveNs; });
    if (p.frames.size() > std::size_t(r.selected)) {
        const prof::FrameMark& f = p.frames[p.frames.size() - 1 - std::size_t(r.selected)];
        const u64 span = u64(double(f.durNs) / r.zoom), from = u64(i64(f.startNs) + i64(r.pan * float(f.durNs)));
        p.events = prof::events(from, from + span);
    }
    // memory: the latest counter samples of the last seconds, in 50 ms buckets (the samples come
    // in time order; which names are memory is worked out once per name, not per sample)
    for (std::size_t id = memoryKind.size(); id < p.names.size(); ++id)
        memoryKind.push_back(p.names[id].starts_with("mem.") ? 1 : p.names[id] == "gc.heapBytes" ? 2 : 0);
    const u64 now = prof::now();
    u64 bucket = ~0ull;
    for (const prof::EventView& v : prof::counterHistory(now > 10000000000ull ? now - 10000000000ull : 0)) {
        const u8 kind = v.e.name < memoryKind.size() ? memoryKind[v.e.name] : 0;
        if (!kind) continue;
        if (v.e.t / 50000000ull != bucket) bucket = v.e.t / 50000000ull, p.memory.push_back({});
        Sample& s = p.memory.back();
        s.t = v.e.t;
        if (kind == 1) s.memMB += double(i64(v.e.arg)) / 1048576.0;
        else s.heapMB = double(i64(v.e.arg)) / 1048576.0;
    }
    return p;
}

void ProfilerPanel::click(f32 x, f32 y, const phx::ui::Rect& b) {
    if (y < b.y + 34.0f && x >= b.x && x < b.x + 280.0f) details_ = x >= b.x + 140.0f;
}

void ProfilerPanel::draw(phx::ui::Painter& p, const phx::ui::Rect& bounds) const {
    if (!open_) return;
    const f32 lh = p.lineHeight() + 3.0f, pad = 8.0f;
    const u32 panel = rgba(8, 10, 14, 215), dim = rgba(150, 158, 170), text = rgba(225, 230, 236), accent = rgba(120, 200, 255);
    const f32 x0 = bounds.x, y0 = bounds.y, pw = bounds.w, ph = bounds.h;
    p.fillRoundedRect({x0, y0, pw, ph}, 8.0f, panel);
    const f32 left = x0 + pad, right = x0 + pw - pad;
    f32 y = y0 + pad;

    p.drawText(left, y, "Performance", details_ ? dim : accent);
    p.drawText(left + 140.0f, y, "Details", details_ ? accent : dim);
    y += 30.0f;
    if (!details_) {
        const prof::FrameMark* f = frames_.size() > 1 ? &frames_[frames_.size() - 2] : nullptr;
        p.drawText(left, y, "FRAME TIME", accent);
        y += lh;
        p.drawText(left, y, f ? std::format("{:.2f} ms    {:.1f} FPS", double(f->durNs) * 1e-6, f->durNs ? 1e9 / double(f->durNs) : 0.0) : "Waiting for frame data", text);
        y += lh + 8;
        const f32 graphW = std::max(0.0f, pw - 2 * pad), graphH = std::min(100.0f, std::max(20.0f, ph * 0.19f));
        p.fillRect({left, y, graphW, graphH}, rgba(20, 25, 32));
        double peak = 16.7e6;
        for (const auto& frame : frames_) peak = std::max(peak, double(frame.durNs));
        if (!frames_.empty()) {
            const f32 column = graphW / f32(frames_.size());
            for (std::size_t i = 0; i < frames_.size(); ++i) {
                const f32 height = f32(double(frames_[i].durNs) / peak) * graphH;
                p.fillRect({left + f32(i) * column, y + graphH - height, std::max(1.0f, column - 1), height}, accent);
            }
        }
        y += graphH + lh;
        p.drawText(left, y, "MEMORY", accent); y += lh;
        if (!memory_.empty()) p.drawText(left, y, std::format("Allocator sum (may overlap): {:.1f} MiB   Managed heap: {:.1f} MiB", memory_.back().memMB, memory_.back().heapMB), text);
        else p.drawText(left, y, "Waiting for memory counters", dim);
        y += lh * 2;
        p.drawText(left, y, std::format("THREADS  {}", threads_.size()), accent); y += lh;
        for (const auto& t : threads_) {
            if (y + lh > y0 + ph - pad) break;
            p.drawText(left, y, t.name, text);
            p.drawText(left + std::min(240.0f, graphW * .48f), y, phx::jobs::threadRoleName(u32(t.role)), dim);
            y += lh;
        }
        return;
    }

    static constexpr const char* modes[] = {"off", "counters", "trace"};
    const u32 m = prof::mode();
    const prof::FrameMark* sel = frames_.size() > std::size_t(selected_) ? &frames_[frames_.size() - 1 - std::size_t(selected_)] : nullptr;
    p.drawText(left, y,
               std::format("PHX profiler  [{}]{}  frame {}  {} ms   capture: {}  depth {}{}{}", file_ ? "file" : modes[std::min<u32>(m, 2)], paused_ ? "  PAUSED" : "",
                           sel ? sel->number : 0, sel ? ms(double(sel->durNs)) : "-", capture_.running ? "running" : capture_.complete ? "done" : "none", maxDepth_,
                           typing_ || !filter_.empty() ? std::format("  filter \"{}{}\"", filter_, typing_ ? "_" : "") : std::string(),
                           status_.empty() ? "" : "  · " + status_),
               text);
    const std::string keys = "Alt+ Space pause  ←→ frame  ↑↓ zoom  [] pan  T threads  S sort  D depth  F filter  C capture  E export  O open";
    p.drawText(right - p.textWidth(keys), y, keys, dim);
    y += lh + 2.0f;

    // ---- frame history (selected frame outlined)
    const f32 statsW = std::min(pw * 0.34f, 520.0f), tlRight = right - statsW - pad, tlW = tlRight - left;
    const f32 gh = 2.5f * lh;
    p.fillRect({left, y, tlW, gh}, rgba(0, 0, 0, 90));
    if (!frames_.empty()) {
        double worst = 0;
        for (const auto& f : frames_) worst = std::max(worst, double(f.durNs));
        const double scale = std::max(worst, 16.7e6);
        const f32 colW = tlW / f32(std::max<std::size_t>(frames_.size(), 120));
        for (std::size_t i = 0; i < frames_.size(); ++i) {
            const f32 hh = f32(double(frames_[i].durNs) / scale) * gh, x = left + tlW - f32(frames_.size() - i) * colW;
            const bool isSel = i == frames_.size() - 1 - std::size_t(selected_);
            p.fillRect({x, y + gh - hh, std::max(1.0f, colW - 1.0f), hh}, isSel ? accent : frames_[i].durNs < 16700000 ? rgba(110, 220, 120) : rgba(250, 90, 70));
        }
        const f32 l60 = f32(16.7e6 / scale) * gh;
        if (l60 < gh) p.fillRect({left, y + gh - l60, tlW, 1.0f}, rgba(255, 255, 255, 60));
        p.drawText(left + 4, y + 2, std::format("{} ms max", ms(worst)), dim);
    }
    y += gh + 6.0f;

    // ---- timeline of the selected frame
    const f32 nameW = p.textWidth("worker 00 (worker) ") + 4.0f, barL = left + nameW, barW = tlRight - barL;
    if (sel) {
        const double span = double(sel->durNs) / zoom_, from = double(sel->startNs) + double(pan_) * double(sel->durNs);
        auto xOf = [&](double t) { return barL + f32((t - from) / span) * barW; };
        // ticks
        for (int i = 0; i <= 4; ++i) {
            const f32 x = barL + barW * f32(i) / 4.0f;
            p.fillRect({x, y, 1.0f, lh * 1.2f}, rgba(255, 255, 255, 50));
            p.drawText(x + 3, y, std::format("{:.2f} ms", (from - double(sel->startNs) + span * i / 4.0) * 1e-6), dim);
        }
        y += lh * 1.3f;
        // lanes: one per OS thread (filter by role), then the GPU
        std::vector<std::pair<u64, std::string>> lanes;
        for (const auto& t : threads_) {
            if (roleFilter_ >= 0 && int(t.role) != roleFilter_) continue;
            if (std::ranges::any_of(lanes, [&](const auto& l) { return l.first == t.osThread; })) continue;
            const bool any = std::ranges::any_of(events_, [&](const prof::EventView& v) { return v.thread == t.osThread && v.e.type != PHX_EV_GPU && v.e.type != PHX_EV_COUNTER; });
            if (t.osThread == 1 || t.osThread == 2) continue; // (the GPU lanes of an opened trace: drawn below)
            if (any) lanes.emplace_back(t.osThread, std::format("{} ({})", t.name, phx::jobs::threadRoleName(u32(t.role))));
        }
        const bool gpu = std::ranges::any_of(events_, [](const prof::EventView& v) { return v.e.type == PHX_EV_GPU && v.e.arg2 == 0; });
        const bool uploads = std::ranges::any_of(events_, [](const prof::EventView& v) { return v.e.type == PHX_EV_GPU && v.e.arg2 == 1; });
        const f32 rowH = lh * 0.8f, laneBottom = y0 + ph - pad - 2.0f * lh;
        auto drawSpan = [&](f32 yy, double t, double dur, u32 colour, const std::string& label) {
            const f32 a = std::max(barL, xOf(t)), b = std::min(barL + barW, xOf(t + dur));
            if (b <= a || b < barL || a > barL + barW) return;
            p.fillRect({a, yy, std::max(1.0f, b - a), rowH - 1.0f}, colour);
            if (b - a > p.textWidth(label) + 4.0f) p.drawText(a + 2.0f, yy - 2.0f, label, rgba(10, 10, 12));
        };
        auto nameOf = [&](u32 id) { return id < names_.size() ? names_[id] : std::format("#{}", id); };
        for (const auto& [tid, label] : lanes) {
            if (y + rowH > laneBottom) break;
            int maxDepth = 0;
            for (const auto& v : events_)
                if (v.thread == tid && v.e.type == PHX_EV_SCOPE) maxDepth = std::max<int>(maxDepth, v.e.depth);
            maxDepth = std::min(maxDepth, maxDepth_ - 1);
            p.drawText(left, y - 2.0f, label, dim);
            for (const auto& v : events_) {
                if (v.thread != tid) continue;
                const auto& e = v.e;
                switch (e.type) {
                case PHX_EV_SCOPE:
                    if (e.depth < maxDepth_) {
                        const std::string n = nameOf(e.name);
                        drawSpan(y + rowH * f32(e.depth), double(e.t), double(e.dur), matches(n) ? hashColour(n) : rgba(45, 48, 54), n);
                    }
                    break;
                case PHX_EV_JOB_RUN:
                    // queue wait as a thin bar before it, then the run
                    if (e.arg2) p.fillRect({std::max(barL, xOf(double(e.t - e.arg2))), y + rowH * f32(maxDepth + 1) - 3.0f,
                                            std::max(1.0f, std::min(xOf(double(e.t)), barL + barW) - std::max(barL, xOf(double(e.t - e.arg2)))), 2.0f},
                                           rgba(240, 200, 80, 160));
                    drawSpan(y, double(e.t), double(e.dur), rgba(150, 230, 110), std::format("job {}", kLevels[std::min<u32>(e.name, 5)]));
                    break;
                case PHX_EV_WAIT: drawSpan(y, double(e.t), double(e.dur), rgba(70, 74, 82), "wait " + nameOf(e.name)); break;
                case PHX_EV_LOCK: drawSpan(y, double(e.t), double(e.dur), rgba(240, 80, 70), "lock " + nameOf(e.name)); break;
                case PHX_EV_JOB_EXEC: drawSpan(y, double(e.t), double(e.dur), rgba(90, 200, 170), "job"); break;
                case PHX_EV_GC: drawSpan(y, double(e.t), double(e.dur), rgba(220, 130, 220), "gc " + nameOf(e.name)); break;
                case PHX_EV_IPC_SEND:
                case PHX_EV_IPC_RECEIVE: {
                    const f32 x = xOf(double(e.t));
                    if (x >= barL && x <= barL + barW) p.fillRect({x, y, 2.0f, rowH * f32(maxDepth + 1)}, e.type == PHX_EV_IPC_SEND ? accent : rgba(255, 170, 90));
                    break;
                }
                default: break;
                }
            }
            y += rowH * f32(maxDepth + 1) + 3.0f;
        }
        if (gpu && y + rowH <= laneBottom) {
            p.drawText(left, y - 2.0f, "GPU queue", dim);
            for (const auto& v : events_)
                if (v.e.type == PHX_EV_GPU && v.e.arg2 == 0) drawSpan(y, double(v.e.t), double(v.e.dur), hashColour(nameOf(v.e.name)), nameOf(v.e.name));
            y += rowH + 3.0f;
        }
        if (uploads && y + rowH <= laneBottom) {
            p.drawText(left, y - 2.0f, "GPU uploads", dim);
            for (const auto& v : events_)
                if (v.e.type == PHX_EV_GPU && v.e.arg2 == 1) drawSpan(y, double(v.e.t), double(v.e.dur), rgba(250, 190, 110), nameOf(v.e.name));
            y += rowH + 3.0f;
        }
        // window figures: jobs, queue wait, waits, IPC, GC
        u64 jobs = 0, waitNs = 0, queueNs = 0, sends = 0, gcNs = 0, lockNs = 0;
        for (const auto& v : events_) {
            if (v.e.type == PHX_EV_JOB_RUN) ++jobs, queueNs += v.e.arg2;
            if (v.e.type == PHX_EV_WAIT) waitNs += v.e.dur;
            if (v.e.type == PHX_EV_IPC_SEND) ++sends;
            if (v.e.type == PHX_EV_GC) gcNs += v.e.dur;
            if (v.e.type == PHX_EV_LOCK) lockNs += v.e.dur;
        }
        p.drawText(left, laneBottom,
                   std::format("in view: {} jobs (avg queue wait {} us), waits {} ms, lock contention {} ms, ipc sends {}, gc {} ms, threads: {}", jobs,
                               jobs ? std::format("{:.1f}", double(queueNs) / double(jobs) * 1e-3) : "-", ms(double(waitNs)), ms(double(lockNs)), sends, ms(double(gcNs)),
                               roleFilter_ < 0 ? "all threads" : phx::jobs::threadRoleName(u32(roleFilter_))),
                   dim);
    } else {
        p.drawText(left, y, "no frames recorded yet (trace mode starts with the panel)", dim);
    }
    // memory line
    if (!memory_.empty()) {
        const Sample& s = memory_.back();
        double peak = 0;
        for (const auto& x : memory_) peak = std::max(peak, x.memMB);
        const f32 sy = y0 + ph - pad - lh, sw = tlW * 0.35f, sx = right - statsW - pad - sw;
        p.drawText(left, sy, std::format("memory (registered allocators, GPU included) {:.1f} MB, peak {:.1f}   managed heap {:.2f} MB", s.memMB, peak, s.heapMB), dim);
        p.fillRect({sx, sy + 2.0f, sw, lh - 4.0f}, rgba(0, 0, 0, 90));
        for (std::size_t i = 0; i < memory_.size(); ++i) {
            const f32 hh = peak > 0 ? f32(memory_[i].memMB / peak) * (lh - 4.0f) : 0.0f;
            p.fillRect({sx + sw * f32(i) / f32(memory_.size()), sy + lh - 2.0f - hh, std::max(1.0f, sw / f32(memory_.size())), hh}, accent);
        }
    }

    // ---- function statistics
    f32 sx = tlRight + pad, sy = y0 + pad + 30.0f + lh + 2.0f;
    p.drawText(sx, sy, sortExclusive_ ? "functions by exclusive time" : "functions by inclusive time", text);
    sy += lh;
    p.drawText(sx, sy, "name", dim);
    const bool cpu = std::ranges::any_of(stats_, [](const prof::Stat& s) { return s.cpuNs > 0; });
    const f32 c1 = right - p.textWidth("000000000 ") - p.textWidth("00000.000 ") * (cpu ? 3 : 2) - p.textWidth("0000.00");
    p.drawText(c1, sy, cpu ? "calls      incl ms    excl ms     cpu ms   avg us" : "calls      incl ms    excl ms   avg us", dim);
    sy += lh;
    for (const auto& s : stats_) {
        if (sy + lh > y0 + ph - pad) break;
        if (!matches(s.name)) continue;
        if (cpu) {
            p.drawText(sx, sy, s.name.size() > 30 ? s.name.substr(0, 29) + "…" : s.name, text);
            p.drawText(c1, sy, std::format("{:>9} {:>10.3f} {:>10.3f} {:>10.3f} {:>8.2f}", s.calls, double(s.inclusiveNs) * 1e-6, double(s.exclusiveNs) * 1e-6,
                                           double(s.cpuNs) * 1e-6, s.calls ? double(s.inclusiveNs) / double(s.calls) * 1e-3 : 0.0),
                       dim);
            sy += lh;
            continue;
        }
        p.drawText(sx, sy, s.name.size() > 34 ? s.name.substr(0, 33) + "…" : s.name, text);
        p.drawText(c1, sy, std::format("{:>9} {:>10.3f} {:>10.3f} {:>8.2f}", s.calls, double(s.inclusiveNs) * 1e-6, double(s.exclusiveNs) * 1e-6,
                                       s.calls ? double(s.inclusiveNs) / double(s.calls) * 1e-3 : 0.0),
                   dim);
        sy += lh;
    }
}

} // namespace ots
