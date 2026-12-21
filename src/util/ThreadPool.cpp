#include "util/ThreadPool.hpp"

#include "phx/abi/Scheduler.h"
#include "phx/host/Host.hpp"

#include <condition_variable>
#include <cstdlib>
#include <string_view>
#include <mutex>
#include <set>
#include <utility>

namespace ots {

namespace {
phx::kernel::Level levelOf(JobPriority p) { return phx::kernel::Level(std::clamp<int>(std::int8_t(p), 0, int(kJobLevels) - 1)); }
} // namespace

// Runtime mode: what this pool has on the kernel's scheduler (the kernel's queue is shared with
// other modules: waitIdle, pending and cancelQueued only look at this pool's jobs).
struct ThreadPool::Outstanding {
    std::mutex mutex;
    std::condition_variable idle;
    std::set<JobTicket::Remote*> live;
    std::size_t count = 0;
    void done(JobTicket::Remote* r) {
        std::lock_guard l(mutex);
        live.erase(r);
        if (--count == 0) idle.notify_all();
    }
};

struct JobTicket::Remote : std::enable_shared_from_this<JobTicket::Remote> {
    const PhxSchedulerApi* api = nullptr;
    PhxTask* task = nullptr;
    std::function<void()> fn;
    std::weak_ptr<ThreadPool::Outstanding> pool;
    std::shared_ptr<Remote>* selfRef = nullptr; // what the kernel task holds (freed by the trampoline, or on a cancel)
    std::atomic<bool> finished{false}; // ran or was cancelled (exactly one of them)
    ~Remote() {
        if (task) api->releaseTask(task);
    }
    static void PHX_CALL trampoline(void* self) {
        // the task holds a reference to itself while queued (released here)
        auto* r = static_cast<std::shared_ptr<Remote>*>(self);
        std::shared_ptr<Remote> keep = std::move(*r);
        delete r;
        if (keep->finished.exchange(true)) return;
        std::function<void()> f = std::move(keep->fn);
        f();
        f = nullptr;
        if (auto p = keep->pool.lock()) p->done(keep.get());
    }
};

ThreadPool::ThreadPool(unsigned threads) {
    const PhxKernelApi* k = phx::host::kernel();
    const char* force = std::getenv("OTS_POOL"); // "local": a local scheduler even under the runtime (ablation)
    if (k && k->scheduler && phxAbiAccepts(&k->scheduler->header, 1, sizeof(PhxSchedulerApi)) && !(force && std::string_view(force) == "local")) {
        kernel_ = k->scheduler; // the runtime's workers: `threads` is the kernel's to decide
        outstanding_ = std::make_shared<Outstanding>();
    } else {
        scheduler_ = std::make_unique<phx::kernel::Scheduler>(phx::kernel::Scheduler::Config{.workers = std::max(1u, threads)});
    }
}

ThreadPool::~ThreadPool() {
    if (kernel_) {
        cancelQueued();
        waitIdle(); // running jobs may still use what their submitters own
    }
}

JobTicket ThreadPool::submit(std::function<void()> job, JobPriority priority) {
    if (priority == JobPriority::Immediate) {
        job();
        return {};
    }
    if (!kernel_) return JobTicket(scheduler_->submit(std::move(job), levelOf(priority)));
    auto r = std::make_shared<JobTicket::Remote>();
    r->api = kernel_, r->fn = std::move(job), r->pool = outstanding_;
    {
        std::lock_guard l(outstanding_->mutex);
        outstanding_->live.insert(r.get());
        ++outstanding_->count;
    }
    auto* self = new std::shared_ptr<JobTicket::Remote>(r);
    r->selfRef = self;
    if (kernel_->submit(JobTicket::Remote::trampoline, self, uint32_t(levelOf(priority)), &r->task) != PHX_OK) {
        delete self;
        outstanding_->done(r.get());
        return {};
    }
    return JobTicket(std::move(r));
}

bool ThreadPool::raise(const JobTicket& ticket, JobPriority priority) {
    if (priority == JobPriority::Immediate) return false;
    if (ticket.remote_) return ticket.remote_->task && kernel_->raise(ticket.remote_->task, uint32_t(levelOf(priority)));
    return scheduler_ && scheduler_->raise(ticket.task_, levelOf(priority));
}

bool ThreadPool::cancel(const JobTicket& ticket) {
    if (ticket.remote_) {
        JobTicket::Remote* r = ticket.remote_.get();
        if (!r->task || !kernel_->cancel(r->task)) return false; // it started (or ended)
        // the kernel will never run it: it is done, and its self reference is released here
        r->finished = true;
        if (auto p = r->pool.lock()) p->done(r);
        std::function<void()> dropped = std::move(r->fn);
        delete std::exchange(r->selfRef, nullptr);
        return true;
    }
    return scheduler_ && scheduler_->cancel(ticket.task_);
}

void ThreadPool::cancelQueued() {
    if (!kernel_) return scheduler_->cancelQueued();
    // each held while the lock is: a job still in `live` has not reached done(), so its trampoline's
    // reference (or its queued self reference) keeps it alive until then. (A raw copy of the
    // pointers read a job that finished and was freed meanwhile: a crash at exit with thousands
    // queued, the far view's.)
    std::vector<std::shared_ptr<JobTicket::Remote>> live;
    {
        std::lock_guard l(outstanding_->mutex);
        live.reserve(outstanding_->live.size());
        for (JobTicket::Remote* r : outstanding_->live) live.push_back(r->shared_from_this());
    }
    for (const std::shared_ptr<JobTicket::Remote>& hold : live) {
        JobTicket::Remote* r = hold.get();
        if (!r->task || !kernel_->cancel(r->task)) continue; // it started (or ended)
        r->finished = true;
        outstanding_->done(r);
        delete std::exchange(r->selfRef, nullptr);
    }
}

std::size_t ThreadPool::pending() const {
    if (!kernel_) return scheduler_->pending();
    std::lock_guard l(outstanding_->mutex);
    return outstanding_->count;
}

ThreadPool::Load ThreadPool::load() const {
    if (!kernel_) {
        const auto l = scheduler_->load();
        return {l.queued, l.running, l.workers};
    }
    PhxSchedulerLoad k{};
    k.header.size = sizeof k;
    kernel_->load(&k);
    Load l;
    for (std::size_t i = 0; i < kJobLevels; ++i) l.queued[i] = std::size_t(k.queued[i]);
    l.running = k.running, l.workers = k.workers;
    return l;
}

void ThreadPool::waitIdle() {
    if (!kernel_) return scheduler_->waitIdle();
    std::unique_lock l(outstanding_->mutex);
    outstanding_->idle.wait(l, [&] { return outstanding_->count == 0; });
}

unsigned ThreadPool::size() const {
    if (!kernel_) return scheduler_->workers();
    return load().workers;
}

void ThreadPool::beginFrame(std::uint64_t budgetNs) {
    if (kernel_) kernel_->beginFrame(budgetNs);
    else scheduler_->beginFrame(budgetNs);
}

} // namespace ots
