#pragma once
// In-process IPC (docs/engine-kernel.md 6.6): explicit contracts between modules of one process.
// Not a security boundary: every module shares the address space.
//
//  * Port: a named endpoint with a bounded MPSC queue. send copies the message in; a full queue
//    answers PHX_E_FULL (backpressure: nothing is dropped silently); a closed port PHX_E_CLOSED.
//    FIFO per port.
//  * Request/reply: a request is a message with a correlation id and a completion that ends
//    exactly once — reply, cancel, timeout or the port closing (PHX_E_CLOSED); later attempts see
//    it finished. Only accepted requests (send succeeded) are covered; whether the receiver's side
//    effects happened exactly once is not promised.
//  * Events: publish(topic) copies the message to every port subscribed to the topic; order is
//    kept per publisher (and per port), not across publishers.
//  * Channel: a lock-free single-producer / single-consumer ring of fixed-size elements.
//  * SharedBuffer: the latest snapshot of a fixed-size block (phx::TripleBuffer): the writer
//    publishes whole snapshots, the reader takes the newest; intermediate ones may be skipped.
//  * TickQueue: deterministic simulation input, applied at step boundaries in (targetTick,
//    sender, sequence) order; input for a tick already passed is applied at the next boundary
//    and reported late.
#include "phx/abi/Handle.h"
#include "phx/core/TripleBuffer.hpp"
#include "phx/core/Types.hpp"

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace phx::kernel {

struct Message {
    u32 type = 0, sender = 0, flags = 0;
    u64 sequence = 0, targetTick = 0, correlationId = 0; // correlationId != 0: a request
    u64 sentAtNs = 0, traceId = 0; // (set by Port::send: the profiler's queue latency and flow id)
    std::vector<u8> payload;
};

class Request;

class Port {
public:
    Port(std::string name, u32 capacity);
    PhxResult send(Message m, std::shared_ptr<Request> request = nullptr);
    // Waits up to timeoutNs (0: just look) for a message. A message whose payload exceeds
    // maxPayload stays queued: PHX_E_BUFFER_TOO_SMALL with *needed set.
    PhxResult receive(Message& out, u64 timeoutNs, std::size_t maxPayload = ~std::size_t(0), std::size_t* needed = nullptr);
    void close(); // refuses new messages, completes queued requests with PHX_E_CLOSED
    [[nodiscard]] const std::string& name() const { return name_; }
    [[nodiscard]] u32 capacity() const { return capacity_; }
    [[nodiscard]] std::size_t depth() const;
    [[nodiscard]] bool closed() const;
    struct Stats {
        u64 sent = 0, received = 0, rejectedFull = 0, highWater = 0;
    };
    [[nodiscard]] Stats stats() const;

private:
    std::string name_;
    u32 capacity_;
    u32 profileName_; // the port's interned name (profiler)
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::pair<Message, std::shared_ptr<Request>>> queue_;
    bool closed_ = false;
    Stats stats_{};
};

// A request's completion: exactly one of reply / cancel / timeout / close wins.
class Request {
public:
    explicit Request(u64 id);
    // First completion wins; false if it was already complete.
    bool complete(PhxResult result, std::vector<u8> reply = {});
    // Waits for the completion; on timeout completes it with PHX_E_TIMEOUT itself.
    PhxResult wait(u64 timeoutNs);
    [[nodiscard]] bool done() const;
    [[nodiscard]] PhxResult result() const;
    [[nodiscard]] std::vector<u8> reply() const;
    [[nodiscard]] u64 id() const { return id_; }

private:
    u64 id_, createdNs_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool done_ = false;
    PhxResult result_ = PHX_OK;
    std::vector<u8> reply_;
};

class Channel {
public:
    Channel(u32 elementSize, u32 capacity); // capacity rounded up to a power of two
    bool push(const void* element);          // producer thread only; false: full
    bool pop(void* element);                 // consumer thread only; false: empty
    [[nodiscard]] u32 elementSize() const { return elementSize_; }
    [[nodiscard]] u32 capacity() const { return mask_ + 1; }
    [[nodiscard]] u32 size() const;

private:
    u32 elementSize_, mask_;
    std::vector<u8> storage_;
    alignas(kCacheLine) std::atomic<u32> head_{0}; // next to read (consumer)
    alignas(kCacheLine) std::atomic<u32> tail_{0}; // next to write (producer)
};

class SharedBuffer {
public:
    explicit SharedBuffer(u32 size);
    void* beginWrite();          // writer thread only
    void publish();
    const void* acquireLatest(bool* fresh); // reader thread only; the newest published block
    [[nodiscard]] u32 size() const { return size_; }

private:
    u32 size_;
    TripleBuffer<std::vector<u8>> buffer_;
};

class TickQueue {
public:
    struct Entry {
        u64 targetTick = 0;
        u32 sender = 0;
        u64 sequence = 0;
        std::vector<u8> payload;
    };
    // Rejects an exact duplicate (sender, sequence) with PHX_E_BUSY.
    PhxResult push(Entry e);
    // Applies (in order) every entry due at `tick` — targetTick ≤ tick — and reports whether it
    // was late (targetTick < tick). Returns how many were applied.
    std::size_t drain(u64 tick, const std::function<void(const Entry&, bool late)>& apply);
    [[nodiscard]] std::size_t size() const;

private:
    mutable std::mutex mutex_;
    std::map<std::tuple<u64, u32, u64>, Entry> entries_;
    std::map<u32, u64> lastSequence_; // per sender (duplicates)
};

// The process's IPC registry: ports (by handle and name), requests in flight (by correlation
// id), topic subscriptions, channels, shared buffers.
class Ipc {
public:
    static Ipc& get();
    PhxResult createPort(const std::string& name, u32 capacity, HPort* out);
    PhxResult closePort(HPort port); // completes its requests with PHX_E_CLOSED, frees the handle
    PhxResult findPort(const std::string& name, HPort* out) const;
    std::shared_ptr<Port> port(HPort h) const;
    PhxResult send(HPort to, Message m);
    // Sends a request; `out` is its completion.
    PhxResult request(HPort to, Message m, std::shared_ptr<Request>* out);
    PhxResult reply(u64 correlationId, PhxResult result, std::vector<u8> data);
    PhxResult subscribe(const std::string& topic, HPort port);
    PhxResult unsubscribe(const std::string& topic, HPort port);
    // Delivered to every subscriber with room; returns how many got it (full ones are counted).
    u32 publish(const std::string& topic, const Message& m, u32* full = nullptr);

    PhxResult createChannel(u32 elementSize, u32 capacity, HChannel* out);
    std::shared_ptr<Channel> channel(HChannel h) const;
    PhxResult destroyChannel(HChannel h);
    PhxResult createSharedBuffer(u32 size, HSharedBuffer* out);
    std::shared_ptr<SharedBuffer> sharedBuffer(HSharedBuffer h) const;
    PhxResult destroySharedBuffer(HSharedBuffer h);

    struct PortInfo {
        std::string name;
        u32 capacity;
        std::size_t depth;
        Port::Stats stats;
    };
    [[nodiscard]] std::vector<PortInfo> ports() const;

private:
    Ipc();
    mutable std::mutex mutex_;
    struct Tables;
    std::unique_ptr<Tables> t_;
    std::atomic<u64> nextCorrelation_{1};
};

} // namespace phx::kernel
