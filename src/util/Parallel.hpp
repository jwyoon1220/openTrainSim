#pragma once

#include "util/ThreadPool.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>

namespace ots {

// fn(i) for every i in [0, count) on the pool's workers and the calling thread, items taken one
// at a time; returns when all are done. No pool: on the calling thread alone. `fn` must only
// write what item i owns. Helpers still queued when the caller has run out of items are taken
// back (a busy pool does not hold the caller up).
template <class F>
void parallelFor(ThreadPool* pool, std::size_t count, F&& fn, JobPriority priority = JobPriority::Critical) {
    if (count == 0) return;
    if (!pool || count < 2 || pool->size() == 0) {
        for (std::size_t i = 0; i < count; ++i) fn(i);
        return;
    }
    struct State {
        std::atomic<std::size_t> next{0};
        std::size_t left = 0; // helpers not finished (under the mutex)
        std::mutex mutex;
        std::condition_variable done;
    };
    auto st = std::make_shared<State>();
    auto work = [st, &fn, count] {
        for (std::size_t i; (i = st->next.fetch_add(1, std::memory_order_relaxed)) < count;) fn(i);
    };
    const std::size_t helpers = std::min<std::size_t>(count - 1, pool->size());
    st->left = helpers;
    std::vector<JobTicket> tickets;
    tickets.reserve(helpers);
    for (std::size_t h = 0; h < helpers; ++h)
        tickets.push_back(pool->submit(
            [st, work] {
                work();
                std::lock_guard lock(st->mutex);
                if (--st->left == 0) st->done.notify_all();
            },
            priority));
    work();
    for (const JobTicket& t : tickets)
        if (pool->cancel(t)) { // never started: nothing left for it
            std::lock_guard lock(st->mutex);
            --st->left;
        }
    std::unique_lock lock(st->mutex);
    st->done.wait(lock, [&] { return st->left == 0; });
}

} // namespace ots
