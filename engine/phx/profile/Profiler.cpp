#include "phx/profile/Profiler.hpp"
#include "phx/core/ThreadRole.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>

#if defined(__linux__)
#include <pthread.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <time.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace phx::profile {

namespace {

u32 initialMode() {
    const char* m = std::getenv("PHX_PROFILE");
    if (!m) return PHX_PROFILE_OFF;
    const std::string_view v(m);
    return v == "trace" ? PHX_PROFILE_TRACE : v == "counters" ? PHX_PROFILE_COUNTERS : PHX_PROFILE_OFF;
}
u32 ringCapacity() {
    const char* e = std::getenv("PHX_PROFILE_EVENTS");
    u64 n = e ? std::strtoull(e, nullptr, 10) : 0;
    if (n < 1024) n = 1u << 15; // 32768 events = 1.3 MB per thread
    u64 p = 1;
    while (p < n) p <<= 1;
    return u32(std::min<u64>(p, 1u << 24));
}
u64 osThreadId() {
#if defined(__linux__)
    return u64(syscall(SYS_gettid));
#elif defined(__APPLE__)
    u64 id = 0;
    pthread_threadid_np(nullptr, &id);
    return id;
#elif defined(_WIN32)
    return GetCurrentThreadId();
#else
    return u64(std::hash<std::thread::id>{}(std::this_thread::get_id()));
#endif
}
constexpr i64 kNoCpuClock = INT64_MIN;
// the calling thread's CPU-time clock, readable from other threads (utilisation samples)
i64 cpuClockOfThisThread() {
#if defined(__linux__)
    clockid_t c;
    return pthread_getcpuclockid(pthread_self(), &c) == 0 ? i64(c) : kNoCpuClock; // (thread CPU clock ids are negative)
#else
    return kNoCpuClock;
#endif
}
const bool kCpuTiming = [] { const char* e = std::getenv("PHX_PROFILE_CPU"); return e && *e == '1'; }();

std::atomic<u32> gLocalMode{initialMode()};
const PhxProfilerApi* gMaster = nullptr; // set when this copy attached to the kernel's

// ---- the master's state (used when this copy is the master)
struct Master {
    std::mutex mutex;
    std::vector<std::string> names{""}; // id 0: none
    std::unordered_map<std::string, u32> ids;
    std::vector<PhxProfileBuffer*> buffers;
    // capture
    struct Copied {
        u32 buffer;
        PhxProfileEvent e;
    };
    std::vector<Copied> capture;
    std::vector<u64> readAt; // per buffer: events taken so far
    // frames and counter samples, kept apart as the collector goes (the panel's history, memory)
    std::vector<u64> historyAt; // per buffer: events looked at for them so far
    std::deque<Copied> frames, counters;
    static constexpr std::size_t kFrames = 1024, kCounters = 20000;
    CaptureStatus status;
    u64 frameTarget = 0, durationNs = 0, framesSeen = 0;
    double spikeMs = 0.0;
    u64 spikeWindowNs = 0, spikeScanAt = 0;
    std::vector<std::pair<void (*)(void*), void*>> samplers;
    u64 lastSampleNs = 0;
    std::mutex sampling; // held while samplers run (removeSampler waits on it)
    std::unordered_map<u64, std::pair<u64, u64>> cpuLast; // OS thread → (wall ns, CPU ns) of the last utilisation sample
    std::thread collector;
    bool collectorStarted = false;
    std::condition_variable cv;
    bool stopCollector = false;
};
Master& master() {
    static Master* m = new Master; // never destroyed: threads may still record at exit
    return *m;
}

thread_local PhxProfileBuffer* tBuffer = nullptr;
thread_local char tName[48] = "";
thread_local u32 tRole = 0;
thread_local u16 tDepth = 0;
thread_local u64 tChild[64];
struct ThreadEnd {
    void arm() {} // (a thread_local is only constructed, and so destroyed, once used)
    ~ThreadEnd() {
        if (tBuffer) tBuffer->alive = 0; // (the ring stays: its events may be in a capture)
    }
};
thread_local ThreadEnd tEnd;

inline void storeRelease(volatile u64* p, u64 v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
inline u64 loadAcquire(const volatile u64* p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }

PhxResult PHX_CALL registerBufferLocal(PhxProfileBuffer* b) {
    Master& m = master();
    std::lock_guard l(m.mutex);
    m.buffers.push_back(b);
    m.readAt.push_back(loadAcquire(&b->written));
    m.historyAt.push_back(loadAcquire(&b->written));
    return PHX_OK;
}
void PHX_CALL unregisterBufferLocal(PhxProfileBuffer* b) {
    Master& m = master();
    std::lock_guard l(m.mutex);
    if (const auto it = std::ranges::find(m.buffers, b); it != m.buffers.end()) (*it)->alive = 0; // (kept: see ThreadEnd)
}
u32 PHX_CALL internLocal(const char* name) {
    Master& m = master();
    std::lock_guard l(m.mutex);
    const std::string s(name ? name : "");
    if (const auto it = m.ids.find(s); it != m.ids.end()) return it->second;
    if (m.names.size() >= PHX_PROFILE_MAX_NAMES) return 0;
    const u32 id = u32(m.names.size());
    m.names.push_back(s);
    m.ids.emplace(s, id);
    return id;
}
void ensureCollector(Master& m);
void PHX_CALL setModeLocal(u32 mode) {
    gLocalMode.store(std::min<u32>(mode, PHX_PROFILE_TRACE), std::memory_order_relaxed);
    if (mode != PHX_PROFILE_OFF) { // (the samplers, the frame and counter history run on the collector)
        Master& m = master();
        std::lock_guard l(m.mutex);
        ensureCollector(m);
    }
}



PhxProfileBuffer* makeBuffer() {
    auto* b = new PhxProfileBuffer{};
    b->header = {PHX_PROFILER_ABI_VERSION, sizeof(PhxProfileBuffer)};
    b->osThread = osThreadId();
    b->capacity = ringCapacity();
    b->events = new PhxProfileEvent[b->capacity]{};
    b->stats = new PhxProfileStat[PHX_PROFILE_MAX_NAMES]{};
    b->alive = 1;
    b->cpuClock = cpuClockOfThisThread();
    tEnd.arm();
    if (tName[0]) std::snprintf(b->name, sizeof b->name, "%s", tName), b->role = tRole;
    else std::snprintf(b->name, sizeof b->name, "thread %llu", (unsigned long long)b->osThread);
    if (gMaster) gMaster->registerBuffer(b);
    else registerBufferLocal(b);
    return b;
}

} // namespace

std::atomic<u32>* gMode = &gLocalMode;

void setMode(PhxProfileMode m) {
    if (gMaster) gMaster->setMode(u32(m));
    else setModeLocal(u32(m));
}

u32 intern(const char* name) {
    // ids never change once given: each thread keeps those it asked for, so a name interned every
    // frame (the GPU passes) takes no lock after the first time (the master's lock is held by
    // viewers while they copy)
    thread_local std::unordered_map<std::string, u32> known;
    const std::string_view key(name ? name : "");
    if (const auto it = known.find(std::string(key)); it != known.end()) return it->second;
    const u32 id = gMaster ? gMaster->intern(name) : internLocal(name);
    if (id) known.emplace(key, id); // (0: the table was full; asked again next time)
    return id;
}

std::string nameOf(u32 id) {
    if (gMaster) {
        char b[256];
        return gMaster->nameOf(id, b, sizeof b) == ~0u ? std::format("#{}", id) : std::string(b);
    }
    Master& m = master();
    std::lock_guard l(m.mutex);
    return id < m.names.size() ? m.names[id] : std::format("#{}", id);
}

PhxProfileBuffer* thread() {
    if (!tBuffer && mode() != PHX_PROFILE_OFF) tBuffer = makeBuffer(); // (once per thread: the only allocation)
    return tBuffer;
}

void setThreadName(const char* name, u32 role) {
    // remembered for when the thread's ring is made (no ring while profiling is off)
    std::snprintf(tName, sizeof tName, "%s", name ? name : "");
    tRole = role;
    if (tBuffer) std::snprintf(tBuffer->name, sizeof tBuffer->name, "%s", tName), tBuffer->role = role;
}

void record(u16 type, u32 name, u64 t, u64 dur, u64 arg, u64 arg2) {
    PhxProfileBuffer* b = thread();
    if (!b) return;
    const u64 w = b->written;
    PhxProfileEvent& e = b->events[w & (b->capacity - 1)];
    e.t = t, e.dur = dur, e.arg = arg, e.arg2 = arg2, e.name = name, e.type = type, e.depth = tDepth;
    storeRelease(&b->written, w + 1);
}

u64 threadCpuNs() {
#if defined(__linux__) || defined(__APPLE__)
    timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return u64(ts.tv_sec) * 1000000000ull + u64(ts.tv_nsec);
#elif defined(_WIN32)
    FILETIME c, e, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return 0;
    return ((u64(k.dwHighDateTime) << 32 | k.dwLowDateTime) + (u64(u.dwHighDateTime) << 32 | u.dwLowDateTime)) * 100ull;
#else
    return 0;
#endif
}
bool cpuTiming() { return kCpuTiming; }

void contended(u32 name, u64 startNs, u64 durNs) {
    PhxProfileBuffer* b = thread();
    if (!b) return;
    if (name < PHX_PROFILE_MAX_NAMES) { // (its own statistics line: the lock's name)
        PhxProfileStat& s = b->stats[name];
        s.calls = s.calls + 1, s.inclusiveNs = s.inclusiveNs + durNs, s.exclusiveNs = s.exclusiveNs + durNs;
        if (durNs > s.maxNs) s.maxNs = durNs;
    }
    if (tDepth > 0) tChild[tDepth - 1] += 0; // (waiting stays inside the enclosing scope's exclusive time)
    if (mode() == PHX_PROFILE_TRACE) record(PHX_EV_LOCK, name, startNs, durNs);
}

void Scope::begin(u32 name) {
    if (!thread() || tDepth >= 64) return;
    name_ = name ? name : 0xFFFFFFFFu;
    tChild[tDepth++] = 0;
    if (kCpuTiming) cpu_ = threadCpuNs();
    start_ = now();
}

void Scope::end() {
    const u64 t = now(), dur = t - start_;
    --tDepth;
    const u64 excl = dur > tChild[tDepth] ? dur - tChild[tDepth] : 0;
    if (tDepth > 0) tChild[tDepth - 1] += dur;
    const u32 id = name_ == 0xFFFFFFFFu ? 0 : name_;
    PhxProfileBuffer* b = tBuffer;
    if (id < PHX_PROFILE_MAX_NAMES) { // owner-only writes: plain stores, read relaxed by the collector
        PhxProfileStat& s = b->stats[id];
        s.calls = s.calls + 1, s.inclusiveNs = s.inclusiveNs + dur, s.exclusiveNs = s.exclusiveNs + excl;
        if (dur > s.maxNs) s.maxNs = dur;
    }
    const u64 cpu = kCpuTiming ? threadCpuNs() - cpu_ : 0;
    if (cpu && id < PHX_PROFILE_MAX_NAMES) b->stats[id].cpuNs = b->stats[id].cpuNs + cpu;
    if (mode() == PHX_PROFILE_TRACE) record(PHX_EV_SCOPE, id, start_, dur, 0, cpu);
}

void span(u32 name, u64 startNs, u64 durNs) {
    PhxProfileBuffer* b = thread();
    if (!b) return;
    if (name < PHX_PROFILE_MAX_NAMES) {
        PhxProfileStat& s = b->stats[name];
        s.calls = s.calls + 1, s.inclusiveNs = s.inclusiveNs + durNs, s.exclusiveNs = s.exclusiveNs + durNs;
        if (durNs > s.maxNs) s.maxNs = durNs;
    }
    if (tDepth > 0) tChild[tDepth - 1] += durNs;
    if (mode() == PHX_PROFILE_TRACE) record(PHX_EV_SCOPE, name, startNs, durNs);
}

void frame(u64 frameNumber, u64 startNs, u64 durNs) {
    if (mode() != PHX_PROFILE_OFF) record(PHX_EV_FRAME, 0, startNs, durNs, frameNumber); // (also in counters mode: the frame history)
}

void attach(const PhxProfilerApi* m) {
    if (m && phxAbiAccepts(&m->header, PHX_VERSION_MAJOR(PHX_PROFILER_ABI_VERSION), sizeof(PhxProfilerApi))) {
        gMaster = m;
        gMode = reinterpret_cast<std::atomic<u32>*>(const_cast<u32*>(m->mode)); // (the kernel's mode word)
    } else {
        gMaster = nullptr;
        gMode = &gLocalMode;
    }
}


// ---------------------------------------------------------------- collection (master)

std::vector<ThreadInfo> threadsLocal() {
    Master& m = master();
    std::lock_guard l(m.mutex);
    std::vector<ThreadInfo> out;
    for (u32 i = 0; i < m.buffers.size(); ++i) out.push_back({i, m.buffers[i]->name, m.buffers[i]->role, m.buffers[i]->osThread, m.buffers[i]->alive != 0});
    return out;
}

std::vector<Stat> statsLocal() {
    Master& m = master();
    std::lock_guard l(m.mutex);
    std::vector<Stat> out;
    for (u32 id = 0; id < m.names.size(); ++id) {
        Stat s{m.names[id].empty() ? "(unnamed)" : m.names[id], 0, 0, 0, 0, 0};
        for (const PhxProfileBuffer* b : m.buffers) {
            const PhxProfileStat& t = b->stats[id];
            s.calls += u64(t.calls), s.inclusiveNs += u64(t.inclusiveNs), s.exclusiveNs += u64(t.exclusiveNs), s.maxNs = std::max<u64>(s.maxNs, u64(t.maxNs));
            s.cpuNs += u64(t.cpuNs);
        }
        if (s.calls) out.push_back(std::move(s));
    }
    std::ranges::sort(out, [](const Stat& a, const Stat& b) { return a.inclusiveNs > b.inclusiveNs; });
    return out;
}

void resetStatsLocal() {
    Master& m = master();
    std::lock_guard l(m.mutex);
    for (PhxProfileBuffer* b : m.buffers) std::memset(const_cast<PhxProfileStat*>(b->stats), 0, sizeof(PhxProfileStat) * PHX_PROFILE_MAX_NAMES); // (racy with the owner: a reset, not a measurement)
}

namespace {

// Copies buffer i's events since readAt into out (those newer than `since`), accounting events
// the writer overwrote before they were read. (Master lock held.)
void drainLocked(Master& m, u32 i, u64 since, std::vector<Master::Copied>* out, u64& dropped) {
    PhxProfileBuffer* b = m.buffers[i];
    const u64 w = loadAcquire(&b->written);
    u64 from = m.readAt[i];
    if (w - from > b->capacity) dropped += w - from - b->capacity, from = w - b->capacity;
    const std::size_t first = out ? out->size() : 0;
    for (u64 k = from; k < w; ++k) {
        const PhxProfileEvent& e = b->events[k & (b->capacity - 1)];
        if (out && e.t >= since) out->push_back({i, e});
    }
    // what the writer may have overwritten while we copied: drop it
    const u64 after = loadAcquire(&b->written);
    if (out && after - from > b->capacity) {
        const u64 torn = std::min<u64>(after - from - b->capacity, out->size() - first);
        out->erase(out->begin() + std::ptrdiff_t(first), out->begin() + std::ptrdiff_t(first + torn));
        dropped += torn;
    }
    m.readAt[i] = w;
}

// Each live thread's CPU utilisation since the last sample (% of one core), as "cpu.<thread>"
// counters: actual execution time, from the thread's CPU clock (Linux), not wall time.
void sampleCpu(Master& m) {
#if defined(__linux__)
    struct T {
        u64 os;
        i64 clock;
        std::string name;
    };
    std::vector<T> ts;
    {
        std::lock_guard l(m.mutex);
        for (const PhxProfileBuffer* b : m.buffers)
            if (b->alive && b->cpuClock != kNoCpuClock && std::ranges::none_of(ts, [&](const T& x) { return x.os == b->osThread; })) ts.push_back({b->osThread, b->cpuClock, b->name});
    }
    const u64 wall = now();
    for (const T& t : ts) {
        timespec v;
        if (clock_gettime(clockid_t(t.clock), &v) != 0) continue; // (ended meanwhile)
        const u64 cpu = u64(v.tv_sec) * 1000000000ull + u64(v.tv_nsec);
        std::pair<u64, u64> last;
        {
            std::lock_guard l(m.mutex);
            auto [it, fresh] = m.cpuLast.try_emplace(t.os, wall, cpu);
            last = it->second, it->second = {wall, cpu};
            if (fresh) continue;
        }
        if (wall > last.first) counter(intern(("cpu." + t.name).c_str()), i64((cpu - last.second) * 100 / (wall - last.first)));
    }
#else
    (void)m;
#endif
}

// The frames and counter samples written since the last look, into their own short histories.
// (Master lock held; at most 20 ms of events each time.)
void keepHistoryLocked(Master& m) {
    for (u32 i = 0; i < m.buffers.size(); ++i) {
        const PhxProfileBuffer* b = m.buffers[i];
        const u64 w = loadAcquire(&b->written);
        u64 from = m.historyAt[i];
        if (w - from > b->capacity) from = w - b->capacity;
        for (u64 k = from; k < w; ++k) {
            const PhxProfileEvent e = b->events[k & (b->capacity - 1)];
            if (e.type == PHX_EV_FRAME) m.frames.push_back({i, e});
            else if (e.type == PHX_EV_COUNTER) m.counters.push_back({i, e});
        }
        m.historyAt[i] = w;
    }
    while (m.frames.size() > Master::kFrames) m.frames.pop_front();
    while (m.counters.size() > Master::kCounters) m.counters.pop_front();
}

void collectorLoop() {
    Master& m = master();
    std::unique_lock l(m.mutex);
    while (!m.stopCollector) {
        m.cv.wait_for(l, std::chrono::milliseconds(20));
        keepHistoryLocked(m);
        if ((m.status.running || m.spikeMs > 0.0 || gLocalMode.load(std::memory_order_relaxed) == PHX_PROFILE_TRACE) && now() - m.lastSampleNs >= 50000000ull) {
            m.lastSampleNs = now();
            l.unlock(); // (samplers record and intern: both take the lock)
            sampleCpu(m);
            {
                std::lock_guard s(m.sampling);
                std::vector<std::pair<void (*)(void*), void*>> samplers;
                {
                    std::lock_guard g(m.mutex);
                    samplers = m.samplers;
                }
                for (const auto& [fn, user] : samplers) fn(user);
            }
            l.lock();
        }
        const u64 t = now();
        if (m.status.running) {
            for (u32 i = 0; i < m.buffers.size(); ++i) drainLocked(m, i, m.status.startNs, &m.capture, m.status.dropped);
            for (std::size_t k = m.status.events; k < m.capture.size(); ++k)
                if (m.capture[k].e.type == PHX_EV_FRAME) ++m.framesSeen;
            m.status.events = m.capture.size(), m.status.frames = m.framesSeen;
            const bool byFrames = m.frameTarget && m.framesSeen >= m.frameTarget, byTime = m.durationNs && t - m.status.startNs >= m.durationNs;
            if (byFrames) { // exactly N frames: cut at the end of the N-th
                std::vector<u64> ends;
                for (const auto& c : m.capture)
                    if (c.e.type == PHX_EV_FRAME) ends.push_back(c.e.t + c.e.dur);
                std::ranges::sort(ends);
                const u64 cut = ends[std::size_t(m.frameTarget - 1)];
                std::erase_if(m.capture, [&](const Master::Copied& c) { return c.e.t > cut || (c.e.type == PHX_EV_FRAME && c.e.t + c.e.dur > cut); });
                m.status.events = m.capture.size(), m.status.frames = m.framesSeen = m.frameTarget, m.status.endNs = cut;
                m.status.running = false, m.status.complete = true;
            } else if (byTime) {
                const u64 cut = m.status.startNs + m.durationNs;
                std::erase_if(m.capture, [&](const Master::Copied& c) { return c.e.t > cut; });
                m.status.events = m.capture.size(), m.status.endNs = cut;
                m.status.running = false, m.status.complete = true;
            }
        } else if (m.spikeMs > 0.0) {
            // armed: look at the frames since the last look for one over the threshold
            std::vector<Master::Copied> recent;
            u64 ignore = 0;
            for (u32 i = 0; i < m.buffers.size(); ++i) drainLocked(m, i, m.spikeScanAt, &recent, ignore);
            m.spikeScanAt = t;
            for (const auto& c : recent)
                if (c.e.type == PHX_EV_FRAME && double(c.e.dur) * 1e-6 > m.spikeMs) {
                    // the window before it, from what the rings still hold
                    m.capture.clear();
                    const u64 from = c.e.t + c.e.dur > m.spikeWindowNs ? c.e.t + c.e.dur - m.spikeWindowNs : 0;
                    for (u32 i = 0; i < m.buffers.size(); ++i) {
                        const PhxProfileBuffer* b = m.buffers[i];
                        const u64 w = loadAcquire(&b->written), lo = w > b->capacity ? w - b->capacity : 0;
                        for (u64 k = lo; k < w; ++k)
                            if (const PhxProfileEvent& e = b->events[k & (b->capacity - 1)]; e.t >= from && e.t <= c.e.t + c.e.dur) m.capture.push_back({i, e});
                    }
                    m.status = {};
                    m.status.complete = true, m.status.reason = std::format("spike ({:.1f} ms frame)", double(c.e.dur) * 1e-6);
                    m.status.startNs = from, m.status.endNs = c.e.t + c.e.dur, m.status.events = m.capture.size();
                    m.status.frames = u64(std::ranges::count_if(m.capture, [](const Master::Copied& x) { return x.e.type == PHX_EV_FRAME; }));
                    m.spikeMs = 0.0; // one capture per arming
                    break;
                }
        }
    }
}

void ensureCollector(Master& m) {
    if (!m.collectorStarted) { // (detached: joinable() says nothing afterwards)
        m.collectorStarted = true;
        m.collector = std::thread([] {
            setThreadName("phx-profiler", 4);
            collectorLoop();
        });
        m.collector.detach(); // (lives as long as the process: the master is never destroyed)
    }
}

} // namespace

void startCaptureLocal(u64 frames, u64 durationNs) {
    if (mode() != PHX_PROFILE_TRACE) setMode(PHX_PROFILE_TRACE);
    Master& m = master();
    std::lock_guard l(m.mutex);
    m.capture.clear();
    for (u32 i = 0; i < m.buffers.size(); ++i) m.readAt[i] = loadAcquire(&m.buffers[i]->written);
    m.status = {};
    m.status.running = true, m.status.startNs = now();
    m.status.reason = frames ? "frames" : durationNs ? "duration" : "manual";
    m.frameTarget = frames, m.durationNs = durationNs, m.framesSeen = 0;
    ensureCollector(m);
}

void stopCaptureLocal() {
    Master& m = master();
    std::lock_guard l(m.mutex);
    if (!m.status.running) return;
    for (u32 i = 0; i < m.buffers.size(); ++i) drainLocked(m, i, m.status.startNs, &m.capture, m.status.dropped);
    m.status.running = false, m.status.endNs = now(), m.status.events = m.capture.size();
    m.status.complete = m.frameTarget == 0 && m.durationNs == 0; // a frames / duration capture stopped early is incomplete
}

void addSampler(void (*fn)(void*), void* user) {
    Master& m = master();
    std::lock_guard l(m.mutex);
    m.samplers.emplace_back(fn, user);
}

void removeSampler(void (*fn)(void*), void* user) {
    Master& m = master();
    std::lock_guard s(m.sampling);
    std::lock_guard l(m.mutex);
    std::erase(m.samplers, std::pair<void (*)(void*), void*>{fn, user});
}

void armSpikeCapture(double spikeMs, u64 windowNs) {
    if (spikeMs > 0.0 && mode() != PHX_PROFILE_TRACE) setMode(PHX_PROFILE_TRACE);
    Master& m = master();
    std::lock_guard l(m.mutex);
    m.spikeMs = spikeMs, m.spikeWindowNs = windowNs ? windowNs : 1000000000ull, m.spikeScanAt = now();
    for (u32 i = 0; i < m.buffers.size(); ++i) m.readAt[i] = loadAcquire(&m.buffers[i]->written);
    if (spikeMs > 0.0) ensureCollector(m);
}

CaptureStatus captureStatusLocal() {
    Master& m = master();
    std::lock_guard l(m.mutex);
    return m.status;
}


std::vector<FrameMark> recentFramesLocal(std::size_t n) {
    Master& m = master();
    std::lock_guard l(m.mutex);
    keepHistoryLocked(m); // (up to now, not the collector's last look)
    std::vector<FrameMark> f;
    for (const Master::Copied& c : m.frames) f.push_back({c.e.arg, c.e.t, c.e.dur});
    std::ranges::sort(f, [](const FrameMark& a, const FrameMark& b) { return a.startNs < b.startNs; });
    if (f.size() > n) f.erase(f.begin(), f.end() - std::ptrdiff_t(n));
    return f;
}

std::vector<float> frameHistoryLocal() {
    std::vector<float> out;
    for (const FrameMark& f : recentFramesLocal(240)) out.push_back(float(double(f.durNs) * 1e-6));
    return out;
}

std::vector<EventView> counterHistoryLocal(u64 fromNs) {
    Master& m = master();
    std::lock_guard l(m.mutex);
    keepHistoryLocked(m);
    std::vector<EventView> out;
    for (const Master::Copied& c : m.counters)
        if (c.e.t >= fromNs) out.push_back({m.buffers[c.buffer]->osThread, c.e});
    std::ranges::sort(out, [](const EventView& a, const EventView& b) { return a.e.t < b.e.t; });
    return out;
}

std::vector<EventView> eventsLocal(u64 fromNs, u64 toNs) {
    Master& m = master();
    // the buffers under the lock, their rings read without it (they are read lock-free; a buffer
    // is never freed): the lock is what intern() and registration take
    std::vector<const PhxProfileBuffer*> buffers;
    {
        std::lock_guard l(m.mutex);
        buffers.assign(m.buffers.begin(), m.buffers.end());
    }
    std::vector<EventView> out;
    // A thread writes an event when it ends, so a ring is in order of end time (but for spans
    // charged afterwards, at most a frame or so late): walked from the newest back, it can stop
    // once events end well before the window, instead of copying the whole ring.
    constexpr u64 kLateNs = 2000000000ull;
    for (const PhxProfileBuffer* b : buffers) {
        const u64 w = loadAcquire(&b->written), lo = w > b->capacity ? w - b->capacity : 0;
        const std::size_t first = out.size();
        for (u64 k = w; k-- > lo;) {
            const PhxProfileEvent e = b->events[k & (b->capacity - 1)];
            if (e.t + e.dur + kLateNs < fromNs) break;
            if (e.t <= toNs && e.t + e.dur >= fromNs) out.push_back({b->osThread, e});
        }
        std::reverse(out.begin() + std::ptrdiff_t(first), out.end());
        if (loadAcquire(&b->written) - lo > b->capacity) // the writer lapped us meanwhile: the oldest may be torn
            std::erase_if(out, [&](const EventView& v) { return v.thread == b->osThread && v.e.t < fromNs; });
    }
    std::ranges::sort(out, [](const EventView& a, const EventView& b) { return a.e.t < b.e.t; });
    return out;
}

std::vector<std::string> namesLocal() {
    Master& m = master();
    std::lock_guard l(m.mutex);
    return m.names;
}

std::string exportChromeTraceLocal() {
    Master& m = master();
    std::vector<Master::Copied> events;
    CaptureStatus st;
    std::vector<std::string> names, threadNames;
    std::vector<u32> roles;
    std::vector<u64> osThreads;
    {
        std::lock_guard l(m.mutex);
        st = m.status;
        if (!m.capture.empty() || st.running || st.complete) events = m.capture;
        else // no capture: what the rings hold now
            for (u32 i = 0; i < m.buffers.size(); ++i) {
                const PhxProfileBuffer* b = m.buffers[i];
                const u64 w = loadAcquire(&b->written), lo = w > b->capacity ? w - b->capacity : 0;
                for (u64 k = lo; k < w; ++k) events.push_back({i, b->events[k & (b->capacity - 1)]});
            }
        names = m.names;
        for (const PhxProfileBuffer* b : m.buffers) threadNames.emplace_back(b->name), roles.push_back(b->role), osThreads.push_back(b->osThread);
    }
    // (serialisation from here on, without the lock)
    std::ranges::sort(events, [](const Master::Copied& a, const Master::Copied& b) { return a.e.t < b.e.t; });
    const u64 t0 = events.empty() ? 0 : events.front().e.t;
    auto nm = [&](u32 id) -> std::string {
        std::string s = id < names.size() ? names[id] : std::format("#{}", id);
        std::string o;
        for (const char c : s) o += c == '"' || c == '\\' ? std::string("\\") + c : std::string(1, c);
        return o;
    };
    auto us = [&](u64 t) { return double(t - std::min(t, t0)) * 1e-3; };
    static constexpr const char* levels[] = {"critical", "near", "view", "ahead", "far", "idle"};
    constexpr u64 kGpuTid = 1, kGpuUploadTid = 2; // (pids 1 and 2 are init and kthreadd: never threads of ours)
    std::string j = R"({"displayTimeUnit":"ms","traceEvents":[)";
    j += std::format(R"j({{"ph":"M","pid":1,"name":"process_name","args":{{"name":"PHX runtime"}}}})j");
    // one track per OS thread (a module's copy of the recording code and the kernel's each keep a
    // ring for the same thread: both land on its track)
    for (u32 i = 0; i < threadNames.size(); ++i) {
        bool seen = false;
        for (u32 k = 0; k < i; ++k) seen |= osThreads[k] == osThreads[i];
        if (!seen)
            j += std::format(R"j(,{{"ph":"M","pid":1,"tid":{},"name":"thread_name","args":{{"name":"{} ({})"}}}})j", osThreads[i], threadNames[i], phx::jobs::threadRoleName(u32(roles[i])));
    }
    j += std::format(R"j(,{{"ph":"M","pid":1,"tid":{},"name":"thread_name","args":{{"name":"GPU queue"}}}})j", kGpuTid);
    j += std::format(R"j(,{{"ph":"M","pid":1,"tid":{},"name":"thread_name","args":{{"name":"GPU uploads"}}}})j", kGpuUploadTid);
    for (const auto& [bi, e] : events) {
        const u64 tid = osThreads[bi];
        switch (e.type) {
        case PHX_EV_SCOPE:
            if (e.arg2) j += std::format(R"j(,{{"ph":"X","pid":1,"tid":{},"name":"{}","ts":{:.3f},"dur":{:.3f},"args":{{"cpuUs":{:.3f}}}}})j", tid, nm(e.name), us(e.t), double(e.dur) * 1e-3,
                                         double(e.arg2) * 1e-3);
            else j += std::format(R"j(,{{"ph":"X","pid":1,"tid":{},"name":"{}","ts":{:.3f},"dur":{:.3f}}})j", tid, nm(e.name), us(e.t), double(e.dur) * 1e-3);
            break;
        case PHX_EV_INSTANT: j += std::format(R"j(,{{"ph":"i","s":"t","pid":1,"tid":{},"name":"{}","ts":{:.3f},"args":{{"arg":{}}}}})j", tid, nm(e.name), us(e.t), e.arg); break;
        case PHX_EV_COUNTER: j += std::format(R"j(,{{"ph":"C","pid":1,"name":"{}","ts":{:.3f},"args":{{"value":{}}}}})j", nm(e.name), us(e.t), i64(e.arg)); break;
        case PHX_EV_FRAME:
            j += std::format(R"j(,{{"ph":"X","pid":1,"tid":{},"cat":"frame","name":"frame {}","ts":{:.3f},"dur":{:.3f}}})j", tid, e.arg, us(e.t), double(e.dur) * 1e-3);
            j += std::format(R"j(,{{"ph":"C","pid":1,"name":"frame ms","ts":{:.3f},"args":{{"ms":{:.3f}}}}})j", us(e.t), double(e.dur) * 1e-6);
            break;
        case PHX_EV_TICK: j += std::format(R"j(,{{"ph":"i","s":"t","pid":1,"tid":{},"cat":"tick","name":"tick {}","ts":{:.3f}}})j", tid, e.arg, us(e.t)); break;
        case PHX_EV_JOB_SUBMIT:
            j += std::format(R"j(,{{"ph":"i","s":"t","pid":1,"tid":{},"cat":"job","name":"submit {}","ts":{:.3f}}})j", tid, levels[std::min<u32>(e.name, 5)], us(e.t));
            j += std::format(R"j(,{{"ph":"s","pid":1,"tid":{},"cat":"job","name":"job","id":{},"ts":{:.3f}}})j", tid, e.arg, us(e.t));
            break;
        case PHX_EV_JOB_RUN:
            j += std::format(R"j(,{{"ph":"f","bp":"e","pid":1,"tid":{},"cat":"job","name":"job","id":{},"ts":{:.3f}}})j", tid, e.arg, us(e.t));
            j += std::format(R"j(,{{"ph":"X","pid":1,"tid":{},"cat":"job","name":"job {}","ts":{:.3f},"dur":{:.3f},"args":{{"queueWaitUs":{:.1f},"id":{}}}}})j", tid,
                             levels[std::min<u32>(e.name, 5)], us(e.t), double(e.dur) * 1e-3, double(e.arg2) * 1e-3, e.arg);
            break;
        case PHX_EV_WAIT:
            j += std::format(R"j(,{{"ph":"X","pid":1,"tid":{},"cat":"wait","name":"wait {}","ts":{:.3f},"dur":{:.3f}}})j", tid, nm(e.name), us(e.t), double(e.dur) * 1e-3);
            if (e.arg) // a job counter: the arrow from where it reached zero to the end of this wait
                j += std::format(R"j(,{{"ph":"f","bp":"e","pid":1,"tid":{},"cat":"dependency","name":"counter","id":{},"ts":{:.3f}}})j", tid, e.arg | (1ull << 53),
                                 us(e.t + e.dur));
            break;
        case PHX_EV_JOB_EXEC:
            j += std::format(R"j(,{{"ph":"X","pid":1,"tid":{},"cat":"jobsys","name":"job p{}","ts":{:.3f},"dur":{:.3f},"args":{{"counter":"{:#x}"}}}})j", tid, e.arg2, us(e.t),
                             double(e.dur) * 1e-3, e.arg);
            break;
        case PHX_EV_COUNTER_DONE:
            j += std::format(R"j(,{{"ph":"i","s":"t","pid":1,"tid":{},"cat":"dependency","name":"counter done","ts":{:.3f},"args":{{"counter":"{:#x}"}}}})j", tid, us(e.t), e.arg);
            j += std::format(R"j(,{{"ph":"s","pid":1,"tid":{},"cat":"dependency","name":"counter","id":{},"ts":{:.3f}}})j", tid, e.arg | (1ull << 53), us(e.t));
            break;
        case PHX_EV_JOB_AFTER:
            j += std::format(R"j(,{{"ph":"i","s":"t","pid":1,"tid":{},"cat":"dependency","name":"submit after","ts":{:.3f},"args":{{"counter":"{:#x}"}}}})j", tid, us(e.t), e.arg);
            break;
        case PHX_EV_LOCK:
            j += std::format(R"j(,{{"ph":"X","pid":1,"tid":{},"cat":"lock","name":"lock {}","ts":{:.3f},"dur":{:.3f}}})j", tid, nm(e.name), us(e.t), double(e.dur) * 1e-3);
            break;
        case PHX_EV_IPC_SEND:
            j += std::format(R"j(,{{"ph":"i","s":"t","pid":1,"tid":{},"cat":"ipc","name":"send {}","ts":{:.3f},"args":{{"depth":{}}}}})j", tid, nm(e.name), us(e.t), e.arg2);
            if (e.arg) j += std::format(R"j(,{{"ph":"s","pid":1,"tid":{},"cat":"ipc","name":"msg","id":{},"ts":{:.3f}}})j", tid, e.arg | (1ull << 52), us(e.t));
            break;
        case PHX_EV_IPC_RECEIVE:
            if (e.arg) j += std::format(R"j(,{{"ph":"f","bp":"e","pid":1,"tid":{},"cat":"ipc","name":"msg","id":{},"ts":{:.3f}}})j", tid, e.arg | (1ull << 52), us(e.t));
            j += std::format(R"j(,{{"ph":"i","s":"t","pid":1,"tid":{},"cat":"ipc","name":"receive {}","ts":{:.3f},"args":{{"latencyUs":{:.1f}}}}})j", tid, nm(e.name), us(e.t),
                             double(e.arg2) * 1e-3);
            break;
        case PHX_EV_ALLOC:
        case PHX_EV_FREE:
            j += std::format(R"j(,{{"ph":"i","s":"t","pid":1,"tid":{},"cat":"memory","name":"{} {}","ts":{:.3f},"args":{{"bytes":{},"address":"{:#x}"}}}})j", tid,
                             e.type == PHX_EV_ALLOC ? "alloc" : "free", nm(e.name), us(e.t), e.arg, e.arg2);
            break;
        case PHX_EV_GC:
            j += std::format(R"j(,{{"ph":"X","pid":1,"tid":{},"cat":"gc","name":"gc {}","ts":{:.3f},"dur":{:.3f},"args":{{"objects":{}}}}})j", tid, nm(e.name), us(e.t),
                             double(e.dur) * 1e-3, e.arg);
            break;
        case PHX_EV_GPU:
            j += std::format(R"j(,{{"ph":"X","pid":1,"tid":{},"cat":"gpu","name":"{}","ts":{:.3f},"dur":{:.3f},"args":{{"frame":{}}}}})j", e.arg2 == 1 ? kGpuUploadTid : kGpuTid, nm(e.name),
                             us(e.t), double(e.dur) * 1e-3, e.arg);
            break;
        default: break;
        }
    }
    j += std::format(R"j(],"otherData":{{"capture":"{}","complete":{},"running":{},"events":{},"droppedEvents":{},"durationMs":{:.3f}}}}})j", st.reason.empty() ? "rings" : st.reason,
                     st.complete ? "true" : "false", st.running ? "true" : "false", events.size(), st.dropped,
                     st.endNs > st.startNs ? double(st.endNs - st.startNs) * 1e-6 : 0.0);
    return j;
}


// ---------------------------------------------------------------- the ABI table and forwarding

namespace {

u64 PHX_CALL copyEventsAbi(u64 from, u64 to, PhxProfileEventView* out, u64 cap) {
    const auto v = eventsLocal(from, to);
    for (u64 i = 0; i < std::min<u64>(cap, v.size()); ++i) out[i] = {v[i].thread, v[i].e};
    return v.size();
}
u64 PHX_CALL copyFramesAbi(PhxProfileEventView* out, u64 cap) {
    const auto f = recentFramesLocal(std::size_t(cap));
    for (std::size_t i = 0; i < f.size(); ++i) out[i] = {0, PhxProfileEvent{}}, out[i].event.type = PHX_EV_FRAME, out[i].event.t = f[i].startNs,
                                               out[i].event.dur = f[i].durNs, out[i].event.arg = f[i].number;
    return f.size();
}
u64 PHX_CALL copyCountersAbi(u64 from, PhxProfileEventView* out, u64 cap) {
    const auto v = counterHistoryLocal(from);
    const std::size_t skip = v.size() > cap ? v.size() - std::size_t(cap) : 0; // (the newest)
    for (std::size_t i = skip; i < v.size(); ++i) out[i - skip] = {v[i].thread, v[i].e};
    return v.size();
}
u64 PHX_CALL copyStatsAbi(PhxProfileStatView* out, u64 cap) {
    // (by id: the reader resolves names with nameOf)
    Master& m = master();
    std::lock_guard l(m.mutex);
    u64 n = 0;
    for (u32 id = 0; id < m.names.size(); ++id) {
        PhxProfileStatView s{id, 0, 0, 0, 0, 0, 0};
        for (const PhxProfileBuffer* b : m.buffers) {
            const PhxProfileStat& t = b->stats[id];
            s.calls += u64(t.calls), s.inclusiveNs += u64(t.inclusiveNs), s.exclusiveNs += u64(t.exclusiveNs), s.maxNs = std::max<u64>(s.maxNs, u64(t.maxNs));
            s.cpuNs += u64(t.cpuNs);
        }
        if (!s.calls) continue;
        if (n < cap) out[n] = s;
        ++n;
    }
    return n;
}
u64 PHX_CALL copyThreadsAbi(PhxProfileThreadView* out, u64 cap) {
    const auto t = threadsLocal();
    for (u64 i = 0; i < std::min<u64>(cap, t.size()); ++i) {
        out[i] = {t[i].osThread, t[i].role, t[i].alive ? 1u : 0u, {}};
        std::snprintf(out[i].name, sizeof out[i].name, "%s", t[i].name.c_str());
    }
    return t.size();
}
u32 PHX_CALL nameOfAbi(u32 id, char* buffer, u32 cap) { // ~0: no such id
    std::string n;
    {
        Master& m = master();
        std::lock_guard l(m.mutex);
        if (id >= m.names.size()) return ~0u;
        n = m.names[id];
    }
    if (buffer && cap) std::snprintf(buffer, cap, "%s", n.c_str());
    return u32(n.size());
}
void PHX_CALL startCaptureAbi(u64 frames, u64 durationNs) { startCaptureLocal(frames, durationNs); }
void PHX_CALL stopCaptureAbi() { stopCaptureLocal(); }
void PHX_CALL captureStatusAbi(PhxProfileCaptureView* out) {
    const CaptureStatus c = captureStatusLocal();
    *out = {c.running ? 1u : 0u, c.complete ? 1u : 0u, c.events, c.dropped, c.startNs, c.endNs, c.frames, {}};
    std::snprintf(out->reason, sizeof out->reason, "%s", c.reason.c_str());
}
u64 PHX_CALL exportTraceAbi(char* buffer, u64 cap) {
    const std::string j = exportChromeTraceLocal();
    if (buffer && cap >= j.size()) std::memcpy(buffer, j.data(), j.size());
    return j.size();
}
void PHX_CALL resetStatsAbi() { resetStatsLocal(); }

const PhxProfilerApi kApi = {{PHX_PROFILER_ABI_VERSION, sizeof(PhxProfilerApi)},
                             reinterpret_cast<volatile u32*>(&gLocalMode),
                             internLocal,
                             registerBufferLocal,
                             unregisterBufferLocal,
                             setModeLocal,
                             copyEventsAbi,
                             copyStatsAbi,
                             copyThreadsAbi,
                             nameOfAbi,
                             startCaptureAbi,
                             stopCaptureAbi,
                             captureStatusAbi,
                             exportTraceAbi,
                             resetStatsAbi,
                             copyFramesAbi,
                             copyCountersAbi};

} // namespace

const PhxProfilerApi* api() { return &kApi; }

// A module's copy reads the kernel's collection (its own is empty once attached).
std::vector<ThreadInfo> threads() {
    if (!gMaster) return threadsLocal();
    std::vector<PhxProfileThreadView> v(gMaster->copyThreads(nullptr, 0) + 16);
    v.resize(std::min<std::size_t>(v.size(), gMaster->copyThreads(v.data(), v.size())));
    std::vector<ThreadInfo> out;
    for (u32 i = 0; i < v.size(); ++i) out.push_back({i, v[i].name, v[i].role, v[i].osThread, v[i].alive != 0});
    return out;
}
std::vector<Stat> stats() {
    if (!gMaster) return statsLocal();
    std::vector<PhxProfileStatView> v(gMaster->copyStats(nullptr, 0) + 64);
    v.resize(std::min<std::size_t>(v.size(), gMaster->copyStats(v.data(), v.size())));
    const auto n = names();
    std::vector<Stat> out;
    for (const auto& s : v) out.push_back({s.name < n.size() && !n[s.name].empty() ? n[s.name] : "(unnamed)", s.calls, s.inclusiveNs, s.exclusiveNs, s.maxNs, s.cpuNs});
    std::ranges::sort(out, [](const Stat& a, const Stat& b) { return a.inclusiveNs > b.inclusiveNs; });
    return out;
}
void resetStats() { gMaster ? gMaster->resetStats() : resetStatsLocal(); }
void startCapture(u64 frames, u64 durationNs) { gMaster ? gMaster->startCapture(frames, durationNs) : startCaptureLocal(frames, durationNs); }
void stopCapture() { gMaster ? gMaster->stopCapture() : stopCaptureLocal(); }
CaptureStatus captureStatus() {
    if (!gMaster) return captureStatusLocal();
    PhxProfileCaptureView v{};
    gMaster->captureStatus(&v);
    return {v.running != 0, v.complete != 0, v.events, v.dropped, v.startNs, v.endNs, v.frames, v.reason};
}
std::vector<EventView> events(u64 fromNs, u64 toNs) {
    if (!gMaster) return eventsLocal(fromNs, toNs);
    // one copy when the guess holds (asking for the count first walked the rings twice)
    static thread_local std::size_t guess = 4096;
    std::vector<PhxProfileEventView> v(guess);
    for (;;) {
        const u64 total = gMaster->copyEvents(fromNs, toNs, v.data(), v.size());
        if (total <= v.size()) {
            v.resize(std::size_t(total));
            break;
        }
        v.resize(std::size_t(total) + 1024);
    }
    guess = std::max<std::size_t>(4096, v.size() + v.size() / 4);
    std::vector<EventView> out;
    out.reserve(v.size());
    for (const auto& e : v) out.push_back({e.thread, e.event});
    return out;
}
std::vector<FrameMark> recentFrames(std::size_t n) {
    if (!gMaster) return recentFramesLocal(n);
    if (PHX_ABI_HAS(gMaster, PhxProfilerApi, copyFrames)) {
        std::vector<PhxProfileEventView> v(n);
        v.resize(std::min<std::size_t>(n, gMaster->copyFrames(v.data(), n)));
        std::vector<FrameMark> f;
        for (const auto& e : v) f.push_back({e.event.arg, e.event.t, e.event.dur});
        return f;
    }
    std::vector<FrameMark> f;
    for (const EventView& v : events(0, ~0ull))
        if (v.e.type == PHX_EV_FRAME) f.push_back({v.e.arg, v.e.t, v.e.dur});
    if (f.size() > n) f.erase(f.begin(), f.end() - std::ptrdiff_t(n));
    return f;
}
std::vector<float> frameHistory() {
    if (!gMaster) return frameHistoryLocal();
    std::vector<float> out;
    for (const FrameMark& f : recentFrames(240)) out.push_back(float(double(f.durNs) * 1e-6));
    return out;
}
std::vector<EventView> counterHistory(u64 fromNs) {
    if (!gMaster) return counterHistoryLocal(fromNs);
    std::vector<EventView> out;
    if (!PHX_ABI_HAS(gMaster, PhxProfilerApi, copyCounters)) { // (an older kernel: from the rings)
        for (const EventView& v : events(fromNs, ~0ull))
            if (v.e.type == PHX_EV_COUNTER) out.push_back(v);
        return out;
    }
    static thread_local std::size_t guess = 4096; // (one copy when it holds)
    std::vector<PhxProfileEventView> v(guess);
    for (;;) {
        const u64 total = gMaster->copyCounters(fromNs, v.data(), v.size());
        if (total <= v.size()) {
            v.resize(std::size_t(total));
            break;
        }
        v.resize(std::size_t(total) + 1024);
    }
    guess = std::max<std::size_t>(4096, v.size() + v.size() / 4);
    for (const auto& e : v) out.push_back({e.thread, e.event});
    return out;
}
std::vector<std::string> names() {
    if (!gMaster) return namesLocal();
    // names never change once given and ids are dense: only the new ones are asked for
    static std::mutex cacheMutex;
    static std::vector<std::string> cache;
    std::lock_guard l(cacheMutex);
    char b[256];
    for (u32 id = u32(cache.size());; ++id) { // (the first unknown id ends the list)
        if (gMaster->nameOf(id, b, sizeof b) == ~0u) break;
        cache.emplace_back(b);
    }
    return cache;
}
std::string exportChromeTrace() {
    if (!gMaster) return exportChromeTraceLocal();
    std::string j(gMaster->exportTrace(nullptr, 0), '\0');
    j.resize(std::size_t(gMaster->exportTrace(j.data(), j.size())));
    return j;
}

} // namespace phx::profile
