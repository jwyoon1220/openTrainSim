// The unified profiler's contracts (docs/engine-kernel.md "프로파일러"): timestamps, nested scopes
// (inclusive / exclusive), many threads recording at once, ring overflow accounting, ordering and
// correlation (jobs, IPC), threads ending, captures (manual, frames, duration), a valid Chrome
// Trace export, the modes (off records nothing, macros compiled out), all headless; then the cost
// of one scope in each mode, printed (measured on this machine, not promised).
#include "phx/kernel/Gc.hpp"
#include "phx/jobs/JobSystem.hpp"
#include "phx/kernel/Ipc.hpp"
#include "phx/kernel/Memory.hpp"
#include "phx/kernel/Scheduler.hpp"
#include "phx/profile/Profiler.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace phx;
namespace prof = phx::profile;

int profilerDisabledTU();
PHX_EXTERN_C PhxResult PHX_CALL phxOsalStaticQuery(uint32_t requestedMajor, const PhxOsalApi** out); // ProfilerDisabledTU.cpp: PHX_PROFILE_ENABLED=0

namespace {
int failures = 0;
#define CHECK(...)                                                                                     \
    do {                                                                                               \
        if (!(__VA_ARGS__)) ++failures, std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
    } while (0)

void spin(u64 ns) {
    const u64 until = prof::now() + ns;
    while (prof::now() < until) {
    }
}

// events of this thread recorded since `from`
std::vector<PhxProfileEvent> mine(u64 from) {
    std::vector<PhxProfileEvent> out;
    const u64 me = prof::thread() ? prof::thread()->osThread : 0;
    for (const auto& v : prof::events(from, ~0ull))
        if (v.thread == me) out.push_back(v.e);
    return out;
}

const prof::Stat* find(const std::vector<prof::Stat>& s, const std::string& n) {
    for (const auto& x : s)
        if (x.name == n) return &x;
    return nullptr;
}

// A small strict JSON checker (objects, arrays, strings, numbers, true / false / null).
struct JsonCheck {
    const std::string& s;
    std::size_t i = 0;
    void ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) ++i;
    }
    bool lit(const char* l) {
        const std::size_t n = std::char_traits<char>::length(l);
        if (s.compare(i, n, l) != 0) return false;
        return i += n, true;
    }
    bool str() {
        if (s[i] != '"') return false;
        for (++i; i < s.size(); ++i) {
            if (s[i] == '\\') ++i;
            else if (s[i] == '"') return ++i, true;
            else if (u8(s[i]) < 0x20) return false;
        }
        return false;
    }
    bool num() {
        const std::size_t b = i;
        if (s[i] == '-') ++i;
        while (i < s.size() && (std::isdigit(u8(s[i])) || s[i] == '.' || s[i] == 'e' || s[i] == 'E' || s[i] == '+' || s[i] == '-')) ++i;
        return i > b;
    }
    bool value() {
        ws();
        if (i >= s.size()) return false;
        bool ok = false;
        if (s[i] == '{') {
            ++i, ws();
            if (s[i] == '}') return ++i, true;
            for (;;) {
                ws();
                if (!str()) return false;
                ws();
                if (s[i++] != ':' || !value()) return false;
                ws();
                if (s[i] == ',') {
                    ++i;
                    continue;
                }
                return s[i++] == '}';
            }
        } else if (s[i] == '[') {
            ++i, ws();
            if (s[i] == ']') return ++i, true;
            for (;;) {
                if (!value()) return false;
                ws();
                if (s[i] == ',') {
                    ++i;
                    continue;
                }
                return s[i++] == ']';
            }
        } else if (s[i] == '"') ok = str();
        else if (s[i] == 't') ok = lit("true");
        else if (s[i] == 'f') ok = lit("false");
        else if (s[i] == 'n') ok = lit("null");
        else ok = num();
        return ok;
    }
    bool valid() { return value() && (ws(), i == s.size()); }
};

void modeOff() {
    prof::setMode(PHX_PROFILE_OFF);
    const u64 t0 = prof::now();
    {
        PHX_PROFILE_SCOPE("off.scope");
        prof::instant(PHX_PROFILE_NAME("off.instant"));
    }
    CHECK(find(prof::stats(), "off.scope") == nullptr); // nothing counted
    CHECK(mine(t0).empty());
    // compiled out: the macros of a PHX_PROFILE_ENABLED=0 unit record nothing even in trace mode
    prof::setMode(PHX_PROFILE_TRACE);
    const u64 t1 = prof::now();
    CHECK(profilerDisabledTU() == 42);
    CHECK(find(prof::stats(), "disabled.scope") == nullptr);
    for (const auto& e : mine(t1)) CHECK(e.type != PHX_EV_SCOPE);
    prof::setMode(PHX_PROFILE_OFF);
}

void timestamps() {
    prof::setMode(PHX_PROFILE_TRACE);
    u64 last = prof::now();
    for (int i = 0; i < 100000; ++i) {
        const u64 t = prof::now();
        CHECK(t >= last);
        last = t;
    }
    const u64 t0 = prof::now();
    {
        PHX_PROFILE_SCOPE("ts.sleep");
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    const u64 t1 = prof::now();
    bool found = false;
    for (const auto& e : mine(t0))
        if (e.type == PHX_EV_SCOPE && prof::nameOf(e.name) == "ts.sleep") {
            found = true;
            CHECK(e.t >= t0 && e.t + e.dur <= t1);
            CHECK(e.dur >= 3000000ull); // slept 3 ms: wall-clock time, sleeping included
        }
    CHECK(found);
}

void nested() {
    prof::setMode(PHX_PROFILE_COUNTERS);
    for (int i = 0; i < 10; ++i) {
        PHX_PROFILE_SCOPE("nest.outer");
        spin(200000);
        {
            PHX_PROFILE_SCOPE("nest.inner");
            spin(300000);
        }
        {
            PHX_PROFILE_SCOPE("nest.inner");
            spin(300000);
        }
    }
    const auto s = prof::stats();
    const prof::Stat *o = find(s, "nest.outer"), *in = find(s, "nest.inner");
    CHECK(o && in);
    if (o && in) {
        CHECK(o->calls == 10 && in->calls == 20);
        CHECK(o->inclusiveNs >= in->inclusiveNs + 10 * 200000ull);
        // exclusive = inclusive minus the children (to within the bookkeeping between them)
        const i64 diff = i64(o->exclusiveNs) - i64(o->inclusiveNs - in->inclusiveNs);
        CHECK(diff > -1000 && diff < 1000);
        // A descheduled outer scope can legitimately take longer. Its upper
        // bound excludes at least the work done by both children on every call.
        CHECK(o->exclusiveNs >= 10 * 200000ull);
        CHECK(o->exclusiveNs + 20 * 300000ull <= o->inclusiveNs);
        CHECK(in->exclusiveNs == in->inclusiveNs); // a leaf
        CHECK(o->maxNs >= 800000ull);
    }
    // trace: depth and containment
    prof::setMode(PHX_PROFILE_TRACE);
    const u64 t0 = prof::now();
    {
        PHX_PROFILE_SCOPE("depth.0");
        PHX_PROFILE_SCOPE("depth.1");
        { PHX_PROFILE_SCOPE("depth.2"); }
    }
    std::map<std::string, PhxProfileEvent> by;
    for (const auto& e : mine(t0))
        if (e.type == PHX_EV_SCOPE) by[prof::nameOf(e.name)] = e;
    CHECK(by.count("depth.0") && by.count("depth.1") && by.count("depth.2"));
    CHECK(by["depth.0"].depth == 0 && by["depth.1"].depth == 1 && by["depth.2"].depth == 2);
    CHECK(by["depth.2"].t >= by["depth.1"].t && by["depth.2"].t + by["depth.2"].dur <= by["depth.1"].t + by["depth.1"].dur);
    CHECK(by["depth.1"].t >= by["depth.0"].t && by["depth.1"].t + by["depth.1"].dur <= by["depth.0"].t + by["depth.0"].dur);
}

void threadsAndEnd() {
    prof::setMode(PHX_PROFILE_TRACE);
    prof::resetStats();
    constexpr int kThreads = 8, kScopes = 10000;
    const u64 t0 = prof::now();
    std::vector<std::thread> ts;
    std::atomic<int> ready{0};
    for (int t = 0; t < kThreads; ++t)
        ts.emplace_back([t, &ready] {
            prof::setThreadName(("mt " + std::to_string(t)).c_str(), 3);
            ready.fetch_add(1);
            while (ready.load() < kThreads) std::this_thread::yield();
            for (int i = 0; i < kScopes; ++i) {
                PHX_PROFILE_SCOPE("mt.scope");
            }
        });
    for (auto& t : ts) t.join();
    const auto snapshot = prof::stats();
    const prof::Stat* s = find(snapshot, "mt.scope");
    CHECK(s && s->calls == u64(kThreads) * kScopes); // nothing lost between threads
    // every thread: its own ring, its events in time order, and it is reported ended
    std::map<u64, std::vector<PhxProfileEvent>> per;
    for (const auto& v : prof::events(t0, ~0ull))
        if (v.e.type == PHX_EV_SCOPE && prof::nameOf(v.e.name) == "mt.scope") per[v.thread].push_back(v.e);
    CHECK(per.size() == kThreads);
    for (auto& [tid, ev] : per) {
        CHECK(ev.size() == kScopes);
        for (std::size_t i = 1; i < ev.size(); ++i) CHECK(ev[i].t >= ev[i - 1].t + ev[i - 1].dur);
    }
    int ended = 0;
    for (const auto& t : prof::threads())
        if (t.name.starts_with("mt ")) {
            ended += !t.alive;
            CHECK(t.role == 3);
        }
    CHECK(ended == kThreads);
}

void overflow() {
    // a thread with a small ring writing faster than a capture drains it: the loss is counted
    prof::setMode(PHX_PROFILE_TRACE);
    setenv("PHX_PROFILE_EVENTS", "1024", 1);
    prof::startCapture(0, 0);
    std::thread([] {
        prof::setThreadName("overflow", 0);
        for (int i = 0; i < 20000; ++i) prof::instant(PHX_PROFILE_NAME("overflow.event"), u64(i));
    }).join();
    unsetenv("PHX_PROFILE_EVENTS");
    prof::stopCapture();
    const auto c = prof::captureStatus();
    CHECK(c.dropped > 0);
    CHECK(c.complete); // (a manual capture stopped by hand is complete; its losses are in `dropped`)
    // what was kept is the newest, in order
    const std::string j = prof::exportChromeTrace();
    CHECK(j.find("\"droppedEvents\":0") == std::string::npos);
    std::printf("overflow: 20000 events into a 1024-event ring: %llu kept in the capture, %llu dropped (counted)\n", (unsigned long long)c.events,
                (unsigned long long)c.dropped);
}

void correlation() {
    prof::setMode(PHX_PROFILE_TRACE);
    const u64 t0 = prof::now();
    {
        kernel::Scheduler sched({.workers = 2});
        for (int i = 0; i < 50; ++i) sched.submit([] { spin(20000); }, kernel::Level::Near);
        sched.waitIdle();
    } // (the scheduler goes away while tracing: shutdown under the profiler)
    std::map<u64, PhxProfileEvent> submit, run;
    for (const auto& v : prof::events(t0, ~0ull)) {
        if (v.e.type == PHX_EV_JOB_SUBMIT) submit[v.e.arg] = v.e;
        if (v.e.type == PHX_EV_JOB_RUN) run[v.e.arg] = v.e;
    }
    CHECK(submit.size() == 50 && run.size() == 50);
    for (const auto& [id, s] : submit) {
        CHECK(run.count(id) == 1);
        if (!run.count(id)) continue;
        const auto& r = run[id];
        CHECK(r.t >= s.t);                 // run after submit
        CHECK(r.arg2 == r.t - s.t);        // the queue wait is the gap
        CHECK(r.name == s.name && r.name == 1); // the level (Near)
        CHECK(r.dur >= 20000);
    }
    // IPC: a message's send and receive carry the same flow id; latency is the gap
    kernel::Ipc& ipc = kernel::Ipc::get();
    HPort p{};
    CHECK(ipc.createPort("profiler.test", 8, &p) == PHX_OK);
    const u64 t1 = prof::now();
    kernel::Message m;
    m.type = 7;
    CHECK(ipc.send(p, m) == PHX_OK);
    std::thread([&] {
        kernel::Message got;
        CHECK(ipc.port(p)->receive(got, 1000000000ull) == PHX_OK);
    }).join();
    PhxProfileEvent snd{}, rcv{};
    for (const auto& v : prof::events(t1, ~0ull)) {
        if (v.e.type == PHX_EV_IPC_SEND) snd = v.e;
        if (v.e.type == PHX_EV_IPC_RECEIVE) rcv = v.e;
    }
    CHECK(snd.arg != 0 && snd.arg == rcv.arg);
    CHECK(rcv.t >= snd.t && rcv.arg2 > 0);
    CHECK(prof::nameOf(snd.name) == "profiler.test" && snd.arg2 == 1); // port, queue depth
    ipc.closePort(p);
}

void captures() {
    prof::setMode(PHX_PROFILE_TRACE);
    // frames: exactly N, even though the collector looks only every 20 ms
    prof::startCapture(10, 0);
    for (u64 f = 0; f < 40; ++f) {
        const u64 s = prof::now();
        spin(1000000);
        prof::frame(f, s, prof::now() - s);
    }
    for (int i = 0; i < 100 && prof::captureStatus().running; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    auto c = prof::captureStatus();
    CHECK(!c.running && c.complete && c.frames == 10 && c.reason == "frames");
    // duration
    prof::startCapture(0, 50000000ull);
    for (int i = 0; i < 100 && prof::captureStatus().running; ++i) {
        PHX_PROFILE_SCOPE("capture.work");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    c = prof::captureStatus();
    CHECK(!c.running && c.complete && c.reason == "duration" && c.endNs - c.startNs == 50000000ull);
    // a frames capture stopped early is reported incomplete
    prof::startCapture(1000, 0);
    prof::stopCapture();
    c = prof::captureStatus();
    CHECK(!c.running && !c.complete);
    const std::string j = prof::exportChromeTrace();
    CHECK(j.find("\"complete\":false") != std::string::npos);
    // manual: everything between start and stop, nothing before
    { PHX_PROFILE_SCOPE("capture.before"); }
    prof::startCapture(0, 0);
    { PHX_PROFILE_SCOPE("capture.inside"); }
    prof::stopCapture();
    const std::string m = prof::exportChromeTrace();
    CHECK(m.find("capture.inside") != std::string::npos && m.find("capture.before") == std::string::npos);
}

void exportValid() {
    prof::setMode(PHX_PROFILE_TRACE);
    prof::startCapture(0, 0);
    {
        PHX_PROFILE_SCOPE("export \"quoted\" \\ name"); // escaped in the JSON
        prof::counter(PHX_PROFILE_NAME("export.counter"), -5);
        prof::instant(PHX_PROFILE_NAME("export.instant"), 3);
        prof::tick(99);
        prof::gpu(PHX_PROFILE_NAME("export.gpu"), prof::now(), 1000, 1);
        PHX_PROFILE_WAIT("export.wait");
    }
    prof::frame(1, prof::now() - 1000, 1000);
    prof::stopCapture();
    const std::string j = prof::exportChromeTrace();
    JsonCheck check{j};
    CHECK(check.valid());
    CHECK(j.starts_with("{\"displayTimeUnit\":\"ms\",\"traceEvents\":["));
    for (const char* needle : {"\"ph\":\"X\"", "\"ph\":\"C\"", "\"ph\":\"i\"", "\"cat\":\"gpu\"", "\"cat\":\"wait\"", "\"cat\":\"frame\"", "\"thread_name\"", "\"droppedEvents\":0"})
        CHECK(j.find(needle) != std::string::npos);
    CHECK(j.find("export \\\"quoted\\\" \\\\ name") != std::string::npos);
    // every kind of event the scheduler and IPC write is valid too (the correlation test's are in the rings)
    prof::startCapture(0, 0);
    {
        kernel::Scheduler sched({.workers = 1});
        sched.submit([] {}, kernel::Level::Far);
        sched.waitIdle();
    }
    prof::stopCapture();
    const std::string k = prof::exportChromeTrace();
    JsonCheck check2{k};
    CHECK(check2.valid());
    CHECK(k.find("\"ph\":\"s\"") != std::string::npos && k.find("\"ph\":\"f\"") != std::string::npos); // job flow arrows
}

void gc() {
    prof::setMode(PHX_PROFILE_TRACE);
    kernel::ManagedHeap heap;
    const PhxManagedType node = heap.registerType("ProfNode", 64, 1, nullptr);
    std::vector<HManaged> objs(2000);
    for (auto& h : objs) CHECK(heap.create(node, &h) == PHX_OK);
    for (std::size_t i = 0; i < objs.size(); i += 2) heap.removeRoot(objs[i]); // half become garbage
    const u64 t0 = prof::now();
    CHECK(heap.collect(0));
    PhxProfileEvent cycle{};
    u64 pauses = 0;
    for (const auto& e : mine(t0))
        if (e.type == PHX_EV_GC) {
            if (prof::nameOf(e.name) == "cycle") cycle = e;
            if (prof::nameOf(e.name) == "pause") ++pauses;
        }
    CHECK(cycle.dur > 0 && cycle.arg == 1000); // collected objects
    CHECK(cycle.arg2 == 0);                    // (bytes are reclaimed at the next cycle's start)
    CHECK(pauses >= 2);                        // incremental: several steps
    const auto s = prof::stats();
    CHECK(find(s, "gc.roots") && find(s, "gc.mark") && find(s, "gc.sweep"));
}

void cpuTime() {
    // CPU time apart from wall time: sleeping costs wall time, not CPU time
    // Preemption consumes wall time without consuming this thread's CPU time.
    // Bound the loop independently so a broken CPU clock still fails the test.
    const auto work = [] {
        const u64 cpu = prof::threadCpuNs(), deadline = prof::now() + 250000000;
        while (prof::threadCpuNs() - cpu < 3000000 && prof::now() < deadline) spin(50000);
    };
    const u64 c0 = prof::threadCpuNs();
    work();
    CHECK(prof::threadCpuNs() - c0 >= 2500000);
    if (!prof::cpuTiming()) return std::puts("cpu time per scope: not checked (PHX_PROFILE_CPU=1 runs it)"), void();
    prof::setMode(PHX_PROFILE_COUNTERS);
    {
        PHX_PROFILE_SCOPE("cpu.sleepAndSpin");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        work();
    }
    const auto snapshot = prof::stats();
    const prof::Stat* s = find(snapshot, "cpu.sleepAndSpin");
    CHECK(s && s->inclusiveNs >= 13000000 && s->cpuNs >= 2500000 && s->cpuNs < 8000000);
    // utilisation samples of each thread (trace mode: the collector takes them)
    prof::setMode(PHX_PROFILE_TRACE);
    const u64 t0 = prof::now();
    std::atomic<bool> stop{false};
    std::thread busy([&] {
        prof::setThreadName("busy", 3);
        { PHX_PROFILE_SCOPE("busy.start"); } // (makes its ring: sampled from now on)
        while (!stop) {
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    stop = true;
    busy.join();
    i64 busyPct = -1;
    for (const auto& v : prof::events(t0, ~0ull))
        if (v.e.type == PHX_EV_COUNTER && prof::nameOf(v.e.name) == "cpu.busy") busyPct = std::max(busyPct, i64(v.e.arg));
    CHECK(busyPct >= 50); // a spinning thread: (close to) a whole core
    std::printf("cpu: spinning thread sampled at %lld%% of a core\n", (long long)busyPct);
}

void locks() {
    prof::setMode(PHX_PROFILE_TRACE);
    std::mutex m;
    const u32 name = PHX_PROFILE_NAME("lock.test");
    { prof::ProfiledLock l(m, name); } // uncontended: nothing recorded
    CHECK(find(prof::stats(), "lock.test") == nullptr);
    std::atomic<bool> held{false};
    std::thread holder([&] {
        std::lock_guard l(m);
        held = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    });
    while (!held) std::this_thread::yield();
    const u64 t0 = prof::now();
    {
        prof::ProfiledLock l(m, name);
    }
    holder.join();
    const auto snapshot = prof::stats();
    const prof::Stat* s = find(snapshot, "lock.test");
    CHECK(s && s->calls == 1 && s->inclusiveNs >= 2000000);
    bool event = false;
    for (const auto& e : mine(t0)) event |= e.type == PHX_EV_LOCK && e.name == name && e.dur >= 2000000;
    CHECK(event);
    // unique_lock form
    std::unique_lock u(m, std::defer_lock);
    prof::lockInto(u, name);
    CHECK(u.owns_lock());
}

void jobDependencies() {
    prof::setMode(PHX_PROFILE_TRACE);
    const u64 t0 = prof::now();
    {
        jobs::JobSystem js({.workerCount = 2});
        jobs::Counter first, second;
        for (int i = 0; i < 4; ++i) js.submit(jobs::JobDesc{.signal = &first}, [] { spin(2000000); });
        js.submitAfter(first, jobs::JobDesc{.signal = &second}, [] { spin(100000); }); // runs once `first` is done
        js.wait(second);
        const u64 a = u64(reinterpret_cast<std::uintptr_t>(&first)), b = u64(reinterpret_cast<std::uintptr_t>(&second));
        int execFirst = 0, execSecond = 0;
        u64 firstDone = 0, afterRun = 0, waitEnd = 0, secondDone = 0;
        bool after = false;
        for (const auto& v : prof::events(t0, ~0ull)) {
            const auto& e = v.e;
            if (e.type == PHX_EV_JOB_EXEC && e.arg == a) ++execFirst;
            if (e.type == PHX_EV_JOB_EXEC && e.arg == b) ++execSecond, afterRun = e.t;
            if (e.type == PHX_EV_COUNTER_DONE && e.arg == a) firstDone = e.t;
            if (e.type == PHX_EV_COUNTER_DONE && e.arg == b) secondDone = e.t;
            if (e.type == PHX_EV_JOB_AFTER && e.arg == a) after = true;
            if (e.type == PHX_EV_WAIT && e.arg == b) waitEnd = e.t + e.dur;
        }
        CHECK(execFirst == 4 && execSecond == 1 && after);
        CHECK(firstDone && afterRun >= firstDone); // the dependent job ran after its counter reached zero
        CHECK(secondDone && waitEnd >= secondDone);  // the wait ended after the counter it waited on
    }
    const std::string j = (prof::startCapture(0, 0), prof::stopCapture(), prof::exportChromeTrace());
    JsonCheck check{j};
    CHECK(check.valid());
}

void allocations() {
    const char* e = std::getenv("PHX_PROFILE_ALLOC");
    if (!(e && *e == '1')) return std::puts("allocation events: not checked (PHX_PROFILE_ALLOC=1 runs it)"), void();
    prof::setMode(PHX_PROFILE_TRACE);
    const PhxOsalApi* os = nullptr;
    phxOsalStaticQuery(PHX_OSAL_ABI_MAJOR, &os);
    kernel::MemoryManager mm(os);
    kernel::Allocator* g = mm.get(mm.general());
    const u64 t0 = prof::now();
    void* p = g->allocate(123, 64);
    g->free(p, 123);
    const u64 at = u64(reinterpret_cast<std::uintptr_t>(p));
    bool alloc = false, freed = false;
    for (const auto& ev : mine(t0)) {
        alloc |= ev.type == PHX_EV_ALLOC && ev.arg == 123 && ev.arg2 == at;
        freed |= ev.type == PHX_EV_FREE && ev.arg == 123 && ev.arg2 == at;
    }
    CHECK(alloc && freed);
}

void cost() {
    constexpr int kN = 2000000;
    auto per = [&](PhxProfileMode m) {
        prof::setMode(m);
        const u64 t0 = prof::now();
        for (int i = 0; i < kN; ++i) {
            PHX_PROFILE_SCOPE("cost.scope");
        }
        return double(prof::now() - t0) / kN;
    };
    per(PHX_PROFILE_COUNTERS); // warm
    const double off = per(PHX_PROFILE_OFF), counters = per(PHX_PROFILE_COUNTERS), trace = per(PHX_PROFILE_TRACE);
    std::printf("one scope: off %.1f ns, counters %.1f ns, trace %.1f ns\n", off, counters, trace);
    CHECK(off < counters);
    prof::setMode(PHX_PROFILE_OFF);
}

} // namespace

int main() {
    modeOff();
    timestamps();
    nested();
    threadsAndEnd();
    overflow();
    correlation();
    captures();
    exportValid();
    gc();
    cpuTime();
    locks();
    jobDependencies();
    allocations();
    cost();
    if (failures) std::printf("%d failure(s)\n", failures);
    else std::puts("profiler: all passed");
    return failures ? 1 : 0;
}
