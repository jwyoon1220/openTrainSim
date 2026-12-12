#include "phx/kernel/Ipc.hpp"
#include "phx/memory/Pool.hpp"
#include "phx/profile/Profiler.hpp"

#include "phx/executive/HandleTable.hpp"
#include "phx/executive/ObjectManager.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <unordered_map>

namespace phx::kernel {

using executive::HandleTable;
using executive::ObjectManager;

// ---------------------------------------------------------------- Request

Request::Request(u64 id) : id_(id), createdNs_(profile::now()) {}

bool Request::complete(PhxResult result, std::vector<u8> reply) {
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
        if (done_) return false;
        done_ = true, result_ = result, reply_ = std::move(reply);
    }
    if (profile::mode() == PHX_PROFILE_TRACE) // the round trip, on the completing thread (arg: correlation, arg2: ns)
        profile::record(PHX_EV_INSTANT, PHX_PROFILE_NAME("ipc.requestDone"), profile::now(), 0, id_, profile::now() - createdNs_);
    cv_.notify_all();
    return true;
}

PhxResult Request::wait(u64 timeoutNs) {
    PHX_PROFILE_WAIT("ipc request");
    {
        std::unique_lock lock(mutex_);
        if (timeoutNs == ~u64(0)) cv_.wait(lock, [&] { return done_; });
        else cv_.wait_for(lock, std::chrono::nanoseconds(timeoutNs), [&] { return done_; });
        if (done_) return result_;
    }
    complete(PHX_E_TIMEOUT); // (a reply may have won the race in between: then that stands)
    return result();
}

bool Request::done() const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    return done_;
}
PhxResult Request::result() const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    return result_;
}
std::vector<u8> Request::reply() const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    return reply_;
}

// ---------------------------------------------------------------- Port

Port::Port(std::string name, u32 capacity) : name_(std::move(name)), capacity_(capacity ? capacity : 1), profileName_(profile::intern(name_.c_str())) {}

namespace {
std::atomic<u64> gNextTraceId{1};
}

PhxResult Port::send(Message m, std::shared_ptr<Request> request) {
    const bool trace = profile::mode() == PHX_PROFILE_TRACE;
    if (trace) m.sentAtNs = profile::now(), m.traceId = m.correlationId ? m.correlationId : gNextTraceId.fetch_add(1, std::memory_order_relaxed) | (1ull << 40);
    const u64 traceId = m.traceId;
    std::size_t depth = 0;
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
        if (closed_) return PHX_E_CLOSED;
        if (queue_.size() >= capacity_) {
            ++stats_.rejectedFull;
            if (trace) profile::instant(PHX_PROFILE_NAME("ipc.dropped"), profileName_);
            return PHX_E_FULL;
        }
        queue_.emplace_back(std::move(m), std::move(request));
        ++stats_.sent;
        depth = queue_.size();
        stats_.highWater = std::max<u64>(stats_.highWater, depth);
    }
    if (trace) profile::record(PHX_EV_IPC_SEND, profileName_, profile::now(), 0, traceId, depth);
    cv_.notify_one();
    return PHX_OK;
}

PhxResult Port::receive(Message& out, u64 timeoutNs, std::size_t maxPayload, std::size_t* needed) {
    std::unique_lock lock(mutex_, std::defer_lock);
    profile::lockInto(lock, PHX_PROFILE_NAME("lock.ipc"));
    auto ready = [&] { return !queue_.empty() || closed_; };
    if (!ready() && timeoutNs) {
        PHX_PROFILE_WAIT("ipc receive");
        if (timeoutNs == ~u64(0)) cv_.wait(lock, ready);
        else cv_.wait_for(lock, std::chrono::nanoseconds(timeoutNs), ready);
    }
    if (queue_.empty()) return closed_ ? PHX_E_CLOSED : (timeoutNs ? PHX_E_TIMEOUT : PHX_E_WOULD_BLOCK);
    if (queue_.front().first.payload.size() > maxPayload) {
        if (needed) *needed = queue_.front().first.payload.size();
        return PHX_E_BUFFER_TOO_SMALL;
    }
    out = std::move(queue_.front().first);
    queue_.pop_front(); // (the request stays registered by correlation id until replied)
    ++stats_.received;
    if (out.sentAtNs && profile::mode() == PHX_PROFILE_TRACE) {
        const u64 t = profile::now();
        profile::record(PHX_EV_IPC_RECEIVE, profileName_, t, 0, out.traceId, t - out.sentAtNs);
    }
    return PHX_OK;
}

void Port::close() {
    std::deque<std::pair<Message, std::shared_ptr<Request>>> dropped;
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
        closed_ = true;
        dropped.swap(queue_);
    }
    cv_.notify_all();
    for (auto& [m, r] : dropped)
        if (r) r->complete(PHX_E_CLOSED);
}

std::size_t Port::depth() const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    return queue_.size();
}
bool Port::closed() const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    return closed_;
}
Port::Stats Port::stats() const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    return stats_;
}

// ---------------------------------------------------------------- Channel, SharedBuffer

Channel::Channel(u32 elementSize, u32 capacity)
    : elementSize_(std::max(1u, elementSize)), mask_(std::bit_ceil(std::max(2u, capacity)) - 1), storage_(std::size_t(elementSize_) * (mask_ + 1)) {}

bool Channel::push(const void* element) {
    const u32 tail = tail_.load(std::memory_order_relaxed);
    if (tail - head_.load(std::memory_order_acquire) > mask_) { // full
        if (profile::mode() == PHX_PROFILE_TRACE) profile::instant(PHX_PROFILE_NAME("ipc.channelFull"));
        return false;
    }
    std::memcpy(&storage_[std::size_t(tail & mask_) * elementSize_], element, elementSize_);
    tail_.store(tail + 1, std::memory_order_release);
    return true;
}

bool Channel::pop(void* element) {
    const u32 head = head_.load(std::memory_order_relaxed);
    if (head == tail_.load(std::memory_order_acquire)) return false; // empty
    std::memcpy(element, &storage_[std::size_t(head & mask_) * elementSize_], elementSize_);
    head_.store(head + 1, std::memory_order_release);
    return true;
}

u32 Channel::size() const { return tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire); }

SharedBuffer::SharedBuffer(u32 size) : size_(size) {
    buffer_.forEachSlot([&](std::vector<u8>& slot) { slot.assign(size, 0); });
}
void* SharedBuffer::beginWrite() { return buffer_.writeSlot().data(); }
void SharedBuffer::publish() { buffer_.publish(); }
const void* SharedBuffer::acquireLatest(bool* fresh) {
    const bool f = buffer_.acquireLatest();
    if (fresh) *fresh = f;
    return buffer_.read().data();
}

// ---------------------------------------------------------------- TickQueue

PhxResult TickQueue::push(Entry e) {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    const auto key = std::tuple{e.targetTick, e.sender, e.sequence};
    if (entries_.contains(key)) return PHX_E_BUSY;
    for (const auto& [k, v] : entries_)
        if (v.sender == e.sender && v.sequence == e.sequence) return PHX_E_BUSY; // the same input for another tick
    if (const auto it = lastSequence_.find(e.sender); it != lastSequence_.end() && e.sequence <= it->second) return PHX_E_BUSY; // applied already
    entries_.emplace(key, std::move(e));
    return PHX_OK;
}

std::size_t TickQueue::drain(u64 tick, const std::function<void(const Entry&, bool)>& apply) {
    std::vector<Entry> due;
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
        while (!entries_.empty() && std::get<0>(entries_.begin()->first) <= tick) {
            due.push_back(std::move(entries_.begin()->second));
            entries_.erase(entries_.begin());
            u64& last = lastSequence_[due.back().sender];
            last = std::max(last, due.back().sequence);
        }
    }
    for (const Entry& e : due) apply(e, e.targetTick < tick);
    return due.size();
}

std::size_t TickQueue::size() const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    return entries_.size();
}

// ---------------------------------------------------------------- Ipc registry

struct Ipc::Tables {
    HandleTable<std::shared_ptr<Port>> ports{PHX_KIND_PORT, &ObjectManager::get().counters(PHX_KIND_PORT)};
    std::unordered_map<std::string, PhxHandle> byName;
    std::unordered_map<u64, std::weak_ptr<Request>> requests;
    std::unordered_map<std::string, std::vector<PhxHandle>> topics;
    HandleTable<std::shared_ptr<Channel>> channels{PHX_KIND_CHANNEL, &ObjectManager::get().counters(PHX_KIND_CHANNEL)};
    HandleTable<std::shared_ptr<SharedBuffer>> buffers{PHX_KIND_SHARED_BUFFER, &ObjectManager::get().counters(PHX_KIND_SHARED_BUFFER)};
};

Ipc::Ipc() : t_(std::make_unique<Tables>()) {
    ObjectManager::get().registerType(PHX_KIND_PORT, "Port", "kernel");
    ObjectManager::get().registerType(PHX_KIND_CHANNEL, "Channel", "kernel");
    ObjectManager::get().registerType(PHX_KIND_SHARED_BUFFER, "SharedBuffer", "kernel");
}

Ipc& Ipc::get() {
    static Ipc ipc;
    return ipc;
}

PhxResult Ipc::createPort(const std::string& name, u32 capacity, HPort* out) {
    if (!out) return PHX_E_INVALID_ARGUMENT;
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    if (!name.empty() && t_->byName.contains(name)) return PHX_E_BUSY;
    const PhxHandle h = t_->ports.create(std::make_shared<Port>(name, capacity));
    if (!h) return PHX_E_EXHAUSTED;
    if (!name.empty()) t_->byName[name] = h;
    out->value = h;
    return PHX_OK;
}

PhxResult Ipc::closePort(HPort port) {
    std::shared_ptr<Port> p;
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
        auto* slot = t_->ports.get(port.value);
        if (!slot) return PHX_E_STALE_HANDLE;
        p = *slot;
        if (!p->name().empty()) t_->byName.erase(p->name());
        for (auto& [topic, subs] : t_->topics) std::erase(subs, port.value);
        t_->ports.destroy(port.value);
    }
    p->close(); // queued requests complete with PHX_E_CLOSED
    return PHX_OK;
}

PhxResult Ipc::findPort(const std::string& name, HPort* out) const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    const auto it = t_->byName.find(name);
    if (it == t_->byName.end()) return PHX_E_NOT_FOUND;
    out->value = it->second;
    return PHX_OK;
}

std::shared_ptr<Port> Ipc::port(HPort h) const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    auto* p = t_->ports.get(h.value);
    return p ? *p : nullptr;
}

PhxResult Ipc::send(HPort to, Message m) {
    const auto p = port(to);
    if (!p) return PHX_E_STALE_HANDLE;
    m.correlationId = 0;
    return p->send(std::move(m));
}

PhxResult Ipc::request(HPort to, Message m, std::shared_ptr<Request>* out) {
    const auto p = port(to);
    if (!p) return PHX_E_STALE_HANDLE;
    const u64 id = nextCorrelation_.fetch_add(1, std::memory_order_relaxed);
    auto r = std::allocate_shared<Request>(phx::mem::PoolAllocator<Request>(), id); // (a pool block: requests come and go per call)
    m.correlationId = id;
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
        if (t_->requests.size() > 4096) // forget requests that ended without a reply (cancel, timeout, close)
            std::erase_if(t_->requests, [](const auto& kv) {
                const auto q = kv.second.lock();
                return !q || q->done();
            });
        t_->requests[id] = r;
    }
    if (const PhxResult res = p->send(std::move(m), r); res != PHX_OK) { // not accepted: no completion promised
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
        t_->requests.erase(id);
        return res;
    }
    if (out) *out = std::move(r);
    return PHX_OK;
}

PhxResult Ipc::reply(u64 correlationId, PhxResult result, std::vector<u8> data) {
    std::shared_ptr<Request> r;
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
        const auto it = t_->requests.find(correlationId);
        if (it == t_->requests.end()) return PHX_E_NOT_FOUND;
        r = it->second.lock();
        t_->requests.erase(it);
    }
    if (!r) return PHX_E_NOT_FOUND;
    return r->complete(result, std::move(data)) ? PHX_OK : PHX_E_CANCELLED; // (lost to a cancel / timeout / close)
}

PhxResult Ipc::subscribe(const std::string& topic, HPort port) {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    if (!t_->ports.valid(port.value)) return PHX_E_STALE_HANDLE;
    auto& subs = t_->topics[topic];
    if (std::ranges::find(subs, port.value) != subs.end()) return PHX_E_BUSY;
    subs.push_back(port.value);
    return PHX_OK;
}

PhxResult Ipc::unsubscribe(const std::string& topic, HPort port) {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    auto it = t_->topics.find(topic);
    if (it == t_->topics.end() || std::erase(it->second, port.value) == 0) return PHX_E_NOT_FOUND;
    return PHX_OK;
}

u32 Ipc::publish(const std::string& topic, const Message& m, u32* full) {
    std::vector<std::shared_ptr<Port>> targets;
    {
        profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
        const auto it = t_->topics.find(topic);
        if (it == t_->topics.end()) return 0;
        for (PhxHandle h : it->second)
            if (auto* p = t_->ports.get(h)) targets.push_back(*p);
    }
    u32 delivered = 0, rejected = 0;
    for (const auto& p : targets) {
        Message copy = m;
        copy.correlationId = 0;
        if (p->send(std::move(copy)) == PHX_OK) ++delivered;
        else ++rejected;
    }
    if (full) *full = rejected;
    return delivered;
}

PhxResult Ipc::createChannel(u32 elementSize, u32 capacity, HChannel* out) {
    if (!out || elementSize == 0 || capacity == 0 || capacity > (1u << 24)) return PHX_E_INVALID_ARGUMENT;
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    out->value = t_->channels.create(std::make_shared<Channel>(elementSize, capacity));
    return out->value ? PHX_OK : PHX_E_EXHAUSTED;
}
std::shared_ptr<Channel> Ipc::channel(HChannel h) const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    auto* c = t_->channels.get(h.value);
    return c ? *c : nullptr;
}
PhxResult Ipc::destroyChannel(HChannel h) {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    return t_->channels.destroy(h.value) ? PHX_OK : PHX_E_STALE_HANDLE;
}
PhxResult Ipc::createSharedBuffer(u32 size, HSharedBuffer* out) {
    if (!out || size == 0) return PHX_E_INVALID_ARGUMENT;
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    out->value = t_->buffers.create(std::make_shared<SharedBuffer>(size));
    return out->value ? PHX_OK : PHX_E_EXHAUSTED;
}
std::shared_ptr<SharedBuffer> Ipc::sharedBuffer(HSharedBuffer h) const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    auto* b = t_->buffers.get(h.value);
    return b ? *b : nullptr;
}
PhxResult Ipc::destroySharedBuffer(HSharedBuffer h) {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    return t_->buffers.destroy(h.value) ? PHX_OK : PHX_E_STALE_HANDLE;
}

std::vector<Ipc::PortInfo> Ipc::ports() const {
    profile::ProfiledLock lock(mutex_, PHX_PROFILE_NAME("lock.ipc"));
    std::vector<PortInfo> out;
    t_->ports.forEach([&](PhxHandle, std::shared_ptr<Port>& p) { out.push_back({p->name(), p->capacity(), p->depth(), p->stats()}); });
    return out;
}

} // namespace phx::kernel
