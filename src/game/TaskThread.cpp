#include "game/TaskThread.hpp"

#include "phx/kernel/ThreadManager.hpp"
#include "phx/profile/Profiler.hpp"

namespace ots {

TaskThread::TaskThread(phx::jobs::ThreadRole role, std::string name) : thread_([this, role, name = std::move(name)] { loop(role, name); }) {}

TaskThread::~TaskThread() {
    {
        std::lock_guard lock(mutex_);
        quit_ = true;
    }
    cv_.notify_all();
    thread_.join();
}

void TaskThread::kick(std::function<void()> work) {
    {
        std::lock_guard lock(mutex_);
        work_ = std::move(work);
        busy_ = true;
    }
    cv_.notify_all();
}

void TaskThread::wait() {
    PHX_PROFILE_SCOPE("TaskThread::wait");
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [this] { return !busy_; });
}

void TaskThread::loop(phx::jobs::ThreadRole role, std::string name) {
    phx::kernel::ThreadManager::get().registerCurrent(role, std::move(name));
    std::unique_lock lock(mutex_);
    for (;;) {
        cv_.wait(lock, [this] { return quit_ || busy_; });
        if (quit_) break;
        auto work = std::move(work_);
        lock.unlock();
        work();
        lock.lock();
        busy_ = false;
        cv_.notify_all();
    }
    lock.unlock();
    phx::kernel::ThreadManager::get().unregisterCurrent();
}

} // namespace ots
