#include "phx/kernel/Diagnostics.hpp"
#include "phx/memory/Heap.h"

#include "phx/executive/ModuleManager.hpp"
#include "phx/executive/ObjectManager.hpp"
#include "phx/executive/ResourceManager.hpp"
#include "phx/executive/ServiceManager.hpp"
#include "phx/kernel/Ipc.hpp"
#include "phx/kernel/Kernel.hpp"
#include "phx/kernel/Scheduler.hpp"
#include "phx/profile/Profiler.hpp"

#include <sstream>

#include <format>

namespace phx::kernel {

namespace {

constexpr std::size_t kEvents = 256;

std::string esc(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 2);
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
    return o;
}
const char* roleName(jobs::ThreadRole r) { return jobs::threadRoleName(r); }
const char* stateName(PhxModuleState s) {
    static constexpr const char* n[] = {"loaded", "initialized", "running", "stopped", "drained", "shut down", "failed"};
    return u32(s) < 7 ? n[u32(s)] : "?";
}
const char* levelName(PhxLogLevel l) {
    static constexpr const char* n[] = {"debug", "info", "warn", "error"};
    return u32(l) < 4 ? n[u32(l)] : "?";
}
void PHX_CALL appendTo(void* writer, const char* json, uint64_t length) { static_cast<std::string*>(writer)->append(json, std::size_t(length)); }

} // namespace

Diagnostics::Diagnostics(const PhxOsalApi& osal) : osal_(osal), startNs_(osal.monotonicNs()) {}

Diagnostics::~Diagnostics() { stopListening(); }

PhxCounterId Diagnostics::counter(const std::string& name, PhxCounterKind kind, const std::string& owner) {
    std::lock_guard l(mutex_);
    if (const auto it = counterIds_.find(name); it != counterIds_.end()) return it->second;
    const std::size_t n = counterCount_.load(std::memory_order_relaxed);
    if (n >= kMaxCounters) return 0;
    auto c = std::make_unique<Counter>();
    c->name = name, c->owner = owner, c->kind = kind;
    counters_[n] = std::move(c);
    counterCount_.store(n + 1, std::memory_order_release); // published after the slot is filled
    return counterIds_[name] = PhxCounterId(n + 1);
}
// (counters are never removed: an id stays valid, the pointer stable)
void Diagnostics::add(PhxCounterId id, i64 delta) {
    if (id == 0 || id > counterCount_.load(std::memory_order_acquire)) return;
    counters_[id - 1]->value.fetch_add(delta, std::memory_order_relaxed);
}
void Diagnostics::set(PhxCounterId id, i64 v) {
    if (id == 0 || id > counterCount_.load(std::memory_order_acquire)) return;
    counters_[id - 1]->value.store(v, std::memory_order_relaxed);
}
i64 Diagnostics::value(PhxCounterId id) const {
    if (id == 0 || id > counterCount_.load(std::memory_order_acquire)) return 0;
    return counters_[id - 1]->value.load(std::memory_order_relaxed);
}

PhxResult Diagnostics::addProvider(const std::string& section, PhxDiagnosticsProvider fn, void* user, const std::string& owner) {
    if (section.empty() || !fn) return PHX_E_INVALID_ARGUMENT;
    std::lock_guard l(mutex_);
    if (providers_.contains(section)) return PHX_E_BUSY;
    providers_[section] = {fn, user, owner};
    return PHX_OK;
}
PhxResult Diagnostics::removeProvider(const std::string& section) {
    std::lock_guard l(mutex_);
    return providers_.erase(section) ? PHX_OK : PHX_E_NOT_FOUND;
}

void Diagnostics::event(PhxLogLevel level, const std::string& source, const std::string& text) {
    std::lock_guard l(mutex_);
    events_.push_back({double(osal_.monotonicNs() - startNs_) * 1e-9, level, source, text});
    if (events_.size() > kEvents) events_.pop_front();
}

std::string Diagnostics::snapshotJson() const {
    Kernel& k = Kernel::get();
    std::string j = "{";
    // runtime
    PhxOsalInfo info{};
    info.header.size = sizeof info;
    osal_.getInfo(&info);
    const PhxBootInfo& boot = k.boot();
    j += std::format(R"("runtime":{{"pid":{},"uptime":{:.3f},"os":"{}","backend":"{}","cpus":{},"kernelAbi":"{}.{}","bootAbi":"{}.{}","headless":{},"application":"{}","diagnosticsPort":{}}})",
                     osal_.processCurrentId(), double(osal_.monotonicNs() - startNs_) * 1e-9, esc(info.osName), esc(info.backendName), info.logicalCpus,
                     PHX_KERNEL_ABI_MAJOR, PHX_KERNEL_ABI_MINOR, PHX_VERSION_MAJOR(boot.header.abiVersion), PHX_VERSION_MINOR(boot.header.abiVersion),
                     boot.flags & PHX_BOOT_HEADLESS ? "true" : "false", esc(std::string(boot.applicationPath.data, std::size_t(boot.applicationPath.length))), port_);
    // modules, services
    j += ",\"modules\":[";
    bool first = true;
    for (const auto& m : k.modules().list())
        j += std::format(R"({}{{"handle":"{:016x}","name":"{}","version":"{}.{}","state":"{}","path":"{}"}})", first ? "" : ",", m.handle.value, esc(m.name),
                         PHX_VERSION_MAJOR(m.version), PHX_VERSION_MINOR(m.version), stateName(m.state), esc(m.path)),
            first = false;
    j += "],\"services\":[";
    first = true;
    for (const auto& s : executive::ServiceManager::get().list())
        j += std::format(R"({}{{"name":"{}","version":"{}.{}","owner":"{:016x}"}})", first ? "" : ",", esc(s.name), PHX_VERSION_MAJOR(s.version), PHX_VERSION_MINOR(s.version),
                         s.owner.value),
            first = false;
    // threads
    j += "],\"threads\":[";
    first = true;
    for (const auto& t : ThreadManager::get().snapshot())
        j += std::format(R"({}{{"id":{},"role":"{}","name":"{}","osId":{}}})", first ? "" : ",", t.id, roleName(t.role), esc(t.name), t.osId), first = false;
    j += std::format("],\"oversubscribed\":{}", ThreadManager::get().oversubscribed() ? "true" : "false");
    // scheduler
    {
        const Scheduler::Stats st = k.scheduler().stats();
        const Scheduler::Load ld = k.scheduler().load();
        static constexpr const char* names[] = {"critical", "near", "view", "ahead", "far", "idle"};
        j += std::format(R"(,"scheduler":{{"workers":{},"running":{},"deferredByReservation":{},"deferredByBudget":{},"jobs":{},"steals":{},"levels":[)", ld.workers,
                         ld.running, st.deferredByReservation, st.deferredByBudget, st.jobs.executed, st.jobs.steals);
        for (std::size_t i = 0; i < kLevels; ++i)
            j += std::format(R"({}{{"level":"{}","queued":{},"submitted":{},"executed":{},"cancelled":{},"waitAvgUs":{:.1f},"waitMaxUs":{:.1f},"runAvgUs":{:.1f}}})",
                             i ? "," : "", names[i], ld.queued[i], st.submitted[i], st.executed[i], st.cancelled[i],
                             st.executed[i] ? double(st.waitNsTotal[i]) / double(st.executed[i]) * 1e-3 : 0.0, double(st.waitNsMax[i]) * 1e-3,
                             st.executed[i] ? double(st.runNsTotal[i]) / double(st.executed[i]) * 1e-3 : 0.0);
        j += "]}";
    }
    // objects (the kernel's own table types; modules add theirs through providers)
    j += ",\"objects\":[";
    first = true;
    for (const auto& t : executive::ObjectManager::get().types())
        j += std::format(R"({}{{"kind":{},"name":"{}","owner":"{}","live":{},"created":{},"destroyed":{},"staleAccesses":{},"retiredSlots":{}}})", first ? "" : ",", t.kind,
                         esc(t.name), esc(t.owner), t.live, t.created, t.destroyed, t.staleAccesses, t.retiredSlots),
            first = false;
    // IPC
    j += "],\"ipc\":[";
    first = true;
    for (const auto& p : Ipc::get().ports())
        j += std::format(R"({}{{"port":"{}","capacity":{},"depth":{},"sent":{},"received":{},"rejectedFull":{},"highWater":{}}})", first ? "" : ",", esc(p.name), p.capacity,
                         p.depth, p.stats.sent, p.stats.received, p.stats.rejectedFull, p.stats.highWater),
            first = false;
    // resources
    j += "],\"resources\":[";
    first = true;
    for (const auto& r : executive::ResourceManager::get().snapshot())
        j += std::format(R"({}{{"pool":"{}","count":{},"cpuBytes":{},"gpuBytes":{},"pending":{}}})", first ? "" : ",", esc(r.name), r.usage.count, r.usage.cpuBytes,
                         r.usage.gpuBytes, r.usage.pending),
            first = false;
    j += "]";
    // counters, providers, events (under the registry's lock; providers must not call back into it)
    std::lock_guard l(mutex_);
    j += ",\"counters\":[";
    first = true;
    for (std::size_t i = 0; i < counterCount_.load(std::memory_order_acquire); ++i)
        if (const auto& c = counters_[i]) j += std::format(R"({}{{"name":"{}","kind":"{}","owner":"{}","value":{}}})", first ? "" : ",", esc(c->name), c->kind == PHX_GAUGE ? "gauge" : "counter", esc(c->owner),
                         c->value.load(std::memory_order_relaxed)),
            first = false;
    j += "],\"sections\":{";
    first = true;
    for (const auto& [name, p] : providers_) {
        std::string section;
        p.fn(p.user, &section, appendTo);
        j += std::format(R"({}"{}":{})", first ? "" : ",", esc(name), section.empty() ? "null" : section);
        first = false;
    }
    j += "},\"events\":[";
    first = true;
    for (const Event& e : events_)
        j += std::format(R"({}{{"t":{:.3f},"level":"{}","source":"{}","text":"{}"}})", first ? "" : ",", e.t, levelName(e.level), esc(e.source), esc(e.text)), first = false;
    j += "]}";
    return j;
}

// ---- the phxctl endpoint

bool Diagnostics::listen(u16 port) {
    if (osal_.socketCreate(PHX_SOCKET_TCP, &listener_) != PHX_OK) return false;
    PhxSocketAddress a{{127, 0, 0, 1}, port, 0};
    if (osal_.socketBind(listener_, &a) != PHX_OK || osal_.socketListen(listener_, 8) != PHX_OK || osal_.socketLocalAddress(listener_, &a) != PHX_OK) {
        osal_.socketClose(listener_), listener_ = nullptr;
        return false;
    }
    osal_.socketSetNonBlocking(listener_, 1);
    port_ = a.port;
    // <temp>/phx-<pid>.port: how phxctl finds running runtimes
    char tmp[1024];
    uint64_t n = 0;
    if (osal_.tempDirectory(tmp, sizeof tmp, &n) == PHX_OK) {
        portFile_ = std::format("{}/phx-{}.port", std::string(tmp, std::size_t(n)), osal_.processCurrentId());
        PhxOsalFile* f = nullptr;
        if (osal_.fileOpen({portFile_.data(), portFile_.size()}, PHX_FILE_WRITE, &f) == PHX_OK) {
            const std::string text = std::to_string(port_) + "\n";
            uint64_t done = 0;
            osal_.fileWrite(f, text.data(), text.size(), &done);
            osal_.fileClose(f);
        }
    }
    server_ = ServiceThread("phx-diagnostics", [this](std::stop_token stop) { serve(stop); });
    return true;
}

void Diagnostics::stopListening() {
    server_.requestStop();
    server_.join();
    if (listener_) osal_.socketClose(listener_), listener_ = nullptr;
    if (!portFile_.empty()) osal_.fileRemove({portFile_.data(), portFile_.size()}), portFile_.clear();
    port_ = 0;
}

void Diagnostics::serve(std::stop_token stop) {
    while (!stop.stop_requested()) {
        PhxOsalSocket* c = nullptr;
        PhxSocketAddress peer{};
        if (osal_.socketAccept(listener_, &c, &peer) != PHX_OK) {
            osal_.sleepNs(100000000); // 100 ms: an idle endpoint wakes ten times a second (phxctl waits that long at most)
            continue;
        }
        // one line in, one answer out, close (a slow client gets 2 s)
        osal_.socketSetNonBlocking(c, 1);
        std::string line;
        const u64 until = osal_.monotonicNs() + 2000000000ull;
        char b[512];
        while (line.find('\n') == std::string::npos && line.size() < 4096 && osal_.monotonicNs() < until) {
            uint64_t got = 0;
            const PhxResult r = osal_.socketReceive(c, b, sizeof b, &got);
            if (r == PHX_OK && got > 0) line.append(b, std::size_t(got));
            else if (r == PHX_E_WOULD_BLOCK) osal_.sleepNs(1000000);
            else break;
        }
        if (const auto e = line.find_first_of("\r\n"); e != std::string::npos) line.resize(e);
        std::string answer;
        try {
            answer = handle(line);
        } catch (const std::exception& ex) {
            answer = std::format("{{\"error\":\"{}\"}}", esc(ex.what()));
        }
        answer += "\n";
        osal_.socketSetNonBlocking(c, 0);
        for (std::size_t sent = 0; sent < answer.size();) {
            uint64_t n = 0;
            if (osal_.socketSend(c, answer.data() + sent, answer.size() - sent, &n) != PHX_OK || n == 0) break;
            sent += std::size_t(n);
        }
        osal_.socketClose(c);
    }
}

std::string Diagnostics::handle(const std::string& command) {
    if (command == "snapshot" || command.empty()) return snapshotJson();
    if (command == "shutdown") {
        event(PHX_LOG_INFO, "phxctl", "shutdown requested");
        Kernel::get().requestShutdown(0);
        return "{\"ok\":true}";
    }
    if (command.starts_with("event ")) {
        event(PHX_LOG_INFO, "phxctl", command.substr(6));
        return "{\"ok\":true}";
    }
    if (command.starts_with("profile")) return profileCommand(command.size() > 8 ? command.substr(8) : std::string());
    if (command == "memory hot reset") return phxHeapHotReset(), std::string("{\"ok\":true}"); // (the memory debugger's hot spots from now)
    return "{\"error\":\"unknown command (snapshot, shutdown, event <text>, profile ..., memory hot reset)\"}";
}

// profile status | mode off|counters|trace | start | stop | capture frames N | capture ms N |
// spike <ms> [windowMs] | top [N] | reset | export
std::string Diagnostics::profileCommand(const std::string& args) {
    std::istringstream in(args);
    std::string verb;
    in >> verb;
    auto status = [] {
        const profile::CaptureStatus s = profile::captureStatus();
        static constexpr const char* modes[] = {"off", "counters", "trace"};
        const u32 m = profile::mode();
        return std::format(R"j({{"mode":"{}","capture":{{"running":{},"complete":{},"reason":"{}","events":{},"dropped":{},"frames":{},"durationMs":{:.3f}}},"threads":{}}})j",
                           modes[m < 3 ? m : 0], s.running, s.complete, esc(s.reason), s.events, s.dropped, s.frames,
                           double((s.running ? profile::now() : s.endNs) - std::min(s.startNs, s.running ? profile::now() : s.endNs)) * 1e-6, profile::threads().size());
    };
    if (verb.empty() || verb == "status") return status();
    if (verb == "mode") {
        std::string m;
        in >> m;
        profile::setMode(m == "trace" ? PHX_PROFILE_TRACE : m == "counters" ? PHX_PROFILE_COUNTERS : PHX_PROFILE_OFF);
        return status();
    }
    if (verb == "start") return profile::startCapture(0, 0), status();
    if (verb == "stop") return profile::stopCapture(), status();
    if (verb == "capture") {
        std::string unit;
        u64 n = 0;
        in >> unit >> n;
        if (!n) return R"({"error":"capture frames <N> | capture ms <N>"})";
        profile::startCapture(unit == "frames" ? n : 0, unit == "frames" ? 0 : n * 1000000ull);
        return status();
    }
    if (verb == "spike") {
        double ms = 0, window = 1000;
        in >> ms >> window;
        profile::armSpikeCapture(ms, u64(window * 1e6));
        return status();
    }
    if (verb == "reset") return profile::resetStats(), status();
    if (verb == "export") return profile::exportChromeTrace();
    if (verb == "top") {
        std::size_t n = 30;
        in >> n;
        std::string j = R"({"functions":[)";
        bool first = true;
        for (const profile::Stat& s : profile::stats()) {
            if (n-- == 0) break;
            j += std::format(R"j({}{{"name":"{}","calls":{},"inclusiveNs":{},"exclusiveNs":{},"maxNs":{}}})j", first ? "" : ",", esc(s.name), s.calls, s.inclusiveNs, s.exclusiveNs, s.maxNs);
            first = false;
        }
        j += "],\"frames\":[";
        first = true;
        for (const float f : profile::frameHistory()) j += std::format("{}{:.3f}", first ? "" : ",", f), first = false;
        return j + "]}";
    }
    return R"({"error":"profile status|mode <off|counters|trace>|start|stop|capture frames N|capture ms N|spike <ms> [windowMs]|top [N]|reset|export"})";
}

} // namespace phx::kernel
