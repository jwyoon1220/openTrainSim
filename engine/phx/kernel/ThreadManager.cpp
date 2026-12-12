#include "phx/kernel/ThreadManager.hpp"
#include "phx/profile/Profiler.hpp"

#include "phx/abi/Scheduler.h"
#include "phx/memory/Tag.hpp"

#include <algorithm>

#if defined(__linux__)
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread.h>
#endif

namespace phx::kernel {

namespace {
thread_local u32 tRegistered = 0;

u64 osThreadId() {
#if defined(__linux__)
    return u64(syscall(SYS_gettid));
#elif defined(_WIN32)
    return GetCurrentThreadId();
#elif defined(__APPLE__)
    u64 id = 0;
    pthread_threadid_np(nullptr, &id);
    return id;
#else
    return 0;
#endif
}
void nameOsThread(const std::string& name) {
#if defined(__linux__)
    pthread_setname_np(pthread_self(), name.substr(0, 15).c_str());
#elif defined(__APPLE__)
    pthread_setname_np(name.substr(0, 63).c_str());
#else
    (void)name;
#endif
}
} // namespace

ThreadManager& ThreadManager::get() {
    static ThreadManager m;
    return m;
}

u32 ThreadManager::registerCurrent(jobs::ThreadRole role, std::string name) {
    profile::setThreadName(name.c_str(), u32(role)); // (this copy's recording thread state)
    { // the thread's allocations are counted under its role ("thread.render") unless a scope narrows it
        char tag[40] = "thread.";
        const char* r = jobs::threadRoleName(role);
        for (std::size_t i = 7; *r && i < sizeof tag - 1; ++i) tag[i] = *r++;
        phxHeapTagSet(phxHeapTagRegister(tag));
        // the busiest roles: an arena each (no lock shared with the workers' allocations)
        switch (role) {
        case jobs::ThreadRole::Supervisor: phxHeapBindArena(0); break;
        case jobs::ThreadRole::Render: phxHeapBindArena(1); break;
        case jobs::ThreadRole::Physics: phxHeapBindArena(2); break;
        case jobs::ThreadRole::Audio: phxHeapBindArena(3); break;
        default: break;
        }
    }
    if (forward_) forward_->registerCurrent(u32(role), {name.data(), name.size()});
    std::lock_guard lock(mutex_);
    if (tRegistered) { // re-registering: update role and name
        for (Entry& e : entries_)
            if (e.id == tRegistered) e.role = role, e.name = std::move(name);
        return tRegistered;
    }
    entries_.push_back({nextId_, role, std::move(name), osThreadId()});
    tRegistered = nextId_++;
    return tRegistered;
}

void ThreadManager::unregisterCurrent() {
    if (forward_) forward_->unregisterCurrent();
    std::lock_guard lock(mutex_);
    std::erase_if(entries_, [](const Entry& e) { return e.id == tRegistered; });
    tRegistered = 0;
}

std::vector<ThreadManager::Entry> ThreadManager::snapshot() const {
    std::lock_guard lock(mutex_);
    return entries_;
}

std::size_t ThreadManager::count(jobs::ThreadRole role) const {
    std::lock_guard lock(mutex_);
    return std::size_t(std::ranges::count(entries_, role, &Entry::role));
}

u32 ThreadManager::hardwareThreads() const { return std::max(1u, std::thread::hardware_concurrency()); }

bool ThreadManager::oversubscribed() const {
    std::lock_guard lock(mutex_);
    // the threads that compute most of the time (service, GC, logging, network, I/O and input
    // threads mostly sleep)
    const auto busy = std::ranges::count_if(entries_, [](const Entry& e) {
        using R = jobs::ThreadRole;
        return e.role == R::Supervisor || e.role == R::Render || e.role == R::Worker || e.role == R::Physics;
    });
    return std::size_t(busy) > hardwareThreads();
}

ServiceThread::ServiceThread(std::string name, std::function<void(std::stop_token)> body, jobs::ThreadRole role)
    : thread_([name = std::move(name), body = std::move(body), role](std::stop_token stop) {
          nameOsThread(name);
          ThreadManager::get().registerCurrent(role, name);
          body(stop);
          ThreadManager::get().unregisterCurrent();
      }) {}

} // namespace phx::kernel
