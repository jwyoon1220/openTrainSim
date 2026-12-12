// What the kernel scheduler adds to the ThreadPool contract (tests/ThreadPoolTests.cpp covers
// that): the background frame budget with its starvation guard, statistics, the thread registry
// (workers register themselves, service threads with their role) and cooperative stop.
#include "phx/kernel/Scheduler.hpp"
#include "phx/kernel/ThreadManager.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

using namespace phx;
using namespace phx::kernel;
using namespace std::chrono_literals;

namespace {
int failures = 0;
#define CHECK(...)                                                                                     \
    do {                                                                                               \
        if (!(__VA_ARGS__)) ++failures, std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
    } while (0)

// Waits (up to 5 s) for pred.
template <class P> bool eventually(P pred) {
    for (int i = 0; i < 5000; ++i) {
        if (pred()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return pred();
}

void frameBudget() {
    Scheduler s({.workers = 3});
    std::atomic<int> ran{0};
    // teach the scheduler what an Idle task costs (~2 ms), unbudgeted
    for (int i = 0; i < 3; ++i) s.submit([] { std::this_thread::sleep_for(2ms); }, Level::Idle);
    s.waitIdle();
    // a budget below one task: exactly one start per frame (the starvation guard), the rest wait
    s.beginFrame(1000);
    for (int i = 0; i < 4; ++i) s.submit([&] { ++ran; }, Level::Idle);
    CHECK(eventually([&] { return ran.load() == 1; }));
    std::this_thread::sleep_for(20ms);
    CHECK(ran.load() == 1); // held back by the budget, not by a lack of workers
    CHECK(s.stats().deferredByBudget >= 1);
    s.beginFrame(1000);
    CHECK(eventually([&] { return ran.load() == 2; }));
    // foreground work ignores the budget
    std::atomic<bool> fg{false};
    s.submit([&] { fg = true; }, Level::View);
    CHECK(eventually([&] { return fg.load(); }));
    // lifting the budget releases the rest
    s.beginFrame(0);
    CHECK(eventually([&] { return ran.load() == 4; }));
    s.waitIdle();
}

void statistics() {
    Scheduler s({.workers = 2});
    for (int i = 0; i < 10; ++i) s.submit([] {}, Level::Near);
    auto t = s.submit([] {}, Level::Idle);
    s.waitIdle();
    const Scheduler::Stats st = s.stats();
    CHECK(st.submitted[1] == 10 && st.executed[1] == 10);
    CHECK(st.submitted[5] == 1 && st.executed[5] + st.cancelled[5] == 1);
    CHECK(st.pumps >= 11);
    CHECK(st.jobs.executed >= 11);
}

void threadRegistry() {
    ThreadManager& tm = ThreadManager::get();
    const std::size_t before = tm.count(jobs::ThreadRole::Worker);
    {
        Scheduler s({.workers = 3});
        CHECK(eventually([&] { return tm.count(jobs::ThreadRole::Worker) == before + 3; }));
    }
    CHECK(tm.count(jobs::ThreadRole::Worker) == before); // workers unregister when they stop
    // a service thread: registered with its role while it runs, stops when asked
    std::mutex m;
    std::condition_variable_any cv;
    std::atomic<bool> started{false};
    {
        ServiceThread svc("phx-test-svc", [&](std::stop_token stop) {
            started = true;
            std::unique_lock l(m);
            cv.wait(l, stop, [] { return false; }); // until a stop is requested
        });
        CHECK(eventually([&] { return started.load() && tm.count(jobs::ThreadRole::Service) == 1; }));
        bool named = false;
        for (const auto& e : tm.snapshot()) named = named || (e.role == jobs::ThreadRole::Service && e.name == "phx-test-svc" && e.osId != 0);
        CHECK(named);
        ServiceThread gc("phx-test-gc", [](std::stop_token stop) {
            while (!stop.stop_requested()) std::this_thread::sleep_for(1ms);
        }, jobs::ThreadRole::Memory);
        CHECK(eventually([&] { return tm.count(jobs::ThreadRole::Memory) == 1; }));
    } // both asked to stop and joined
    CHECK(tm.count(jobs::ThreadRole::Service) == 0 && tm.count(jobs::ThreadRole::Memory) == 0);
    tm.registerCurrent(jobs::ThreadRole::Supervisor, "main");
    CHECK(tm.count(jobs::ThreadRole::Supervisor) == 1);
    tm.registerCurrent(jobs::ThreadRole::Supervisor, "main"); // twice: one entry
    CHECK(tm.count(jobs::ThreadRole::Supervisor) == 1);
    tm.unregisterCurrent();
    CHECK(tm.count(jobs::ThreadRole::Supervisor) == 0);
}

// Destroying a scheduler with queued work drops it and waits for what runs.
void shutdown() {
    std::atomic<int> ran{0};
    {
        Scheduler s({.workers = 1});
        for (int i = 0; i < 100; ++i) s.submit([&] { std::this_thread::sleep_for(100us), ++ran; }, Level::Far);
    }
    CHECK(ran.load() < 100);
}

} // namespace

int main() {
    for (auto [name, fn] : {std::pair{"frameBudget", frameBudget}, {"statistics", statistics}, {"threadRegistry", threadRegistry}, {"shutdown", shutdown}}) {
        const int before = failures;
        fn();
        std::printf("%s %s\n", failures == before ? "ok  " : "FAIL", name);
    }
    std::printf("scheduler: %d failed\n", failures);
    return failures ? 1 : 0;
}
