// The ABI tables of the kernel's execution services (phx/abi/Scheduler.h) over the C++
// scheduler and thread registry. No exception leaves these functions.
#include "phx/kernel/Kernel.hpp"
#include "phx/profile/Profiler.hpp"
#include "phx/kernel/Scheduler.hpp"
#include "phx/kernel/ThreadManager.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>

struct PhxTask {
    phx::kernel::Scheduler::Ticket ticket;
};
struct PhxServiceThread {
    std::atomic<bool> stop{false}; // what the body polls (the thread member is assigned after it starts)
    phx::kernel::ServiceThread thread;
};

namespace phx::kernel {

namespace {

Level level(uint32_t l) { return Level(std::min<uint32_t>(l, kLevels - 1)); }

PhxResult PHX_CALL submit(PhxTaskFn fn, void* user, uint32_t l, PhxTask** ticket) {
    PHX_PROFILE_SCOPE("abi.sched.submit");
    if (!fn) return PHX_E_INVALID_ARGUMENT;
    try {
        auto t = Kernel::get().scheduler().submit([fn, user] { fn(user); }, level(l));
        if (!t) return PHX_E_CLOSED;
        if (ticket) *ticket = new PhxTask{std::move(t)};
        return PHX_OK;
    } catch (const std::bad_alloc&) {
        return PHX_E_OUT_OF_MEMORY;
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}
uint32_t PHX_CALL raise(PhxTask* t, uint32_t l) { return t && Kernel::get().scheduler().raise(t->ticket, level(l)); }
uint32_t PHX_CALL cancel(PhxTask* t) { return t && Kernel::get().scheduler().cancel(t->ticket); }
void PHX_CALL releaseTask(PhxTask* t) { delete t; }
void PHX_CALL waitIdle() { Kernel::get().scheduler().waitIdle(); }
void PHX_CALL beginFrame(uint64_t budget) { Kernel::get().scheduler().beginFrame(budget); }
void PHX_CALL parallelFor(uint32_t count, uint32_t grain, PhxRangeFn fn, void* user) {
    PHX_PROFILE_SCOPE("abi.sched.parallelFor");
    if (!fn) return;
    Kernel::get().scheduler().jobs().parallelFor(count, grain, {}, [fn, user](u32 b, u32 e) { fn(user, b, e); });
}
PhxResult PHX_CALL load(PhxSchedulerLoad* out) {
    if (!out || out->header.size < sizeof(PhxSchedulerLoad)) return PHX_E_INVALID_ARGUMENT;
    const Scheduler::Load l = Kernel::get().scheduler().load();
    out->header = {PHX_SCHEDULER_ABI_VERSION, sizeof(PhxSchedulerLoad)};
    for (std::size_t i = 0; i < kLevels; ++i) out->queued[i] = l.queued[i];
    out->running = l.running, out->workers = l.workers;
    return PHX_OK;
}
PhxResult PHX_CALL stats(PhxSchedulerStats* out) {
    if (!out || out->header.size < sizeof(PhxSchedulerStats)) return PHX_E_INVALID_ARGUMENT;
    const Scheduler::Stats s = Kernel::get().scheduler().stats();
    out->header = {PHX_SCHEDULER_ABI_VERSION, sizeof(PhxSchedulerStats)};
    for (std::size_t i = 0; i < kLevels; ++i)
        out->submitted[i] = s.submitted[i], out->executed[i] = s.executed[i], out->cancelled[i] = s.cancelled[i], out->waitNsTotal[i] = s.waitNsTotal[i],
        out->waitNsMax[i] = s.waitNsMax[i], out->runNsTotal[i] = s.runNsTotal[i];
    out->deferredByReservation = s.deferredByReservation, out->deferredByBudget = s.deferredByBudget;
    out->jobsExecuted = s.jobs.executed, out->jobsStolen = s.jobs.steals;
    return PHX_OK;
}

const PhxSchedulerApi kScheduler = {{PHX_SCHEDULER_ABI_VERSION, sizeof(PhxSchedulerApi)}, submit, raise, cancel, releaseTask, waitIdle, beginFrame, parallelFor, load, stats};

// ---- threads
uint32_t PHX_CALL registerCurrent(uint32_t role, PhxStringView name) {
    return ThreadManager::get().registerCurrent(jobs::ThreadRole(role < jobs::kThreadRoles ? role : uint32_t(PHX_THREAD_EXTERNAL)), std::string(name.data ? name.data : "", std::size_t(name.length)));
}
void PHX_CALL unregisterCurrent() { ThreadManager::get().unregisterCurrent(); }
uint32_t PHX_CALL count() { return uint32_t(ThreadManager::get().snapshot().size()); }
PhxResult PHX_CALL describe(uint32_t index, PhxThreadInfo* out) {
    if (!out || out->header.size < sizeof(PhxThreadInfo)) return PHX_E_INVALID_ARGUMENT;
    const auto all = ThreadManager::get().snapshot();
    if (index >= all.size()) return PHX_E_NOT_FOUND;
    const auto& e = all[index];
    out->header = {PHX_THREAD_ABI_VERSION, sizeof(PhxThreadInfo)};
    out->id = e.id, out->role = uint32_t(e.role), out->osId = e.osId;
    const std::size_t n = std::min(e.name.size(), sizeof out->name - 1);
    std::memcpy(out->name, e.name.data(), n);
    out->name[n] = 0;
    return PHX_OK;
}
PhxResult PHX_CALL startService(PhxStringView name, uint32_t role, PhxServiceFn body, void* user, PhxServiceThread** out) {
    if (!body || !out || (role < PHX_THREAD_SERVICE || role >= PHX_THREAD_ROLES)) return PHX_E_INVALID_ARGUMENT;
    try {
        auto* t = new PhxServiceThread{};
        t->thread = ServiceThread(std::string(name.data ? name.data : "", std::size_t(name.length)), [body, user, t](std::stop_token) { body(user, t); },
                                  jobs::ThreadRole(role));
        *out = t;
        return PHX_OK;
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}
uint32_t PHX_CALL stopRequested(PhxServiceThread* t) { return t && t->stop.load(std::memory_order_acquire); }
void PHX_CALL requestStop(PhxServiceThread* t) {
    if (t) t->stop.store(true, std::memory_order_release), t->thread.requestStop();
}
void PHX_CALL joinService(PhxServiceThread* t) {
    if (!t) return;
    t->stop.store(true, std::memory_order_release);
    t->thread.requestStop();
    t->thread.join();
    delete t;
}

const PhxThreadApi kThreads = {{PHX_THREAD_ABI_VERSION, sizeof(PhxThreadApi)}, registerCurrent, unregisterCurrent, count, describe,
                               startService, stopRequested, requestStop, joinService};

} // namespace

const PhxSchedulerApi* schedulerApi() { return &kScheduler; }
const PhxThreadApi* threadApi() { return &kThreads; }

} // namespace phx::kernel
