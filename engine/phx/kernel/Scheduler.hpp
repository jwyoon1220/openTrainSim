#pragma once
// The kernel scheduler (docs/engine-kernel.md 6.7): prioritised, raisable, cancellable tasks on
// the work-stealing JobSystem. It keeps the contract the game's streaming was built on
// (src/util/ThreadPool, tests/ThreadPoolTests.cpp) and adds execution classes, a frame budget for
// background work, and statistics.
//
// Levels (lower = more urgent): Critical, Near, View (foreground) | Ahead, Far (prefetch) | Idle.
// Classes: Critical = level 0; Frame = 1–2; Background = 3–4; Idle = 5.
//  * The most urgent queued task always runs first; FIFO within a level.
//  * Background and Idle never occupy every worker: one stays free for foreground work.
//  * With a frame budget, Background/Idle *start* only while the frame's budget lasts (estimated
//    from the level's recent task times); at least one starts per frame (no starvation). It
//    limits starts, it does not pre-empt.
//  * A queued task can be raised (it is then judged at its new level) or cancelled; a task
//    already taken by a worker can do neither.
// Execution: each queued task posts one "pump" job to the JobSystem; a pump takes the most urgent
// eligible task and runs it. A pump that finds only held-back work records a deferral, and a
// pump is posted again when the hold lifts (a prefetch slot frees, a new frame begins).
#include "phx/jobs/JobSystem.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>

namespace phx::kernel {

inline constexpr std::size_t kLevels = 6;
enum class Level : u8 { Critical = 0, Near = 1, View = 2, Ahead = 3, Far = 4, Idle = 5 };
enum class ExecClass : u8 { Critical, Frame, Background, Idle };
constexpr ExecClass classOf(std::size_t level) { return level == 0 ? ExecClass::Critical : level <= 2 ? ExecClass::Frame : level <= 4 ? ExecClass::Background : ExecClass::Idle; }
constexpr bool held(std::size_t level) { return level >= std::size_t(Level::Ahead); } // prefetch/idle: subject to reservation and budget

class Scheduler {
public:
    struct Task;
    using Ticket = std::shared_ptr<Task>;

    struct Config {
        u32 workers = 0; // 0: hardware threads − 2 (at least 1)
    };
    explicit Scheduler(const Config& cfg);
    ~Scheduler(); // drops queued tasks, waits for running ones
    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;

    Ticket submit(std::function<void()> fn, Level level);
    bool raise(const Ticket& t, Level level);
    bool cancel(const Ticket& t);
    void cancelQueued();
    void waitIdle();

    // Background/Idle start budget for the frame now beginning (0: unlimited, the default).
    void beginFrame(u64 backgroundBudgetNs);

    struct Load {
        std::array<std::size_t, kLevels> queued{};
        u32 running = 0, workers = 0;
    };
    [[nodiscard]] Load load() const;
    [[nodiscard]] std::size_t pending() const;
    struct Stats {
        std::array<u64, kLevels> submitted{}, executed{}, cancelled{}, raisedTo{};
        std::array<u64, kLevels> waitNsTotal{}, waitNsMax{}, runNsTotal{};
        u64 deferredByReservation = 0, deferredByBudget = 0, pumps = 0;
        jobs::JobSystem::Stats jobs;
    };
    [[nodiscard]] Stats stats() const;

    [[nodiscard]] jobs::JobSystem& jobs() { return jobs_; }
    [[nodiscard]] u32 workers() const { return jobs_.workerCount(); }

private:
    Ticket takeLocked(u64 now, bool& deferredReservation, bool& deferredBudget);
    void post(std::size_t level);
    void pump();
    bool idleLocked() const;

    jobs::JobSystem jobs_;
    mutable std::mutex mutex_;
    std::condition_variable idle_;
    std::array<std::deque<Ticket>, kLevels> queues_;
    std::array<std::size_t, kLevels> queued_{};
    u32 running_ = 0, heldRunning_ = 0, heldLimit_ = 1;
    u64 deferredReservation_ = 0, deferredBudget_ = 0; // pumps owed when the hold lifts
    u64 frameBudgetNs_ = 0, frameSpentNs_ = 0, frameStarts_ = 0;
    std::array<double, kLevels> avgRunNs_{}; // moving average of task times (budget estimate)
    Stats stats_{};
    std::atomic<u32> inFlight_{0}; // pump jobs posted and not finished (destruction waits)
    bool stopping_ = false;
};

} // namespace phx::kernel
