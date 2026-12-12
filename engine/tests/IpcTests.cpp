// The IPC contracts (docs/engine-kernel.md 6.6) and their cost: ports (FIFO, backpressure,
// close), requests (exactly one completion: reply, cancel, timeout or close), events, channels,
// shared buffers, the deterministic tick queue; then latency and throughput measurements, printed
// (measured on this machine, not promised).
#include "phx/kernel/Ipc.hpp"

#include <algorithm>
#include <atomic>
#include <string>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

using namespace phx;
using namespace phx::kernel;
using Clock = std::chrono::steady_clock;

namespace {
int failures = 0;
#define CHECK(...)                                                                                     \
    do {                                                                                               \
        if (!(__VA_ARGS__)) ++failures, std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
    } while (0)

Message msg(u32 type, u64 seq = 0) {
    Message m;
    m.type = type, m.sequence = seq;
    m.payload = {u8(type), u8(seq)};
    return m;
}

void ports() {
    Ipc& ipc = Ipc::get();
    HPort p{}, q{};
    CHECK(ipc.createPort("test.ports", 3, &p) == PHX_OK);
    CHECK(ipc.createPort("test.ports", 3, &q) == PHX_E_BUSY); // names are unique
    HPort found{};
    CHECK(ipc.findPort("test.ports", &found) == PHX_OK && found.value == p.value);
    for (u32 i = 1; i <= 3; ++i) CHECK(ipc.send(p, msg(i)) == PHX_OK);
    CHECK(ipc.send(p, msg(4)) == PHX_E_FULL); // backpressure: refused, not dropped silently
    const auto port = ipc.port(p);
    Message m;
    for (u32 i = 1; i <= 3; ++i) CHECK(port->receive(m, 0) == PHX_OK && m.type == i); // FIFO
    CHECK(port->receive(m, 0) == PHX_E_WOULD_BLOCK);
    CHECK(port->receive(m, 1000000) == PHX_E_TIMEOUT);
    CHECK(ipc.send(p, msg(9)) == PHX_OK);
    std::size_t needed = 0;
    CHECK(port->receive(m, 0, 1, &needed) == PHX_E_BUFFER_TOO_SMALL && needed == 2); // stays queued...
    CHECK(port->receive(m, 0) == PHX_OK && m.type == 9);                            // ...until it fits
    CHECK(port->stats().rejectedFull == 1 && port->stats().highWater == 3);
    CHECK(ipc.closePort(p) == PHX_OK);
    CHECK(ipc.send(p, msg(1)) == PHX_E_STALE_HANDLE && ipc.closePort(p) == PHX_E_STALE_HANDLE);
    CHECK(port->send(msg(1)) == PHX_E_CLOSED); // (one still holding the port object)
    CHECK(ipc.findPort("test.ports", &found) == PHX_E_NOT_FOUND);
}

void requests() {
    Ipc& ipc = Ipc::get();
    HPort p{};
    CHECK(ipc.createPort("test.requests", 16, &p) == PHX_OK);
    const auto port = ipc.port(p);
    // a reply
    std::shared_ptr<Request> r;
    CHECK(ipc.request(p, msg(1), &r) == PHX_OK && r && !r->done());
    std::thread server([&] {
        Message m;
        if (port->receive(m, 5000000000ull) == PHX_OK) ipc.reply(m.correlationId, PHX_OK, {42});
    });
    CHECK(r->wait(5000000000ull) == PHX_OK && r->reply() == std::vector<u8>{42});
    server.join();
    // a cancel wins over a later reply, which is then refused
    CHECK(ipc.request(p, msg(2), &r) == PHX_OK);
    CHECK(r->complete(PHX_E_CANCELLED));
    Message m;
    CHECK(port->receive(m, 0) == PHX_OK);
    CHECK(ipc.reply(m.correlationId, PHX_OK, {}) == PHX_E_CANCELLED && r->result() == PHX_E_CANCELLED);
    // a timeout
    CHECK(ipc.request(p, msg(3), &r) == PHX_OK);
    CHECK(r->wait(1000000) == PHX_E_TIMEOUT);
    CHECK(port->receive(m, 0) == PHX_OK && ipc.reply(m.correlationId, PHX_OK, {}) == PHX_E_CANCELLED);
    // the port closes with requests queued: they complete with PHX_E_CLOSED
    std::shared_ptr<Request> a, b;
    CHECK(ipc.request(p, msg(4), &a) == PHX_OK && ipc.request(p, msg(5), &b) == PHX_OK);
    CHECK(ipc.closePort(p) == PHX_OK);
    CHECK(a->result() == PHX_E_CLOSED && b->result() == PHX_E_CLOSED && a->done() && b->done());
    CHECK(ipc.request(p, msg(6), &a) == PHX_E_STALE_HANDLE); // not accepted: no completion promised
    // exactly one completion under a race between reply and cancel
    HPort race{};
    CHECK(ipc.createPort("", 1024, &race) == PHX_OK);
    const auto rp = ipc.port(race);
    int doubleCompletions = 0;
    for (int i = 0; i < 300; ++i) {
        std::shared_ptr<Request> q;
        ipc.request(race, msg(7), &q);
        Message rm;
        rp->receive(rm, 0);
        std::atomic<int> wins{0};
        std::thread t1([&] { wins += ipc.reply(rm.correlationId, PHX_OK, {}) == PHX_OK; });
        std::thread t2([&] { wins += q->complete(PHX_E_CANCELLED); });
        t1.join(), t2.join();
        doubleCompletions += wins != 1;
    }
    CHECK(doubleCompletions == 0);
    ipc.closePort(race);
}

void events() {
    Ipc& ipc = Ipc::get();
    HPort a{}, b{}, small{};
    CHECK(ipc.createPort("", 8, &a) == PHX_OK && ipc.createPort("", 8, &b) == PHX_OK && ipc.createPort("", 1, &small) == PHX_OK);
    CHECK(ipc.subscribe("train.arrived", a) == PHX_OK && ipc.subscribe("train.arrived", b) == PHX_OK && ipc.subscribe("train.arrived", small) == PHX_OK);
    CHECK(ipc.subscribe("train.arrived", a) == PHX_E_BUSY);
    u32 full = 0;
    CHECK(ipc.publish("train.arrived", msg(1, 1), &full) == 3 && full == 0);
    CHECK(ipc.publish("train.arrived", msg(1, 2), &full) == 2 && full == 1); // the 1-deep port is full: counted
    Message m;
    CHECK(ipc.port(a)->receive(m, 0) == PHX_OK && m.sequence == 1);
    CHECK(ipc.port(a)->receive(m, 0) == PHX_OK && m.sequence == 2); // order kept per publisher
    CHECK(ipc.unsubscribe("train.arrived", b) == PHX_OK && ipc.unsubscribe("train.arrived", b) == PHX_E_NOT_FOUND);
    CHECK(ipc.closePort(a) == PHX_OK); // a closed port leaves its topics
    CHECK(ipc.publish("train.arrived", msg(1, 3)) == 0); // (small is still full, b left)
    CHECK(ipc.publish("nobody.listens", msg(1)) == 0);
    ipc.closePort(b), ipc.closePort(small);
}

void channels() {
    Ipc& ipc = Ipc::get();
    HChannel h{};
    CHECK(ipc.createChannel(sizeof(u64), 5, &h) == PHX_OK); // capacity rounds up to 8
    const auto c = ipc.channel(h);
    CHECK(c && c->capacity() == 8);
    u64 v = 0;
    for (u64 i = 0; i < 8; ++i) CHECK(c->push(&i));
    CHECK(!c->push(&v)); // full
    for (u64 i = 0; i < 8; ++i) CHECK(c->pop(&v) && v == i);
    CHECK(!c->pop(&v));
    // one producer thread, one consumer thread: every value once, in order
    constexpr u64 kN = 200000;
    std::thread producer([&] {
        for (u64 i = 1; i <= kN;)
            if (c->push(&i)) ++i;
    });
    u64 expect = 1, bad = 0;
    while (expect <= kN)
        if (c->pop(&v)) bad += v != expect++;
    producer.join();
    CHECK(bad == 0);
    CHECK(ipc.destroyChannel(h) == PHX_OK && !ipc.channel(h) && ipc.destroyChannel(h) == PHX_E_STALE_HANDLE);
    CHECK(ipc.createChannel(0, 4, &h) == PHX_E_INVALID_ARGUMENT);
}

void sharedBuffers() {
    Ipc& ipc = Ipc::get();
    HSharedBuffer h{};
    CHECK(ipc.createSharedBuffer(sizeof(u64) * 4, &h) == PHX_OK);
    const auto b = ipc.sharedBuffer(h);
    bool fresh = true;
    const u64* r = static_cast<const u64*>(b->acquireLatest(&fresh));
    CHECK(!fresh && r[0] == 0);
    for (u64 i = 1; i <= 3; ++i) {
        u64* w = static_cast<u64*>(b->beginWrite());
        w[0] = i, w[3] = i * 10;
        b->publish();
    }
    r = static_cast<const u64*>(b->acquireLatest(&fresh));
    CHECK(fresh && r[0] == 3 && r[3] == 30); // only the newest (1 and 2 were skipped)
    r = static_cast<const u64*>(b->acquireLatest(&fresh));
    CHECK(!fresh && r[0] == 3);
    // concurrent: the reader never sees a torn snapshot (both words written together)
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        for (u64 i = 100; !stop; ++i) { // (from 100: tell these apart from the snapshots above)
            u64* w = static_cast<u64*>(b->beginWrite());
            w[0] = i, w[1] = ~i;
            b->publish();
        }
    });
    u64 torn = 0;
    for (int i = 0; i < 200000; ++i) {
        const u64* s = static_cast<const u64*>(b->acquireLatest(nullptr));
        torn += s[0] >= 100 && s[1] != ~s[0];
    }
    stop = true;
    writer.join();
    CHECK(torn == 0);
    CHECK(ipc.destroySharedBuffer(h) == PHX_OK);
}

void tickQueue() {
    TickQueue q;
    auto e = [](u64 tick, u32 sender, u64 seq) { return TickQueue::Entry{tick, sender, seq, {u8(seq)}}; };
    // pushed out of order, applied in (tick, sender, sequence) order
    CHECK(q.push(e(12, 2, 1)) == PHX_OK);
    CHECK(q.push(e(11, 9, 1)) == PHX_OK);
    CHECK(q.push(e(12, 1, 7)) == PHX_OK);
    CHECK(q.push(e(12, 1, 3)) == PHX_OK);
    CHECK(q.push(e(15, 1, 8)) == PHX_OK);
    CHECK(q.push(e(12, 1, 3)) == PHX_E_BUSY); // a duplicate
    std::vector<std::string> applied;
    auto apply = [&](const TickQueue::Entry& x, bool late) { applied.push_back(std::to_string(x.targetTick) + "/" + std::to_string(x.sender) + "/" + std::to_string(x.sequence) + (late ? "L" : "")); };
    CHECK(q.drain(10, apply) == 0);
    CHECK(q.drain(12, apply) == 4);
    CHECK((applied == std::vector<std::string>{"11/9/1L", "12/1/3", "12/1/7", "12/2/1"}));
    CHECK(q.push(e(13, 1, 2)) == PHX_E_BUSY); // sender 1 is past sequence 7: an old input
    CHECK(q.push(e(9, 3, 1)) == PHX_OK);      // for a tick already passed: applied at the next boundary, late
    applied.clear();
    CHECK(q.drain(13, apply) == 1 && applied == std::vector<std::string>{"9/3/1L"});
    CHECK(q.size() == 1);
    // the same pushes in another order give the same application order (determinism)
    TickQueue q2;
    q2.push(e(12, 1, 3)), q2.push(e(12, 2, 1)), q2.push(e(11, 9, 1)), q2.push(e(12, 1, 7));
    std::vector<std::string> again;
    q2.drain(12, [&](const TickQueue::Entry& x, bool late) { again.push_back(std::to_string(x.targetTick) + "/" + std::to_string(x.sender) + "/" + std::to_string(x.sequence) + (late ? "L" : "")); });
    CHECK((again == std::vector<std::string>{"11/9/1L", "12/1/3", "12/1/7", "12/2/1"}));
}

// ---- measurements (printed; this machine, this build)
void measure() {
    Ipc& ipc = Ipc::get();
    HPort p{};
    ipc.createPort("", 4096, &p);
    const auto port = ipc.port(p);
    constexpr int kMsgs = 200000;
    std::thread consumer([&] {
        Message m;
        for (int i = 0; i < kMsgs;)
            if (port->receive(m, 1000000000ull) == PHX_OK) ++i;
    });
    auto t0 = Clock::now();
    for (int i = 0; i < kMsgs;)
        if (ipc.send(p, msg(1)) == PHX_OK) ++i;
    consumer.join();
    const double portSec = std::chrono::duration<double>(Clock::now() - t0).count();
    // request round trips
    std::atomic<bool> stop{false};
    std::thread server([&] {
        Message m;
        while (!stop)
            if (port->receive(m, 1000000) == PHX_OK) ipc.reply(m.correlationId, PHX_OK, {});
    });
    constexpr int kTrips = 20000;
    std::vector<double> us;
    us.reserve(kTrips);
    for (int i = 0; i < kTrips; ++i) {
        const auto a = Clock::now();
        std::shared_ptr<Request> r;
        ipc.request(p, msg(2), &r);
        r->wait(~u64(0));
        us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - a).count());
    }
    stop = true;
    server.join();
    std::ranges::sort(us);
    // channel throughput
    HChannel h{};
    ipc.createChannel(sizeof(u64), 4096, &h);
    const auto c = ipc.channel(h);
    constexpr u64 kN = 5000000;
    t0 = Clock::now();
    std::thread prod([&] {
        for (u64 i = 0; i < kN;)
            if (c->push(&i)) ++i;
    });
    u64 v = 0;
    for (u64 i = 0; i < kN;)
        if (c->pop(&v)) ++i;
    prod.join();
    const double chSec = std::chrono::duration<double>(Clock::now() - t0).count();
    std::printf("measured: port %.2f M msg/s (2 threads); request round trip median %.1f us, p99 %.1f us; channel %.1f M elem/s\n", kMsgs / portSec / 1e6,
                us[us.size() / 2], us[us.size() * 99 / 100], double(kN) / chSec / 1e6);
    ipc.closePort(p), ipc.destroyChannel(h);
}

} // namespace

int main() {
    for (auto [name, fn] : {std::pair{"ports", ports}, {"requests", requests}, {"events", events}, {"channels", channels}, {"sharedBuffers", sharedBuffers},
                            {"tickQueue", tickQueue}, {"measure", measure}}) {
        const int before = failures;
        fn();
        std::printf("%s %s\n", failures == before ? "ok  " : "FAIL", name);
    }
    std::printf("ipc: %d failed\n", failures);
    return failures ? 1 : 0;
}
