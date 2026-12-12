#pragma once

#include "phx/core/ThreadRole.hpp"

#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace ots {

// A dedicated thread the game loop hands one piece of work at a time (kick) and takes back (wait)
// before it touches what that work touches. The game uses two: the simulation's steps (Physics)
// and the renderer's recording, submission and present (Render), each run while the game thread
// goes on with the next frame. Registered with the runtime under its role and name.
class TaskThread {
public:
    TaskThread(phx::jobs::ThreadRole role, std::string name);
    ~TaskThread();
    TaskThread(const TaskThread&) = delete;
    TaskThread& operator=(const TaskThread&) = delete;

    // Runs `work` on this thread. The previous piece must have been waited for.
    void kick(std::function<void()> work);
    // Blocks until the piece kicked last has finished (returns at once if none is running).
    void wait();

private:
    void loop(phx::jobs::ThreadRole role, std::string name);
    std::mutex mutex_;
    std::condition_variable cv_;
    std::function<void()> work_;
    bool busy_ = false, quit_ = false;
    std::thread thread_;
};

} // namespace ots
