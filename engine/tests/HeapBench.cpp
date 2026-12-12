// Allocator benchmark (not a test): malloc / free latency (P50 / P95 / P99 / P99.9, sampled),
// throughput, RSS and its peak, the number of mappings, and — when the PHX heap is malloc — its
// thread-cache hit rate, lock contention, size classes raised by the canary and fragmentation.
// One JSON line on stdout, so a script can run it many times per configuration:
//
//     PHX_HEAP=system phx_heap_bench        (glibc)
//     PHX_HEAP_HARDEN=0|1|2 phx_heap_bench  (the PHX heap at a hardening level)
//
// Workload: sizes from a skewed distribution (most 16-256 B, some to 64 KiB, a few to 1 MiB),
// a window of live blocks per thread, 30% of frees on another thread (a shared mailbox), the
// content written and checked.
#include "phx/memory/Heap.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <latch>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if defined(__x86_64__)
#include <x86intrin.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;

inline unsigned long long ticks() {
#if defined(__x86_64__)
    return __rdtsc();
#else
    return (unsigned long long)Clock::now().time_since_epoch().count();
#endif
}

std::size_t sizeFor(std::mt19937_64& r) {
    const unsigned x = unsigned(r() % 1000);
    if (x < 700) return 16 + r() % 240;          // small
    if (x < 950) return 256 + r() % 3840;        // medium
    if (x < 998) return 4096 + r() % 61440;      // large-ish
    return 65536 + r() % (std::size_t(1) << 20); // large
}

struct Samples {
    std::vector<unsigned> alloc, free;
};

long statusKb(const char* key) {
    std::ifstream f("/proc/self/status");
    std::string line;
    while (std::getline(f, line))
        if (line.rfind(key, 0) == 0) return std::atol(line.c_str() + std::strlen(key));
    return -1;
}
long mappings() {
    std::ifstream f("/proc/self/maps");
    long n = 0;
    std::string line;
    while (std::getline(f, line)) ++n;
    return n;
}

} // namespace

int main(int argc, char** argv) {
    const int threads = argc > 1 ? std::atoi(argv[1]) : 8;
    const long ops = argc > 2 ? std::atol(argv[2]) : 1000000; // per thread
    constexpr std::size_t kWindow = 4096;
    std::vector<std::atomic<void*>> mailbox(4096);
    for (auto& m : mailbox) m = nullptr;
    std::vector<Samples> samples(static_cast<std::size_t>(threads));
    std::atomic<long> bad{0};
    // the TSC rate (for ns)
    const auto c0 = Clock::now();
    const auto t0 = ticks();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const double nsPerTick = double(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - c0).count()) / double(ticks() - t0);

    const auto start = Clock::now();
    // the measurements while the blocks are live (after every thread's operations, before the frees)
    std::latch done(threads), go(1);
    std::vector<std::thread> ts;
    for (int t = 0; t < threads; ++t)
        ts.emplace_back([&, t] {
            std::mt19937_64 r(std::uint64_t(t) * 7919 + 1);
            Samples& s = samples[std::size_t(t)];
            s.alloc.reserve(std::size_t(ops / 16 + 1)), s.free.reserve(std::size_t(ops / 16 + 1));
            std::vector<std::pair<unsigned char*, std::size_t>> live(kWindow, {nullptr, 0});
            for (long i = 0; i < ops; ++i) {
                auto& slot = live[r() % kWindow];
                if (slot.first) { // free it (here, or hand it to another thread's mailbox)
                    const unsigned char want = static_cast<unsigned char>(slot.second);
                    if (slot.first[0] != want || slot.first[slot.second - 1] != want) ++bad;
                    if (r() % 10 < 3) {
                        if (void* old = mailbox[r() % mailbox.size()].exchange(slot.first)) std::free(old);
                    } else {
                        const auto a = ticks();
                        std::free(slot.first);
                        if ((i & 15) == 0) s.free.push_back(unsigned(ticks() - a));
                    }
                    slot = {nullptr, 0};
                }
                const std::size_t n = sizeFor(r);
                const auto a = ticks();
                auto* p = static_cast<unsigned char*>(std::malloc(n));
                if ((i & 15) == 0) s.alloc.push_back(unsigned(ticks() - a));
                std::memset(p, static_cast<unsigned char>(n), n); // (all of it: real code writes what it asks for; RSS then compares)
                slot = {p, n};
            }
            done.count_down();
            go.wait();
            for (auto& [p, n] : live) std::free(p);
        });
    done.wait();
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    const long rss = statusKb("VmRSS:"), rssPeak = statusKb("VmHWM:"), maps = mappings();
    PhxHeapStats h{};
    phxHeapStats(&h);
    go.count_down();
    for (auto& th : ts) th.join();
    for (auto& m : mailbox)
        if (void* p = m.exchange(nullptr)) std::free(p);

    auto pct = [&](bool alloc) {
        std::vector<unsigned> all;
        for (const Samples& s : samples) all.insert(all.end(), (alloc ? s.alloc : s.free).begin(), (alloc ? s.alloc : s.free).end());
        std::sort(all.begin(), all.end());
        auto at = [&](double q) { return all.empty() ? 0.0 : double(all[std::min(all.size() - 1, std::size_t(q * double(all.size())))]) * nsPerTick; };
        return std::to_string(at(0.5)) + "," + std::to_string(at(0.95)) + "," + std::to_string(at(0.99)) + "," + std::to_string(at(0.999));
    };
    const char* heap = h.replacesMalloc ? "phx" : "system";
    const double used = double(h.smallAllocated + h.largeAllocated + h.hugeAllocated);
    std::printf("{\"heap\":\"%s\",\"harden\":%u,\"threads\":%d,\"ops\":%ld,\"seconds\":%.4f,\"mopsPerSec\":%.3f,"
                "\"allocNs\":[%s],\"freeNs\":[%s],\"rssKb\":%ld,\"rssPeakKb\":%ld,\"mappings\":%ld,"
                "\"mappedKb\":%llu,\"activeKb\":%llu,\"dirtyKb\":%llu,\"smallKb\":%llu,\"largeKb\":%llu,\"hugeKb\":%llu,\"tcacheHitRate\":%.4f,\"lockContended\":%llu,\"classBumpRate\":%.4f,\"externalFragmentation\":%.4f,\"bad\":%ld}\n",
                heap, h.hardenLevel, threads, ops, seconds, double(ops) * threads / seconds / 1e6, pct(true).c_str(), pct(false).c_str(), rss,
                rssPeak, maps, (unsigned long long)h.mapped / 1024, (unsigned long long)h.active / 1024, (unsigned long long)h.dirty / 1024,
                (unsigned long long)h.smallAllocated / 1024, (unsigned long long)h.largeAllocated / 1024, (unsigned long long)h.hugeAllocated / 1024, h.tcacheHits + h.tcacheMisses ? double(h.tcacheHits) / double(h.tcacheHits + h.tcacheMisses) : 0.0,
                (unsigned long long)h.lockContended, h.allocations ? double(h.classBumps) / double(h.allocations) : 0.0,
                h.active ? 1.0 - used / double(h.active) : 0.0, bad.load());
    return bad ? 1 : 0;
}
