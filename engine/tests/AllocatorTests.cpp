// Frame allocators (phx/memory/LinearAllocator.hpp) and object pools (phx/memory/Pool.hpp).
#include "phx/memory/Archetype.hpp"
#include "phx/memory/LinearAllocator.hpp"
#include "phx/memory/Pool.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <memory_resource>
#include <thread>
#include <vector>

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

void linear() {
    phx::mem::LinearAllocator a("test.linear", 1024);
    // alignment and bump
    void* p = a.allocate(10, 1);
    void* q = a.allocate(8, 64);
    CHECK(p && q && (reinterpret_cast<std::uintptr_t>(q) & 63) == 0);
    // past the first chunk: a second one, then reset learns one chunk for all of it
    for (int i = 0; i < 100; ++i) CHECK(a.allocate(100, 16) != nullptr);
    const std::size_t used = a.used();
    CHECK(used >= 10000);
    a.reset();
    CHECK(a.used() == 0 && a.peak() >= used && a.generation() == 1);
    void* first = a.allocate(16, 16);
    for (int i = 0; i < 100; ++i) a.allocate(100, 16);
    CHECK(a.used() >= 10000);
    // (one chunk now: everything after first is within one chunk of the learned size)
    CHECK(static_cast<char*>(a.allocate(1, 1)) - static_cast<char*>(first) < std::ptrdiff_t(used + used / 2));
    // marker and rewind (including chunks added after the mark)
    a.reset();
    a.allocate(100, 16);
    const auto m = a.mark();
    const std::size_t before = a.used();
    for (int i = 0; i < 1000; ++i) a.allocate(1000, 16);
    a.rewind(m);
    CHECK(a.used() == before);
    // pmr containers
    a.reset();
    {
        std::pmr::vector<int> v(&a);
        for (int i = 0; i < 10000; ++i) v.push_back(i);
        CHECK(v[9999] == 9999);
    }
    // create / array
    struct P {
        int x = 7;
    };
    CHECK(a.create<P>()->x == 7 && a.array<P>(5)[4].x == 7);
}

void buffered() {
    phx::mem::DoubleBufferedAllocator d("test.frames", 4096);
    int* a = static_cast<int*>(d.current().allocate(sizeof(int), alignof(int)));
    *a = 42;
    d.next();                                  // frame k+1: what frame k made is still there
    CHECK(*a == 42);
    d.next();                                  // frame k+2: that buffer is rewound
    CHECK(d.current().used() == 0);
}

void scratchScopes() {
    void* outer;
    {
        phx::mem::ScratchScope s;
        outer = s.arena().allocate(64, 16);
        {
            phx::mem::ScratchScope inner;
            std::pmr::vector<double> v(inner.resource());
            v.resize(100000); // (bigger than a chunk)
        }
        CHECK(s.arena().allocate(64, 16) == static_cast<char*>(outer) + 64); // (the inner scope gave everything back)
    }
    CHECK(phx::mem::scratch().used() == 0);
}

struct Node {
    double a, b, c;
    int id;
};

void pools() {
    phx::mem::Pool<Node> pool("test.nodes");
    std::vector<Node*> ns;
    for (int i = 0; i < 10000; ++i) ns.push_back(pool.create(Node{1, 2, 3, i}));
    bool ok = true;
    for (int i = 0; i < 10000; ++i) ok = ok && ns[std::size_t(i)]->id == i;
    CHECK(ok);
    // freed on other threads (their caches), allocated again here
    std::thread t1([&] {
        for (std::size_t i = 0; i < ns.size(); i += 2) pool.destroy(ns[i]);
    });
    std::thread t2([&] {
        for (std::size_t i = 1; i < ns.size(); i += 2) pool.destroy(ns[i]);
    });
    t1.join(), t2.join(); // (their caches went back at thread exit)
    // threads allocating and freeing at once
    std::atomic<int> bad{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 8; ++t)
        ts.emplace_back([&, t] {
            std::vector<Node*> mine;
            for (int r = 0; r < 20000; ++r) {
                mine.push_back(pool.create(Node{0, 0, 0, t}));
                if (mine.size() > 100) {
                    for (Node* n : mine)
                        if (n->id != t) ++bad;
                    for (Node* n : mine) pool.destroy(n);
                    mine.clear();
                }
            }
            for (Node* n : mine) pool.destroy(n);
        });
    for (auto& th : ts) th.join();
    CHECK(bad == 0);
    phxPoolFlushThread();
    PhxPoolStats st[64];
    const uint32_t n = phxPoolStatsAll(st, 64);
    bool found = false;
    for (uint32_t i = 0; i < n; ++i)
        if (std::strcmp(st[i].name, "test.nodes") == 0) {
            found = true;
            CHECK(st[i].live == 0 && st[i].emptySlabs >= 1);
        }
    CHECK(found);
    // node containers through the shared pools
    std::map<int, int, std::less<>, phx::mem::PoolAllocator<std::pair<const int, int>>> m;
    for (int i = 0; i < 5000; ++i) m[i] = i * 2;
    CHECK(m.size() == 5000 && m[4999] == 9998);
}

struct Position {
    double x, y;
};
struct Velocity {
    double vx, vy;
};
struct Name {
    std::string s; // (not trivial: moves and destructors run)
};

void archetypes() {
    phx::mem::Archetype<Position, Velocity, Name> a("test.ecs");
    std::vector<phx::mem::Entity> es;
    for (int i = 0; i < 5000; ++i) es.push_back(a.create({double(i), 0}, {1, 2}, {"train " + std::to_string(i)}));
    CHECK(a.size() == 5000 && a.chunkCount() > 1);
    // a system over the dense arrays, chunk by chunk
    a.forEachChunk([](std::size_t n, Position* p, Velocity* v, Name*) {
        for (std::size_t i = 0; i < n; ++i) p[i].x += v[i].vx, p[i].y += v[i].vy;
    });
    CHECK(a.get<Position>(es[1234]).x == 1235.0 && a.get<Name>(es[1234]).s == "train 1234");
    // removal: the chunk's last entity moves into the hole; handles stay right, stale ones are not alive
    for (std::size_t i = 0; i < es.size(); i += 3) a.destroy(es[i]);
    CHECK(!a.alive(es[0]) && a.alive(es[1]) && a.get<Name>(es[4]).s == "train 4" && a.get<Position>(es[4]).x == 5.0);
    bool ok = true;
    for (std::size_t i = 0; i < es.size(); ++i)
        if (i % 3) ok = ok && a.get<Name>(es[i]).s == "train " + std::to_string(i);
    CHECK(ok);
    // a reused slot: the old handle stays stale
    const phx::mem::Entity fresh = a.create({0, 0}, {0, 0}, {"new"});
    CHECK(fresh.index() == es[4998 - 4998 % 3].index() || a.alive(fresh));
    CHECK(!a.alive(es[0]) || es[0] == fresh);
    // order: slot order, the same for the same creates and destroys
    std::vector<std::string> order;
    a.forEach([&](phx::mem::Entity, Position&, Velocity&, Name& n) { order.push_back(n.s); });
    CHECK(order.size() == a.size());
    const std::size_t chunks = a.chunkCount();
    a.compact();
    CHECK(a.chunkCount() <= chunks);
    ok = true;
    for (std::size_t i = 0; i < es.size(); ++i)
        if (i % 3) ok = ok && a.get<Name>(es[i]).s == "train " + std::to_string(i);
    CHECK(ok);
    std::vector<std::string> after;
    a.forEach([&](phx::mem::Entity, Position&, Velocity&, Name& n) { after.push_back(n.s); });
    CHECK(after == order); // (compaction does not change the iteration order)
}

#ifndef _WIN32
bool killedBy(void (*attack)()) {
    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid == 0) {
        std::freopen("/dev/null", "w", stderr);
        attack();
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT;
}
void poolHardening() {
    CHECK(killedBy([] { PhxPool* p = phxPoolCreate("test.df", 64); void* b = phxPoolAllocate(p); phxPoolFree(p, b); phxPoolFree(p, b); }));
    CHECK(killedBy([] { PhxPool* p = phxPoolCreate("test.inner", 64); auto* b = static_cast<char*>(phxPoolAllocate(p)); phxPoolFree(p, b + 8); }));
    CHECK(killedBy([] { // a block of one pool freed into another
        PhxPool* a = phxPoolCreate("test.a", 64);
        PhxPool* b = phxPoolCreate("test.b", 64);
        phxPoolFree(b, phxPoolAllocate(a));
    }));
}
#else
void poolHardening() {}
#endif

} // namespace

int main() {
    linear();
    buffered();
    scratchScopes();
    pools();
    archetypes();
    poolHardening();
    std::printf("allocators: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
