#include "phx/kernel/Scheduler.hpp"

#include "phx/kernel/ThreadManager.hpp"
#include "phx/profile/Profiler.hpp"

#include <algorithm>
#include <chrono>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace phx::kernel {

struct Scheduler::Task {
    std::function<void()> fn;
    std::size_t level = 0;
    bool queued = true; // false once taken by a worker or cancelled
    u64 queuedAtNs = 0;
    u64 id = 0; // the profiler's correlation id (submission ↔ execution)
};

namespace {
std::atomic<u64> gNextTaskId{1};
u64 nowNs() { return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
jobs::Priority jobPriority(std::size_t level) { return level == 0 ? jobs::Priority::Critical : held(level) ? jobs::Priority::Background : jobs::Priority::Normal; }
// Workers run below the threads that make frames (the supervisor's render loop, an application's
// simulation thread): with every core busy loading, those were preempted for milliseconds.
void lowerWorkerPriority() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__linux__)
    setpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)), 5); // (per thread on Linux; no privilege needed to lower)
#endif
}

u32 defaultWorkers(u32 asked) {
    if (asked) return asked;
    const u32 hw = std::max(1u, std::thread::hardware_concurrency());
    return jobs::defaultWorkerCount(hw);
}
} // namespace

Scheduler::Scheduler(const Config& cfg)
    : jobs_(jobs::JobSystem::Config{.workerCount = defaultWorkers(cfg.workers),
                                    .onWorkerStart = [](u32 w) {
                                        lowerWorkerPriority();
                                        ThreadManager::get().registerCurrent(jobs::ThreadRole::Worker, "phx-worker-" + std::to_string(w));
                                    },
                                    .onWorkerStop = [](u32) { ThreadManager::get().unregisterCurrent(); }}) {
    heldLimit_ = jobs_.workerCount() > 1 ? jobs_.workerCount() - 1 : 1; // keep one worker for foreground work
}

Scheduler::~Scheduler() {
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.scheduler"));
        stopping_ = true;
    }
    cancelQueued();
    // every posted pump must have finished before the JobSystem (and this) go away
    while (inFlight_.load(std::memory_order_acquire) != 0) std::this_thread::yield();
}

bool Scheduler::idleLocked() const { return running_ == 0 && std::ranges::all_of(queued_, [](std::size_t n) { return n == 0; }); }

void Scheduler::post(std::size_t level) {
    inFlight_.fetch_add(1, std::memory_order_acq_rel);
    jobs_.submit(jobs::JobDesc{.priority = jobPriority(level)}, [this] {
        pump();
        inFlight_.fetch_sub(1, std::memory_order_acq_rel);
    });
}

Scheduler::Ticket Scheduler::submit(std::function<void()> fn, Level level) {
    auto task = std::make_shared<Task>(Task{.fn = std::move(fn), .level = std::size_t(level), .queued = true, .queuedAtNs = nowNs(),
                                            .id = gNextTaskId.fetch_add(1, std::memory_order_relaxed)});
    if (profile::mode() == PHX_PROFILE_TRACE) profile::record(PHX_EV_JOB_SUBMIT, u32(task->level), task->queuedAtNs, 0, task->id);
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.scheduler"));
        if (stopping_) return {};
        queues_[task->level].push_back(task);
        ++queued_[task->level];
        ++stats_.submitted[task->level];
    }
    post(task->level);
    return task;
}

bool Scheduler::raise(const Ticket& t, Level level) {
    if (!t) return false;
    const std::size_t l = std::size_t(level);
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.scheduler"));
        if (!t->queued || l >= t->level) return false;
        --queued_[t->level];
        t->level = l;
        ++queued_[l];
        ++stats_.raisedTo[l];
        queues_[l].push_back(t); // the old entry stays behind and is skipped
    }
    post(l); // judged at its new level now (a deferred pump may not come back for it)
    return true;
}

bool Scheduler::cancel(const Ticket& t) {
    if (!t) return false;
    std::function<void()> dropped; // destroyed outside the lock
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.scheduler"));
        if (!t->queued) return false;
        t->queued = false;
        --queued_[t->level];
        ++stats_.cancelled[t->level];
        dropped = std::move(t->fn);
        if (idleLocked()) idle_.notify_all();
    }
    return true;
}

void Scheduler::cancelQueued() {
    std::array<std::deque<Ticket>, kLevels> dropped;
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.scheduler"));
        for (std::size_t l = 0; l < kLevels; ++l)
            for (auto& t : queues_[l])
                if (t->queued && t->level == l) t->queued = false, ++stats_.cancelled[l];
        dropped = std::move(queues_);
        queues_ = {};
        queued_ = {};
        if (idleLocked()) idle_.notify_all();
    }
}

void Scheduler::waitIdle() {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [&] { return idleLocked(); });
}

void Scheduler::beginFrame(u64 backgroundBudgetNs) {
    u64 owed = 0;
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.scheduler"));
        if (profile::mode() == PHX_PROFILE_TRACE && frameBudgetNs_) { // the last frame's budget use
            static const u32 spent = profile::intern("sched.frameBudgetUsedUs");
            profile::counter(spent, i64(frameSpentNs_ / 1000));
        }
        frameBudgetNs_ = backgroundBudgetNs, frameSpentNs_ = 0, frameStarts_ = 0;
        owed = deferredBudget_;
        deferredBudget_ = 0;
    }
    for (u64 i = 0; i < owed; ++i) post(std::size_t(Level::Ahead));
}

Scheduler::Ticket Scheduler::takeLocked(u64 now, bool& deferredReservation, bool& deferredBudget) {
    for (std::size_t level = 0; level < kLevels; ++level) {
        auto& q = queues_[level];
        while (!q.empty() && !(q.front()->queued && q.front()->level == level)) q.pop_front(); // cancelled / raised away
        if (q.empty()) continue;
        if (held(level)) {
            if (heldRunning_ >= heldLimit_) return deferredReservation = true, nullptr;
            // the frame budget: estimated cost of this start against what is left (one start per frame always)
            if (frameBudgetNs_ && frameStarts_ > 0 && frameSpentNs_ + u64(avgRunNs_[level]) > frameBudgetNs_) return deferredBudget = true, nullptr;
            frameSpentNs_ += u64(avgRunNs_[level]), ++frameStarts_;
        }
        Ticket t = std::move(q.front());
        q.pop_front();
        t->queued = false;
        --queued_[level];
        const u64 wait = now > t->queuedAtNs ? now - t->queuedAtNs : 0;
        stats_.waitNsTotal[level] += wait, stats_.waitNsMax[level] = std::max(stats_.waitNsMax[level], wait);
        return t;
    }
    return nullptr;
}

void Scheduler::pump() {
    Ticket t;
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.scheduler"));
        ++stats_.pumps;
        bool byReservation = false, byBudget = false;
        t = takeLocked(nowNs(), byReservation, byBudget);
        if (!t) {
            if (byReservation) ++deferredReservation_, ++stats_.deferredByReservation;
            if (byBudget) ++deferredBudget_, ++stats_.deferredByBudget;
            return;
        }
        ++running_;
        if (held(t->level)) ++heldRunning_;
    }
    const u64 start = nowNs();
    {
        std::function<void()> fn = std::move(t->fn);
        fn();
    }
    const u64 took = nowNs() - start;
    if (profile::mode() == PHX_PROFILE_TRACE) profile::record(PHX_EV_JOB_RUN, u32(t->level), start, took, t->id, start > t->queuedAtNs ? start - t->queuedAtNs : 0);
    bool repost = false;
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.scheduler"));
        --running_;
        ++stats_.executed[t->level];
        stats_.runNsTotal[t->level] += took;
        avgRunNs_[t->level] = avgRunNs_[t->level] == 0.0 ? double(took) : avgRunNs_[t->level] * 0.9 + double(took) * 0.1;
        if (held(t->level)) {
            --heldRunning_;
            if (deferredReservation_ > 0) --deferredReservation_, repost = true; // a prefetch slot freed up
        }
        if (idleLocked()) idle_.notify_all();
    }
    if (repost) post(std::size_t(Level::Ahead));
}

Scheduler::Load Scheduler::load() const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.scheduler"));
    return {queued_, running_, jobs_.workerCount()};
}

std::size_t Scheduler::pending() const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.scheduler"));
    std::size_t n = running_;
    for (std::size_t q : queued_) n += q;
    return n;
}

Scheduler::Stats Scheduler::stats() const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.scheduler"));
    Stats s = stats_;
    s.jobs = jobs_.stats();
    return s;
}

} // namespace phx::kernel
