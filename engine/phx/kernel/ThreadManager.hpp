#pragma once
// The kernel's thread registry (docs/engine-kernel.md 6.7): every thread the runtime knows of,
// with its role (Supervisor, Render, Worker, Service, GC, External) and name, for diagnostics and
// oversubscription warnings. Workers of the scheduler register themselves; long-blocking work
// (speech recognition and synthesis, blocking I/O, audio, garbage collection) runs on a
// ServiceThread: a dedicated, named, registered thread with a cooperative stop request.
#include "phx/abi/Scheduler.h"
#include "phx/jobs/JobSystem.hpp"

#include <atomic>
#include <functional>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace phx::kernel {

class ThreadManager {
public:
    struct Entry {
        u32 id = 0;          // registry id (not the OS id)
        jobs::ThreadRole role = jobs::ThreadRole::External;
        std::string name;
        u64 osId = 0;
    };

    static ThreadManager& get(); // the process's registry

    // Registers the calling thread (until unregisterCurrent or thread exit is reported).
    u32 registerCurrent(jobs::ThreadRole role, std::string name);
    void unregisterCurrent();
    [[nodiscard]] std::vector<Entry> snapshot() const;
    [[nodiscard]] std::size_t count(jobs::ThreadRole role) const;
    // Hardware threads, and whether the registered busy threads (supervisor, render, workers,
    // physics: those that compute most of the time) exceed them (a warning, not an error).
    [[nodiscard]] u32 hardwareThreads() const;
    [[nodiscard]] bool oversubscribed() const;
    // A module's own copy of this registry forwards its registrations to the runtime kernel's
    // (PhxThreadApi), so the kernel sees every thread of the process. nullptr: stop.
    void forwardTo(const PhxThreadApi* kernel) { forward_ = kernel; }

private:
    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
    u32 nextId_ = 1;
    const PhxThreadApi* forward_ = nullptr;
};

// A dedicated thread for blocking work: named, registered with its role while it runs, asked to
// stop cooperatively (the body polls the stop token or waits on a condition that observes it).
// The destructor requests a stop and joins.
class ServiceThread {
public:
    ServiceThread() = default;
    ServiceThread(std::string name, std::function<void(std::stop_token)> body, jobs::ThreadRole role = jobs::ThreadRole::Service);
    ServiceThread(ServiceThread&&) noexcept = default;
    ServiceThread& operator=(ServiceThread&&) noexcept = default;
    ~ServiceThread() = default; // jthread: request_stop + join

    void requestStop() { thread_.request_stop(); }
    void join() {
        if (thread_.joinable()) thread_.join();
    }
    [[nodiscard]] bool running() const { return thread_.joinable(); }
    [[nodiscard]] std::stop_token stopToken() const { return thread_.get_stop_token(); }

private:
    std::jthread thread_;
};

} // namespace phx::kernel
