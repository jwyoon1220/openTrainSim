// The PHX general-purpose heap (phx/memory/Heap.h): size classes and alignment, zeroing,
// reallocation, usable sizes, large and huge allocations, frees from other threads (thread caches
// flushed back to the right arena), purging after the decay, the C library's pointers handed
// back, and — where it is the process's malloc — that malloc / new really come here.
#include "phx/memory/Heap.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

#if defined(__linux__) && defined(__GLIBC__)
extern "C" void* __libc_malloc(size_t);
#endif
#ifndef _WIN32
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

static int failures = 0;
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        if (!(x)) {                                                                                                    \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                                          \
            ++failures;                                                                                                \
        }                                                                                                              \
    } while (false)

namespace {
bool aligned(const void* p, std::size_t a) { return (std::uintptr_t(p) & (a - 1)) == 0; }

void sizesAndAlignment() {
    // every size up to 64 KiB (stepping), written fully, then freed
    std::vector<void*> ps;
    for (std::size_t s = 1; s <= 65536; s += (s < 512 ? 1 : s < 4096 ? 7 : 61)) {
        void* p = phxHeapAllocate(s, 0);
        CHECK(p && aligned(p, 16));
        CHECK(phxHeapOwns(p));
        CHECK(phxHeapUsableSize(p) >= s);
        std::memset(p, 0xAB, s);
        ps.push_back(p);
    }
    for (void* p : ps) phxHeapFree(p);
    // alignments from 16 to 2 MiB, small and large
    for (std::size_t a = 16; a <= (std::size_t(2) << 20); a <<= 1)
        for (std::size_t s : {std::size_t(1), std::size_t(100), std::size_t(5000), std::size_t(70000)}) {
            void* p = phxHeapAllocate(s, a);
            CHECK(p && aligned(p, a));
            std::memset(p, 1, s);
            phxHeapFree(p);
        }
}

void zeroAndRealloc() {
    // memory dirtied and freed, then asked for zeroed: all zero
    for (std::size_t s : {std::size_t(24), std::size_t(3000), std::size_t(40000), std::size_t(3) << 20}) {
        void* d = phxHeapAllocate(s, 0);
        std::memset(d, 0xFF, s);
        phxHeapFree(d);
        auto* z = static_cast<unsigned char*>(phxHeapAllocateZeroed(s));
        bool zero = true;
        for (std::size_t i = 0; i < s && zero; ++i) zero = z[i] == 0;
        CHECK(zero);
        phxHeapFree(z);
    }
    // realloc keeps the content across classes, large and huge
    auto* p = static_cast<unsigned char*>(phxHeapAllocate(10, 0));
    for (int i = 0; i < 10; ++i) p[i] = static_cast<unsigned char>(i);
    for (std::size_t s : {std::size_t(100), std::size_t(20000), std::size_t(5) << 20, std::size_t(12) << 20, std::size_t(50)}) {
        p = static_cast<unsigned char*>(phxHeapReallocate(p, s));
        CHECK(p);
        bool same = true;
        for (int i = 0; i < 10; ++i) same = same && p[i] == i;
        CHECK(same);
    }
    phxHeapFree(p);
}

void hugeAndLarge() {
    void* h = phxHeapAllocate(std::size_t(40) << 20, 0); // huge: its own mapping
    CHECK(h && phxHeapOwns(h) && phxHeapUsableSize(h) >= (std::size_t(40) << 20));
    std::memset(h, 7, std::size_t(40) << 20);
    phxHeapFree(h);
    std::vector<void*> ls;
    for (int i = 0; i < 64; ++i) ls.push_back(phxHeapAllocate(std::size_t(100000 + i * 4096), 0));
    for (std::size_t i = 0; i < ls.size(); i += 2) phxHeapFree(ls[i]); // holes, then coalesced
    for (std::size_t i = 1; i < ls.size(); i += 2) phxHeapFree(ls[i]);
}

// Threads allocate, hand half of their objects to other threads to free, and check their content.
void threads() {
    constexpr int kThreads = 8, kRounds = 20000;
    std::vector<std::atomic<void*>> mailbox(kThreads * 64);
    for (auto& m : mailbox) m = nullptr;
    std::atomic<int> bad{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t)
        ts.emplace_back([&, t] {
            std::mt19937 rng{unsigned(t)};
            std::vector<std::pair<unsigned char*, std::size_t>> mine;
            for (int r = 0; r < kRounds; ++r) {
                const std::size_t s = std::size_t(1) << (rng() % 16);
                auto* p = static_cast<unsigned char*>(phxHeapAllocate(s + rng() % s, 0));
                const std::size_t n = s;
                std::memset(p, t + 1, n);
                if (rng() % 2) { // to another thread's mailbox (it frees it)
                    const std::size_t slot = rng() % mailbox.size();
                    if (void* old = mailbox[slot].exchange(p)) phxHeapFree(old);
                } else {
                    mine.emplace_back(p, n);
                }
                if (mine.size() > 256 || (rng() % 64) == 0) {
                    for (auto [q, qn] : mine) {
                        for (std::size_t i = 0; i < qn; i += 97)
                            if (q[i] != t + 1) ++bad;
                        phxHeapFree(q);
                    }
                    mine.clear();
                }
            }
            for (auto [q, qn] : mine) phxHeapFree(q);
        });
    for (auto& th : ts) th.join();
    for (auto& m : mailbox)
        if (void* p = m.exchange(nullptr)) phxHeapFree(p);
    CHECK(bad == 0);
}

void purge() {
    PhxHeapStats before;
    phxHeapStats(&before);
    std::vector<void*> ps;
    for (int i = 0; i < 32; ++i) {
        ps.push_back(phxHeapAllocate(std::size_t(1) << 20, 0));
        std::memset(ps.back(), 1, std::size_t(1) << 20); // (touched: dirty once freed)
    }
    for (void* p : ps) phxHeapFree(p);
    phxHeapSetDecayMs(0);
    phxHeapMaintain(0);
    PhxHeapStats after;
    phxHeapStats(&after);
    CHECK(after.purged >= before.purged + (std::size_t(16) << 20)); // the freed megabytes went back
    phxHeapSetDecayMs(1000);
}

// Tags: allocations counted under the thread's tag, live bytes known at free from any thread;
// full tracking groups live allocations by call site.
void tagsAndTracking() {
    const uint32_t tag = phxHeapTagRegister("test.tags");
    CHECK(tag != 0 && phxHeapTagRegister("test.tags") == tag);
    std::vector<void*> ps;
    ps.reserve(100); // (before the tag: only the 100 blocks below are its)
    const char* lv = std::getenv("PHX_HEAP_HARDEN");
    const bool hardened = !(lv && lv[0] == '0');
    const uint64_t each = hardened ? 1000 : phxHeapUsableSize(phxHeapAllocate(1000, 0)); // (unhardened: whole slots)
    const uint32_t old = phxHeapTagSet(tag);
    phxHeapSetTracking(2);
    for (int i = 0; i < 100; ++i) ps.push_back(phxHeapAllocate(1000, 0));
    phxHeapSetTracking(1);
    phxHeapTagSet(old);
    auto find = [&] {
        PhxHeapTagStats st[256];
        const uint32_t n = phxHeapTagStats(st, 256);
        for (uint32_t i = 0; i < n; ++i)
            if (st[i].tag == tag) return st[i];
        return PhxHeapTagStats{};
    };
    PhxHeapTagStats t = find();
    // (+ the stack-bounds query's own, freed again: unhardened, those frees are not attributable)
    CHECK(t.allocations >= 100 && (hardened ? t.liveBytes == 100 * each : t.liveBytes >= 100 * each));
    PhxHeapSite sites[8];
    const uint32_t ns = phxHeapTopSites(sites, 8);
    CHECK(ns >= 1 && sites[0].tag == tag && sites[0].count == 100 && sites[0].bytes == 100 * each && sites[0].frames >= 1);
    std::thread([&] { // freed on another thread: still that tag's
        for (void* p : ps) phxHeapFree(p);
    }).join();
    t = find();
    CHECK(t.frees >= 100 && (!hardened || t.liveBytes == 0));
    uint64_t count = 1, bytes = 1;
    phxHeapTrackedTotals(&count, &bytes);
    CHECK(phxHeapTopSites(sites, 8) == 0 || sites[0].tag != tag);
}

// Random operations from several threads (malloc / calloc / realloc / aligned / free, blocks
// handed between threads), every block filled with a pattern of its own and checked before it is
// changed or freed. PHX_HEAP_FUZZ_SECONDS (default 1.5) per run.
void fuzz() {
    const char* e = std::getenv("PHX_HEAP_FUZZ_SECONDS");
    const double seconds = e ? std::atof(e) : 1.5;
    std::atomic<long> bad{0}, ops{0};
    std::vector<std::atomic<void*>> shared(256);
    for (auto& s : shared) s = nullptr;
    struct Header { // at the start of every fuzz block (16 bytes)
        std::size_t size;
        std::uint32_t seed, pad;
    };
    auto fill = [](void* p, std::size_t size, std::uint32_t seed) {
        auto* h = static_cast<Header*>(p);
        h->size = size, h->seed = seed;
        auto* b = static_cast<unsigned char*>(p);
        for (std::size_t i = sizeof(Header); i < size; ++i) b[i] = static_cast<unsigned char>(seed + i * 31);
    };
    auto check = [&](void* p) {
        const auto* h = static_cast<const Header*>(p);
        const auto* b = static_cast<const unsigned char*>(p);
        for (std::size_t i = sizeof(Header); i < h->size; i += 1 + i / 64)
            if (b[i] != static_cast<unsigned char>(h->seed + i * 31)) return ++bad, false;
        return true;
    };
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t)
        ts.emplace_back([&, t] {
            std::mt19937 r{unsigned(1234 + t)};
            std::vector<void*> mine;
            while (std::chrono::steady_clock::now() < until) {
                for (int k = 0; k < 1000; ++k, ++ops) {
                    const unsigned op = r() % 100;
                    const std::size_t size = sizeof(Header) + (r() % 8 == 0 ? r() % 200000 : r() % 512);
                    if (op < 35) { // allocate (plain, zeroed, aligned)
                        void* p = op < 25 ? std::malloc(size) : op < 30 ? std::calloc(1, size) : phxHeapAllocate(size, std::size_t(16) << (r() % 8));
                        if (op >= 25 && op < 30)
                            for (std::size_t i = 0; i < size; i += 61)
                                if (static_cast<unsigned char*>(p)[i]) ++bad;
                        fill(p, size, r());
                        mine.push_back(p);
                    } else if (op < 55 && !mine.empty()) { // free
                        const std::size_t i = r() % mine.size();
                        check(mine[i]);
                        std::free(mine[i]);
                        mine[i] = mine.back(), mine.pop_back();
                    } else if (op < 75 && !mine.empty()) { // realloc: the old content kept
                        const std::size_t i = r() % mine.size();
                        check(mine[i]);
                        const Header old = *static_cast<Header*>(mine[i]);
                        void* q = std::realloc(mine[i], size);
                        const std::size_t keep = std::min(old.size, size);
                        const auto* b = static_cast<const unsigned char*>(q);
                        for (std::size_t j = sizeof(Header); j < keep; j += 1 + j / 64)
                            if (b[j] != static_cast<unsigned char>(old.seed + j * 31)) ++bad;
                        fill(q, size, r());
                        mine[i] = q;
                    } else if (!mine.empty()) { // hand one to another thread, take one
                        const std::size_t i = r() % mine.size();
                        void* in = shared[r() % shared.size()].exchange(mine[i]);
                        if (in) check(in), mine[i] = in;
                        else mine[i] = mine.back(), mine.pop_back();
                    }
                    if (mine.size() > 2000) {
                        check(mine.back());
                        std::free(mine.back());
                        mine.pop_back();
                    }
                }
            }
            for (void* p : mine) check(p), std::free(p);
        });
    for (auto& th : ts) th.join();
    for (auto& s : shared)
        if (void* p = s.exchange(nullptr)) check(p), std::free(p);
    CHECK(bad == 0);
    std::printf("fuzz: %ld operations\n", ops.load());
}

void processMalloc() {
    PhxHeapStats s;
    phxHeapStats(&s);
    if (!s.replacesMalloc) return;
    // malloc and new come here
    void* m = std::malloc(100);
    CHECK(phxHeapOwns(m));
    std::free(m);
    auto* n = new int[1000];
    CHECK(phxHeapOwns(n));
    delete[] n;
#if defined(__linux__) && defined(__GLIBC__)
    // the C library's own block, freed through free(): handed back to it
    void* c = __libc_malloc(64);
    CHECK(!phxHeapOwns(c));
    std::free(c);
    phxHeapStats(&s);
    CHECK(s.foreignFrees >= 1);
#endif
}
#ifndef _WIN32
// Each attack runs in a child process; the heap must kill it (abort, or a fault on a guard page).
bool killedBy(void (*attack)()) {
    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid == 0) {
        std::freopen("/dev/null", "w", stderr);
        attack();
        _exit(0); // survived: the attack went unnoticed
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFSIGNALED(st) && (WTERMSIG(st) == SIGABRT || WTERMSIG(st) == SIGSEGV || WTERMSIG(st) == SIGBUS);
}
volatile unsigned char sink;
void hardening() {
    if (const char* e = std::getenv("PHX_HEAP_HARDEN"); e && e[0] == '0') return;
    // overflow one byte past a small object
    CHECK(killedBy([] { auto* p = static_cast<unsigned char*>(phxHeapAllocate(40, 0)); p[phxHeapUsableSize(p)] ^= 0xFF; phxHeapFree(p); }));
    // overflow past a large run
    CHECK(killedBy([] { auto* p = static_cast<unsigned char*>(phxHeapAllocate(50000, 0)); p[phxHeapUsableSize(p)] ^= 0xFF; phxHeapFree(p); }));
    // double free, small and large and huge
    CHECK(killedBy([] { void* p = phxHeapAllocate(64, 0); phxHeapFree(p); phxHeapFree(p); }));
    CHECK(killedBy([] { void* p = phxHeapAllocate(70000, 0); phxHeapFree(p); phxHeapFree(p); }));
    CHECK(killedBy([] { phxHeapSetDeferred(1); void* p = phxHeapAllocate(std::size_t(20) << 20, 0); phxHeapFree(p); phxHeapFree(p); }));
    // free of a pointer inside an object
    CHECK(killedBy([] { auto* p = static_cast<unsigned char*>(phxHeapAllocate(128, 0)); phxHeapFree(p + 16); }));
    // use after free: a forged free-list link (points at the stack) must not be handed out
    CHECK(killedBy([] {
        phxHeapFlushThread(); // (the cache may hold other arenas' objects, freed here by the earlier tests)
        void* keep = phxHeapAllocate(48, 0); // (keeps the slab from being freed when a, b go back)
        (void)keep;
        void* a = phxHeapAllocate(48, 0);
        void* b = phxHeapAllocate(48, 0);
        phxHeapFree(a), phxHeapFree(b);
        phxHeapFlushThread(); // (into the slab's free list)
        static unsigned char target[64];
        void* forged = target;
        std::memcpy(b, &forged, sizeof forged);
        std::memcpy(a, &forged, sizeof forged);
        for (int i = 0; i < 200000; ++i) // (until that slab is reached)
            if (phxHeapAllocate(48, 0) == target) return; // (handed out: unnoticed)
    }));
    // one byte past the requested size, inside the size class's slack (33 bytes in a 48-byte slot)
    CHECK(killedBy([] { auto* p = static_cast<unsigned char*>(phxHeapAllocate(33, 0)); p[33] = 0; phxHeapFree(p); }));
    // ... and past a huge allocation's requested size (inside its last page)
    CHECK(killedBy([] { auto* p = static_cast<unsigned char*>(phxHeapAllocate((std::size_t(9) << 20) + 5, 0)); p[(std::size_t(9) << 20) + 5] ^= 1; phxHeapFree(p); }));
    // a double free whose canary was rewritten meanwhile: the out-of-band live bit still knows
    CHECK(killedBy([] { auto* p = static_cast<unsigned char*>(phxHeapAllocate(64, 0)); phxHeapFree(p); std::memset(p, 0, 64); phxHeapFree(p); }));
    // level 2: a write after free into a quarantined object is caught when it leaves quarantine
    CHECK(killedBy([] {
        auto* p = static_cast<unsigned char*>(phxHeapAllocate(100, 0));
        phxHeapFree(p);
        p[10] = 1;
        phxHeapFlushThread(); // (the quarantine drains: its poison is checked)
    }) == (std::getenv("PHX_HEAP_HARDEN") && std::getenv("PHX_HEAP_HARDEN")[0] == '2'));
    // running off the end of a huge allocation hits its guard page
    CHECK(killedBy([] { auto* p = static_cast<unsigned char*>(phxHeapAllocate(std::size_t(10) << 20, 0)); sink = p[phxHeapUsableSize(p) + 100]; }));
}
#else
void hardening() {}
#endif
} // namespace

int main() {
    sizesAndAlignment();
    zeroAndRealloc();
    hugeAndLarge();
    threads();
    purge();
    tagsAndTracking();
    PhxHeapStats ms;
    phxHeapStats(&ms);
    if (ms.replacesMalloc) fuzz(); // (malloc / free must be the heap's: phxHeapAllocate's blocks are freed with free)
    processMalloc();
    hardening();
    PhxHeapStats s;
    phxHeapStats(&s);
    std::printf("heap: %s, %u arenas, %u segments, mapped %.1f MiB, purged %.1f MiB, %llu allocations\n", failures ? "FAILED" : "ok", s.arenas, s.segments,
                double(s.mapped) / 1048576.0, double(s.purged) / 1048576.0, (unsigned long long)s.allocations);
    return failures ? 1 : 0;
}
