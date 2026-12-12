// The IPC ABI table (phx/abi/Ipc.h) over the kernel's Ipc registry. No exception leaves these
// functions.
#include "phx/abi/Ipc.h"
#include "phx/profile/Profiler.hpp"
#include "phx/kernel/Ipc.hpp"

#include <algorithm>
#include <cstring>

struct PhxRequest {
    std::shared_ptr<phx::kernel::Request> r;
};

namespace phx::kernel {

namespace {

std::string str(PhxStringView s) { return s.data ? std::string(s.data, std::size_t(s.length)) : std::string(); }
Message toMessage(const PhxMessageHeader* h, const void* payload) {
    Message m;
    m.type = h->type, m.sender = h->sender, m.flags = h->flags, m.sequence = h->sequence, m.targetTick = h->targetTick;
    if (h->size) m.payload.assign(static_cast<const u8*>(payload), static_cast<const u8*>(payload) + h->size);
    return m;
}
bool validHeader(const PhxMessageHeader* h, const void* payload) { return h && h->version == PHX_MESSAGE_VERSION && (h->size == 0 || payload); }
template <class F> PhxResult guard(F&& f) {
    // (lambdas below return enum constants and PhxResult values alike: give them one type)
    try {
        return f();
    } catch (const std::bad_alloc&) {
        return PHX_E_OUT_OF_MEMORY;
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}

PhxResult PHX_CALL createPort(PhxStringView name, uint32_t capacity, HPort* out) { return guard([&]() -> PhxResult { return Ipc::get().createPort(str(name), capacity, out); }); }
PhxResult PHX_CALL closePort(HPort p) { return guard([&]() -> PhxResult { return Ipc::get().closePort(p); }); }
PhxResult PHX_CALL findPort(PhxStringView name, HPort* out) { return out ? Ipc::get().findPort(str(name), out) : PHX_E_INVALID_ARGUMENT; }
PhxResult PHX_CALL send(HPort to, const PhxMessageHeader* h, const void* payload) {
    PHX_PROFILE_SCOPE("abi.ipc.send");
    if (!validHeader(h, payload)) return PHX_E_INVALID_ARGUMENT;
    return guard([&]() -> PhxResult { return Ipc::get().send(to, toMessage(h, payload)); });
}
PhxResult PHX_CALL receive(HPort port, uint64_t timeoutNs, PhxMessageHeader* h, void* buffer, uint64_t capacity, uint64_t* payloadSize) {
    PHX_PROFILE_SCOPE("abi.ipc.receive");
    if (!h) return PHX_E_INVALID_ARGUMENT;
    return guard([&]() -> PhxResult {
        const auto p = Ipc::get().port(port);
        if (!p) return PHX_E_STALE_HANDLE;
        Message m;
        std::size_t needed = 0;
        const PhxResult r = p->receive(m, timeoutNs, buffer ? std::size_t(capacity) : 0, &needed);
        if (r == PHX_E_BUFFER_TOO_SMALL && payloadSize) *payloadSize = needed;
        if (r != PHX_OK) return r;
        *h = {PHX_MESSAGE_VERSION, u16(m.flags), u32(m.payload.size()), m.type, m.sender, m.sequence, m.targetTick, m.correlationId};
        if (!m.payload.empty()) std::memcpy(buffer, m.payload.data(), m.payload.size());
        if (payloadSize) *payloadSize = m.payload.size();
        return PHX_OK;
    });
}
PhxResult PHX_CALL request(HPort to, const PhxMessageHeader* h, const void* payload, PhxRequest** out) {
    PHX_PROFILE_SCOPE("abi.ipc.request");
    if (!validHeader(h, payload) || !out) return PHX_E_INVALID_ARGUMENT;
    return guard([&]() -> PhxResult {
        std::shared_ptr<Request> r;
        const PhxResult res = Ipc::get().request(to, toMessage(h, payload), &r);
        if (res == PHX_OK) *out = new PhxRequest{std::move(r)};
        return res;
    });
}
PhxResult PHX_CALL requestWait(PhxRequest* q, uint64_t timeoutNs, PhxResult* result, void* reply, uint64_t capacity, uint64_t* replySize) {
    PHX_PROFILE_SCOPE("abi.ipc.requestWait");
    if (!q) return PHX_E_INVALID_ARGUMENT;
    return guard([&]() -> PhxResult {
        const PhxResult r = q->r->wait(timeoutNs);
        if (result) *result = r;
        const std::vector<u8> data = q->r->reply();
        if (replySize) *replySize = data.size();
        if (!data.empty()) {
            if (!reply || capacity < data.size()) return PHX_E_BUFFER_TOO_SMALL;
            std::memcpy(reply, data.data(), data.size());
        }
        return PHX_OK;
    });
}
uint32_t PHX_CALL requestCancel(PhxRequest* q) { return q && q->r->complete(PHX_E_CANCELLED); }
void PHX_CALL requestRelease(PhxRequest* q) { delete q; }
PhxResult PHX_CALL reply(uint64_t correlationId, PhxResult result, const void* data, uint64_t size) {
    PHX_PROFILE_SCOPE("abi.ipc.reply");
    if (size && !data) return PHX_E_INVALID_ARGUMENT;
    return guard([&]() -> PhxResult { return Ipc::get().reply(correlationId, result, std::vector<u8>(static_cast<const u8*>(data), static_cast<const u8*>(data) + size)); });
}
PhxResult PHX_CALL subscribe(PhxStringView topic, HPort p) { return guard([&]() -> PhxResult { return Ipc::get().subscribe(str(topic), p); }); }
PhxResult PHX_CALL unsubscribe(PhxStringView topic, HPort p) { return guard([&]() -> PhxResult { return Ipc::get().unsubscribe(str(topic), p); }); }
PhxResult PHX_CALL publish(PhxStringView topic, const PhxMessageHeader* h, const void* payload, uint32_t* delivered, uint32_t* full) {
    PHX_PROFILE_SCOPE("abi.ipc.publish");
    if (!validHeader(h, payload)) return PHX_E_INVALID_ARGUMENT;
    return guard([&]() -> PhxResult {
        const u32 n = Ipc::get().publish(str(topic), toMessage(h, payload), full);
        if (delivered) *delivered = n;
        return PHX_OK;
    });
}
PhxResult PHX_CALL createChannel(uint32_t size, uint32_t capacity, HChannel* out) { return guard([&]() -> PhxResult { return Ipc::get().createChannel(size, capacity, out); }); }
PhxResult PHX_CALL destroyChannel(HChannel c) { return guard([&]() -> PhxResult { return Ipc::get().destroyChannel(c); }); }
PhxResult PHX_CALL channelPush(HChannel c, const void* e) {
    PHX_PROFILE_SCOPE("abi.ipc.channelPush");
    const auto ch = Ipc::get().channel(c);
    if (!ch) return PHX_E_STALE_HANDLE;
    return ch->push(e) ? PHX_OK : PHX_E_FULL;
}
PhxResult PHX_CALL channelPop(HChannel c, void* e) {
    PHX_PROFILE_SCOPE("abi.ipc.channelPop");
    const auto ch = Ipc::get().channel(c);
    if (!ch) return PHX_E_STALE_HANDLE;
    return ch->pop(e) ? PHX_OK : PHX_E_WOULD_BLOCK;
}
PhxResult PHX_CALL createSharedBuffer(uint32_t size, HSharedBuffer* out) { return guard([&]() -> PhxResult { return Ipc::get().createSharedBuffer(size, out); }); }
PhxResult PHX_CALL destroySharedBuffer(HSharedBuffer b) { return guard([&]() -> PhxResult { return Ipc::get().destroySharedBuffer(b); }); }
PhxResult PHX_CALL beginWrite(HSharedBuffer b, void** block) {
    PHX_PROFILE_SCOPE("abi.ipc.beginWrite");
    const auto sb = Ipc::get().sharedBuffer(b);
    if (!sb || !block) return sb ? PHX_E_INVALID_ARGUMENT : PHX_E_STALE_HANDLE;
    *block = sb->beginWrite();
    return PHX_OK;
}
PhxResult PHX_CALL publishBuffer(HSharedBuffer b) {
    PHX_PROFILE_SCOPE("abi.ipc.publishBuffer");
    const auto sb = Ipc::get().sharedBuffer(b);
    if (!sb) return PHX_E_STALE_HANDLE;
    sb->publish();
    return PHX_OK;
}
PhxResult PHX_CALL acquireLatest(HSharedBuffer b, const void** block, uint32_t* fresh) {
    PHX_PROFILE_SCOPE("abi.ipc.acquireLatest");
    const auto sb = Ipc::get().sharedBuffer(b);
    if (!sb || !block) return sb ? PHX_E_INVALID_ARGUMENT : PHX_E_STALE_HANDLE;
    bool f = false;
    *block = sb->acquireLatest(&f);
    if (fresh) *fresh = f;
    return PHX_OK;
}

const PhxIpcApi kIpc = {{PHX_IPC_ABI_VERSION, sizeof(PhxIpcApi)}, createPort, closePort, findPort, send, receive, request, requestWait, requestCancel, requestRelease,
                        reply, subscribe, unsubscribe, publish, createChannel, destroyChannel, channelPush, channelPop, createSharedBuffer, destroySharedBuffer,
                        beginWrite, publishBuffer, acquireLatest};

} // namespace

const PhxIpcApi* ipcApi() { return &kIpc; }

} // namespace phx::kernel
