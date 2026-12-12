#pragma once

#include "util/ThreadPool.hpp"

#include <array>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace ots {

// The I/O thread: file reads and writes, so the workers compute and the frame threads never wait
// on the disk. Tasks run one at a time, most urgent level first (JobPriority), in order within a
// level. A task reads what it needs and hands the rest on (to the workers, to a done list). One
// per process (ioThread()), registered with the runtime as its IO thread.
class IOThread {
public:
    IOThread();
    ~IOThread(); // runs what is queued (the writes land), then stops
    IOThread(const IOThread&) = delete;
    IOThread& operator=(const IOThread&) = delete;

    // `task` on the I/O thread. `owner` (may be null) names whose it is, for cancel().
    void post(const void* owner, JobPriority priority, std::function<void()> task);
    // Writes `bytes` to `file` (its folder made; a temporary renamed over it: never seen half
    // written). Queued after the reads of the same level.
    void write(std::filesystem::path file, std::string bytes, JobPriority priority = JobPriority::Idle);
    // Drops `owner`'s queued tasks and waits for its running one: then nothing of it runs here.
    void cancel(const void* owner);
    // Waits until everything queued so far has run.
    void flush();

private:
    void loop();
    struct Task {
        const void* owner;
        std::function<void()> run;
    };
    std::mutex mutex_;
    std::condition_variable cv_, idle_;
    std::array<std::deque<Task>, kJobLevels> queues_;
    const void* running_ = nullptr; // owner of the task running (null: none or ownerless)
    bool busy_ = false, quit_ = false;
    std::thread thread_;
};

IOThread& ioThread();

} // namespace ots
