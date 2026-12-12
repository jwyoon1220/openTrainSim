// The ThreadPool contract (docs/engine-kernel.md 8 "2"): what the game's streaming relies on,
// pinned as tests before the pool moves onto the kernel scheduler, so the old and the new
// implementation are judged by the same checks. Order is controlled with gates (a job blocks on
// a gate the test opens), never with sleeps.
//
// Caller responsibilities (not tested, not promised): a ticket is used only with the pool that
// made it; submit() during or after destruction and waitIdle() from inside a job are not
// supported; waitIdle() reports a moment of idleness, it does not stop later submissions.
#include "util/ThreadPool.hpp"

#include <chrono>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

using namespace ots;
using namespace std::chrono_literals;

namespace {

int failures = 0;
#define CHECK(...)                                                                  \
    do {                                                                            \
        if (!(__VA_ARGS__)) ++failures, std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
    } while (0)

// A one-shot gate: wait() blocks until open(); reached() tells whether someone is waiting at it.
class Gate {
public:
    void open() {
        std::lock_guard l(m_);
        open_ = true;
        cv_.notify_all();
    }
    void wait() {
        std::unique_lock l(m_);
        ++waiting_;
        cv_.notify_all();
        cv_.wait(l, [&] { return open_; });
    }
    // Blocks until `n` threads wait at the gate (or 5 s: then false).
    bool reached(int n = 1) {
        std::unique_lock l(m_);
        return cv_.wait_for(l, 5s, [&] { return waiting_ >= n; });
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    bool open_ = false;
    int waiting_ = 0;
};

// Records the order jobs ran in.
struct Order {
    std::mutex m;
    std::vector<std::string> seq;
    void add(std::string s) {
        std::lock_guard l(m);
        seq.push_back(std::move(s));
    }
    std::string str() {
        std::lock_guard l(m);
        std::string out;
        for (const auto& s : seq) out += (out.empty() ? "" : ",") + s;
        return out;
    }
};

void immediate() {
    ThreadPool pool(1);
    bool ran = false;
    const JobTicket t = pool.submit([&] { ran = true; }, JobPriority::Immediate);
    CHECK(ran);
    CHECK(!t);
    CHECK(!pool.raise(t, JobPriority::Critical) && !pool.cancel(t));
}

void priorityOrder() {
    ThreadPool pool(1);
    Gate gate;
    Order order;
    pool.submit([&] { gate.wait(); }, JobPriority::Critical);
    CHECK(gate.reached());
    for (auto [name, p] : {std::pair{"idle", JobPriority::Idle}, {"far", JobPriority::Far}, {"near", JobPriority::Near},
                           {"critical", JobPriority::Critical}, {"view", JobPriority::View}, {"ahead", JobPriority::Ahead}})
        pool.submit([&order, n = std::string(name)] { order.add(n); }, p);
    gate.open();
    pool.waitIdle();
    CHECK(order.str() == "critical,near,view,ahead,far,idle");
    if (order.str() != "critical,near,view,ahead,far,idle") std::printf("  order: %s\n", order.str().c_str());
}

void fifoWithinLevel() {
    ThreadPool pool(1);
    Gate gate;
    Order order;
    pool.submit([&] { gate.wait(); }, JobPriority::Critical);
    CHECK(gate.reached());
    for (int i = 0; i < 5; ++i) pool.submit([&order, i] { order.add(std::to_string(i)); }, JobPriority::View);
    gate.open();
    pool.waitIdle();
    CHECK(order.str() == "0,1,2,3,4");
}

void raiseAndCancel() {
    ThreadPool pool(1);
    Gate gate;
    Order order;
    pool.submit([&] { gate.wait(); }, JobPriority::Critical);
    CHECK(gate.reached());
    const JobTicket a = pool.submit([&] { order.add("a"); }, JobPriority::Idle);
    const JobTicket b = pool.submit([&] { order.add("b"); }, JobPriority::Far);
    const JobTicket c = pool.submit([&] { order.add("c"); }, JobPriority::View);
    CHECK(!pool.raise(b, JobPriority::Idle));     // not more urgent
    CHECK(!pool.raise(b, JobPriority::Far));      // same level
    CHECK(pool.raise(a, JobPriority::Critical));  // idle → critical: runs first
    CHECK(pool.cancel(c));                        // never runs
    CHECK(!pool.cancel(c));                       // already cancelled
    CHECK(!pool.raise(c, JobPriority::Critical)); // cancelled jobs cannot be raised
    gate.open();
    pool.waitIdle();
    CHECK(order.str() == "a,b");
    CHECK(!pool.cancel(a) && !pool.raise(a, JobPriority::Critical)); // finished
}

void cancelRunning() {
    ThreadPool pool(1);
    Gate gate;
    const JobTicket t = pool.submit([&] { gate.wait(); }, JobPriority::View);
    CHECK(gate.reached());
    CHECK(!pool.cancel(t)); // already started: false, and it still finishes
    gate.open();
    pool.waitIdle();
}

void cancelQueuedAndCounts() {
    ThreadPool pool(1);
    Gate gate;
    int ran = 0;
    pool.submit([&] { gate.wait(); }, JobPriority::Critical);
    CHECK(gate.reached());
    for (int i = 0; i < 3; ++i) pool.submit([&] { ++ran; }, JobPriority::Near);
    pool.submit([&] { ++ran; }, JobPriority::Idle);
    CHECK(pool.pending() == 5);
    const ThreadPool::Load l = pool.load();
    CHECK(l.running == 1 && l.workers == 1 && l.queued[1] == 3 && l.queued[5] == 1 && l.queued[0] == 0);
    pool.cancelQueued();
    CHECK(pool.pending() == 1);
    gate.open();
    pool.waitIdle();
    CHECK(ran == 0 && pool.pending() == 0);
}

// With more than one worker, prefetch levels (Ahead..Idle) never occupy all of them: a View job
// submitted while prefetch work blocks still runs at once.
void reservedWorker() {
    ThreadPool pool(2);
    Gate far1, far2, view;
    pool.submit([&] { far1.wait(); }, JobPriority::Far);
    pool.submit([&] { far2.wait(); }, JobPriority::Far);
    CHECK(far1.reached());
    CHECK(pool.load().running == 1); // the second Far job waits for the reserved worker... not given to prefetch
    pool.submit([&] { view.wait(); }, JobPriority::View);
    CHECK(view.reached()); // ...the View job gets it
    CHECK(pool.load().running == 2 && pool.load().queued[4] == 1);
    view.open(), far1.open();
    CHECK(far2.reached()); // the queued Far job runs once a prefetch slot frees
    far2.open();
    pool.waitIdle();
}

// A raised job is not held back by the prefetch limit once it is at a visible level.
void raisedPastReservation() {
    ThreadPool pool(2);
    Gate far1, raised;
    pool.submit([&] { far1.wait(); }, JobPriority::Far);
    CHECK(far1.reached());
    const JobTicket t = pool.submit([&] { raised.wait(); }, JobPriority::Idle); // waits: prefetch limit reached
    CHECK(pool.load().queued[5] == 1);
    CHECK(pool.raise(t, JobPriority::Near));
    CHECK(raised.reached());
    raised.open(), far1.open();
    pool.waitIdle();
}

// One worker: there is nothing to reserve, prefetch work still runs.
void singleWorkerPrefetch() {
    ThreadPool pool(1);
    int ran = 0;
    for (int i = 0; i < 10; ++i) pool.submit([&] { ++ran; }, JobPriority::Idle);
    pool.waitIdle();
    CHECK(ran == 10);
}

void destructionDropsQueued() {
    int ran = 0;
    Gate gate;
    {
        ThreadPool pool(1);
        pool.submit([&] { gate.wait(); }, JobPriority::Critical);
        CHECK(gate.reached());
        for (int i = 0; i < 4; ++i) pool.submit([&] { ++ran; }, JobPriority::View);
        gate.open(); // the running job finishes; destruction drops the queued ones (or some ran: both allowed)
    }
    CHECK(ran <= 4);
}

void manyJobs() {
    ThreadPool pool(4);
    std::atomic<int> sum{0};
    for (int i = 1; i <= 2000; ++i) pool.submit([&sum, i] { sum += i; }, JobPriority(i % 6));
    pool.waitIdle();
    CHECK(sum == 2000 * 2001 / 2);
    CHECK(pool.pending() == 0);
}


// The tests with the worker count each needs (order-sensitive ones need exactly that many; 0:
// any). On the runtime kernel's scheduler the pool's size is the kernel's (--phx-workers): only
// the tests for that count run there.
int runAll(int kernelWorkers) {
    struct T {
        const char* name;
        void (*fn)();
        int workers;
    };
    for (const T& t : {T{"immediate", immediate, 0}, {"priorityOrder", priorityOrder, 1}, {"fifoWithinLevel", fifoWithinLevel, 1},
                       {"raiseAndCancel", raiseAndCancel, 1}, {"cancelRunning", cancelRunning, 1}, {"cancelQueuedAndCounts", cancelQueuedAndCounts, 1},
                       {"reservedWorker", reservedWorker, 2}, {"raisedPastReservation", raisedPastReservation, 2},
                       {"singleWorkerPrefetch", singleWorkerPrefetch, 0}, {"destructionDropsQueued", destructionDropsQueued, 1}, {"manyJobs", manyJobs, 0}}) {
        if (kernelWorkers && t.workers && t.workers != kernelWorkers) continue;
        const int before = failures;
        t.fn();
        std::printf("%s %s\n", failures == before ? "ok  " : "FAIL", t.name);
    }
    std::printf("thread pool%s: %d failed\n", kernelWorkers ? " (on the kernel scheduler)" : "", failures);
    return failures ? 1 : 0;
}

} // namespace

#ifdef OTS_TEST_MODULE
// As an application module under phxboot: the same tests on the kernel's scheduler.
#include "phx/abi/Module.h"
#include "phx/host/Host.hpp"
namespace {
PhxResult PHX_CALL initialize(const PhxKernelApi* k, HModule) {
    phx::host::attach(k);
    return PHX_OK;
}
int32_t PHX_CALL run(int32_t, const char* const*) {
    ThreadPool probe(1);
    if (!probe.usesKernel()) return std::puts("not on the kernel scheduler"), 1;
    return runAll(int(probe.load().workers));
}
const PhxModuleApi kModule = {{PHX_MODULE_ABI_VERSION, sizeof(PhxModuleApi)}, "ots.thread-pool-tests", PHX_VERSION(1, 0), 0, nullptr, initialize, nullptr, nullptr, nullptr, nullptr, run};
} // namespace
PHX_EXTERN_C PHX_EXPORT PhxResult PHX_CALL phxModuleQuery(uint32_t major, const PhxModuleApi** out) {
    if (major != PHX_KERNEL_ABI_MAJOR) return PHX_E_VERSION_MISMATCH;
    *out = &kModule;
    return PHX_OK;
}
#else
int main() { return runAll(0); }
#endif
