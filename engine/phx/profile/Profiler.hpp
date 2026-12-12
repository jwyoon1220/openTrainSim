#pragma once
// The PHX unified profiler (docs/engine-kernel.md "프로파일러", phx/abi/Profiler.h).
//
// Recording (any thread, hot path): PHX_PROFILE_SCOPE("name") and the event functions below. A
// scope reads the mode (one relaxed load); off, that is all. Otherwise it takes two clock reads
// and updates the thread's own statistics (counters mode); in trace mode it also writes one
// 40-byte event into the thread's preallocated ring. No lock, no allocation, no formatting: names
// are interned once per call site (a function-local static).
//
// Collection (outside the hot path): the master profiler of the process (the kernel's, or the
// program's own outside the runtime) lists every thread's ring; a collector thread copies new
// events out in batches while a capture runs; export to the Chrome Trace Event Format (Perfetto
// reads it) happens on the caller of export, never on a recording thread.
//
// Build: PHX_PROFILE (CMake option, default ON). Off, the macros compile to nothing.
#include "phx/abi/Profiler.h"
#include "phx/core/Types.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>

namespace phx::profile {

// The monotonic clock (CLOCK_MONOTONIC: the OSAL's clock domain on Linux).
inline u64 now() { return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

// ---- mode
extern std::atomic<u32>* gMode;
inline u32 mode() { return gMode->load(std::memory_order_relaxed); }
void setMode(PhxProfileMode m);

// The calling thread's CPU time (ns; 0 where the platform has no per-thread clock).
u64 threadCpuNs();
// Whether scopes also take thread CPU time (PHX_PROFILE_CPU=1: two more clock reads per scope).
bool cpuTiming();

// ---- names
u32 intern(const char* name); // the same text → the same id (process-wide once attached)
std::string nameOf(u32 id);   // master only

// ---- the calling thread
PhxProfileBuffer* thread(); // its ring (made on first use; null when off)
void setThreadName(const char* name, u32 role);

// ---- events (each checks the mode itself)
void record(u16 type, u32 name, u64 t, u64 dur, u64 arg = 0, u64 arg2 = 0);
inline void instant(u32 name, u64 arg = 0) {
    if (mode() == PHX_PROFILE_TRACE) record(PHX_EV_INSTANT, name, now(), 0, arg);
}
inline void counter(u32 name, i64 value) {
    if (mode() == PHX_PROFILE_TRACE) record(PHX_EV_COUNTER, name, now(), 0, u64(value));
}
void frame(u64 frameNumber, u64 startNs, u64 durNs); // frame markers (also feed the frame-time history)
inline void tick(u64 simulationTick) {
    if (mode() == PHX_PROFILE_TRACE) record(PHX_EV_TICK, 0, now(), 0, simulationTick);
}
// GPU work, already in the CPU time domain (gpu/GPUProfiler calibrates).
inline void gpu(u32 name, u64 startNs, u64 durNs, u64 frameNumber) {
    if (mode() == PHX_PROFILE_TRACE) record(PHX_EV_GPU, name, startNs, durNs, frameNumber);
}

// A finished span measured elsewhere (e.g. a frame stage): counted like a scope at the current depth.
void span(u32 name, u64 startNs, u64 durNs);

// RAII scope: inclusive and exclusive (minus child scopes) wall-clock time.
class Scope {
public:
    explicit Scope(u32 name) {
        if (mode() != PHX_PROFILE_OFF) begin(name);
    }
    ~Scope() {
        if (name_) end();
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    void begin(u32 name);
    void end();
    u32 name_ = 0;
    u64 start_ = 0, cpu_ = 0;
};

// A wait (lock, condition, queue): recorded as a WAIT event, so waiting is told apart from work.
class WaitScope {
public:
    explicit WaitScope(u32 name, u64 counter = 0) : name_(mode() == PHX_PROFILE_TRACE ? name : 0), start_(name_ ? now() : 0), counter_(counter) {}
    ~WaitScope() {
        if (name_) record(PHX_EV_WAIT, name_, start_, now() - start_, counter_);
    }

private:
    u32 name_;
    u64 start_, counter_;
};

// Takes a lock; when it is contended (try_lock fails) the time to get it is recorded as a LOCK
// event and counted under "lock.<name>" (counters mode too). Uncontended: one try_lock.
//   phx::profile::lock(mutex, PHX_PROFILE_NAME("scheduler"));  ...  mutex.unlock();
// or with a guard: ProfiledLock guard(mutex, id) / std::unique_lock + lockInto().
void contended(u32 name, u64 startNs, u64 durNs);
template <class M> void lock(M& m, u32 name) {
    if (m.try_lock()) return;
    if (mode() == PHX_PROFILE_OFF) return m.lock();
    const u64 t = now();
    m.lock();
    contended(name, t, now() - t);
}
template <class M> class ProfiledLock {
public:
    ProfiledLock(M& m, u32 name) : m_(m) { profile::lock(m_, name); }
    ~ProfiledLock() { m_.unlock(); }
    ProfiledLock(const ProfiledLock&) = delete;
    ProfiledLock& operator=(const ProfiledLock&) = delete;

private:
    M& m_;
};
template <class M> void lockInto(std::unique_lock<M>& l, u32 name) { // l made with std::defer_lock
    profile::lock(*l.mutex(), name);
    M* m = l.release();
    l = std::unique_lock<M>(*m, std::adopt_lock);
}

// ---- attaching a module's copy to the kernel's profiler
void attach(const PhxProfilerApi* master); // null: be the master yourself (the default)
const PhxProfilerApi* api();                // this copy as the master's table (the kernel hands it out)

// ---- collection (master)
struct ThreadInfo {
    u32 index;
    std::string name;
    u32 role;
    u64 osThread;
    bool alive;
};
std::vector<ThreadInfo> threads();
struct Stat {
    std::string name;
    u64 calls, inclusiveNs, exclusiveNs, maxNs, cpuNs = 0;
};
std::vector<Stat> stats();      // summed over threads (counters / trace mode)
void resetStats();
std::vector<float> frameHistory(); // the last frame times (ms), oldest first
// Views for a viewer (the in-game panel): read from the rings, never disturbing a capture.
struct FrameMark {
    u64 number, startNs, durNs;
};
std::vector<FrameMark> recentFrames(std::size_t n); // oldest first
struct EventView {
    u64 thread; // OS thread id
    PhxProfileEvent e;
};
std::vector<EventView> events(u64 fromNs, u64 toNs); // events overlapping [from, to], by start time
std::vector<std::string> names();                    // id → name (index)
// Counter samples (PHX_EV_COUNTER) at or after fromNs, oldest first: kept apart by the collector
// (about the last 20 000), so a viewer does not walk every ring for them.
std::vector<EventView> counterHistory(u64 fromNs);

// Captures: events copied out by the collector thread while one runs.
struct CaptureStatus {
    bool running = false, complete = false;
    u64 events = 0, dropped = 0, startNs = 0, endNs = 0, frames = 0;
    std::string reason; // "manual", "frames", "duration", "spike"
};
// Starts a capture (switches to trace mode if needed): until stop, or for `frames` frames, or for
// `durationNs`. A running capture is replaced.
void startCapture(u64 frames, u64 durationNs);
void stopCapture();
// Arms a capture of the `windowNs` before a frame longer than `spikeMs` (0: disarm).
void armSpikeCapture(double spikeMs, u64 windowNs);
CaptureStatus captureStatus();
// Called by the collector thread every ~50 ms while a capture runs (outside every lock): samples
// numbers that are not events (allocator bytes, heap size, queue depths) as counter events.
void addSampler(void (*fn)(void* user), void* user);
void removeSampler(void (*fn)(void* user), void* user); // returns once a running call of it ended
// The last capture (or, with none, what the rings hold now) as Chrome Trace Event JSON.
std::string exportChromeTrace();

} // namespace phx::profile

#if PHX_PROFILE_ENABLED
#define PHX_PROFILE_CONCAT2(a, b) a##b
#define PHX_PROFILE_CONCAT(a, b) PHX_PROFILE_CONCAT2(a, b)
// A scope named by a string literal (interned once per call site).
#define PHX_PROFILE_SCOPE(literal)                                                                            \
    static const ::phx::u32 PHX_PROFILE_CONCAT(phxProfileName_, __LINE__) = ::phx::profile::intern(literal); \
    ::phx::profile::Scope PHX_PROFILE_CONCAT(phxProfileScope_, __LINE__)(PHX_PROFILE_CONCAT(phxProfileName_, __LINE__))
#define PHX_PROFILE_WAIT(literal)                                                                                  \
    static const ::phx::u32 PHX_PROFILE_CONCAT(phxProfileWaitName_, __LINE__) = ::phx::profile::intern(literal); \
    ::phx::profile::WaitScope PHX_PROFILE_CONCAT(phxProfileWait_, __LINE__)(PHX_PROFILE_CONCAT(phxProfileWaitName_, __LINE__))
#define PHX_PROFILE_NAME(literal) ([] { static const ::phx::u32 id = ::phx::profile::intern(literal); return id; }())
#else
#define PHX_PROFILE_SCOPE(literal) ((void)0)
#define PHX_PROFILE_WAIT(literal) ((void)0)
#define PHX_PROFILE_NAME(literal) ::phx::u32(0)
#endif
