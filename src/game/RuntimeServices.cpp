#include "phx/gpu/MemoryLedger.hpp"
#include "game/RuntimeServices.hpp"
#include "phx/profile/Profiler.hpp"

#include "phx/abi/Diagnostics.h"
#include "phx/abi/Memory.h"
#include "phx/abi/Module.h"
#include "phx/executive/ObjectManager.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>
#include <utility>

namespace ots::runtime {

namespace {
std::mutex gMutex;
Snapshot gSnapshot;
std::vector<HAllocator> gMemoryProbes;
std::vector<Command> gCommands;
HService gServices[5]{};

PhxResult copyText(const std::string& s, char* buffer, uint64_t capacity, uint64_t* length) {
    if (length) *length = s.size();
    if (!buffer || capacity < s.size() + 1) return PHX_E_BUFFER_TOO_SMALL;
    std::memcpy(buffer, s.data(), s.size());
    buffer[s.size()] = 0;
    return PHX_OK;
}

PhxResult PHX_CALL frameStats(PhxFrameStats* out) {
    PHX_PROFILE_SCOPE("svc.frameStats");
    if (!out || out->header.size < sizeof(PhxFrameStats)) return PHX_E_INVALID_ARGUMENT;
    std::lock_guard l(gMutex);
    if (!gSnapshot.live) return PHX_E_CLOSED;
    *out = gSnapshot.graphics;
    out->header = {PHX_GRAPHICS_SERVICE_VERSION, sizeof(PhxFrameStats)};
    return PHX_OK;
}
const PhxGraphicsServiceApi kGraphics = {{PHX_GRAPHICS_SERVICE_VERSION, sizeof(PhxGraphicsServiceApi)}, frameStats};

PhxResult PHX_CALL audioStatus(char* b, uint64_t cap, uint64_t* len) {
    PHX_PROFILE_SCOPE("svc.audioStatus");
    std::lock_guard l(gMutex);
    return copyText(gSnapshot.audio, b, cap, len);
}
uint32_t PHX_CALL toggleMute() {
    PHX_PROFILE_SCOPE("svc.toggleMute");
    post({Command::Kind::ToggleMute, {}, false});
    return 0; // (carried out next frame; the status tells)
}
const PhxAudioServiceApi kAudio = {{PHX_AUDIO_SERVICE_VERSION, sizeof(PhxAudioServiceApi)}, audioStatus, toggleMute};

void PHX_CALL showMessage(PhxStringView text) { post({Command::Kind::Message, std::string(text.data ? text.data : "", std::size_t(text.length)), false}); }
void PHX_CALL setHudVisible(uint32_t v) { post({Command::Kind::HudVisible, {}, v != 0}); }
const PhxUiServiceApi kUi = {{PHX_UI_SERVICE_VERSION, sizeof(PhxUiServiceApi)}, showMessage, setHudVisible};

uint64_t PHX_CALL tick() {
    PHX_PROFILE_SCOPE("svc.tick");
    std::lock_guard l(gMutex);
    return gSnapshot.tick;
}
uint64_t PHX_CALL stateHash() {
    PHX_PROFILE_SCOPE("svc.stateHash");
    std::lock_guard l(gMutex);
    return gSnapshot.stateHash;
}
uint32_t PHX_CALL trainCount() {
    PHX_PROFILE_SCOPE("svc.trainCount");
    std::lock_guard l(gMutex);
    return uint32_t(gSnapshot.trains.size());
}
PhxResult PHX_CALL train(uint32_t i, PhxTrainState* out) {
    PHX_PROFILE_SCOPE("svc.train");
    if (!out || out->header.size < sizeof(PhxTrainState)) return PHX_E_INVALID_ARGUMENT;
    std::lock_guard l(gMutex);
    if (i >= gSnapshot.trains.size()) return PHX_E_NOT_FOUND;
    *out = gSnapshot.trains[i];
    out->header = {PHX_PHYSICS_SERVICE_VERSION, sizeof(PhxTrainState)};
    return PHX_OK;
}
const PhxPhysicsServiceApi kPhysics = {{PHX_PHYSICS_SERVICE_VERSION, sizeof(PhxPhysicsServiceApi)}, tick, stateHash, trainCount, train};

PhxResult PHX_CALL networkStatus(char* b, uint64_t cap, uint64_t* len) {
    PHX_PROFILE_SCOPE("svc.networkStatus");
    std::lock_guard l(gMutex);
    return copyText(gSnapshot.network, b, cap, len);
}
uint32_t PHX_CALL players() {
    PHX_PROFILE_SCOPE("svc.players");
    std::lock_guard l(gMutex);
    return gSnapshot.players;
}
const PhxNetworkServiceApi kNetwork = {{PHX_NETWORK_SERVICE_VERSION, sizeof(PhxNetworkServiceApi)}, networkStatus, players};

// ---- diagnostics sections (read on the kernel's diagnostics thread: from the snapshot only)
void append(void* w, PhxJsonAppend out, const std::string& j) { out(w, j.data(), j.size()); }
std::string esc(const std::string& s) {
    std::string o;
    for (const char c : s) o += c == '"' || c == '\\' ? std::string("\\") + c : std::string(1, c);
    return o;
}
void PHX_CALL graphicsSection(void*, void* w, PhxJsonAppend out) {
    PHX_PROFILE_SCOPE("svc.graphicsSection");
    std::lock_guard l(gMutex);
    if (!gSnapshot.live) return append(w, out, "null");
    const PhxFrameStats& g = gSnapshot.graphics;
    append(w, out,
           std::format(R"({{"frame":{},"frameMs":{:.3f},"cpuMs":{:.3f},"gpuMs":{:.3f},"drawCalls":{},"instances":{},"width":{},"height":{},"vramBytes":{},"textureBytes":{},"geometryBytes":{},"texturesPending":{},"meshesPending":{},"audio":"{}","network":"{}"}})",
                       g.frame, g.frameMs, g.cpuMs, g.gpuMs, g.drawCalls, g.instances, g.width, g.height, g.vramBytes, g.textureBytes, g.geometryBytes, g.texturesPending,
                       g.meshesPending, esc(gSnapshot.audio), esc(gSnapshot.network)));
}
void PHX_CALL physicsSection(void*, void* w, PhxJsonAppend out) {
    PHX_PROFILE_SCOPE("svc.physicsSection");
    std::lock_guard l(gMutex);
    if (!gSnapshot.live) return append(w, out, "null");
    std::string j = std::format(R"({{"tick":{},"stateHash":"{:016x}","trains":[)", gSnapshot.tick, gSnapshot.stateHash);
    for (std::size_t i = 0; i < gSnapshot.trains.size(); ++i) {
        const PhxTrainState& t = gSnapshot.trains[i];
        j += std::format(R"({}{{"id":{},"name":"{}","cars":{},"front":{:.1f},"kmh":{:.1f},"power":{},"brake":{}}})", i ? "," : "", t.id, esc(t.name), t.cars, t.front,
                         t.speed * 3.6, t.power, t.brake);
    }
    append(w, out, j + "]}");
}
// this module's own object tables (its copy of the Executive's counters)
void PHX_CALL appSection(void*, void* w, PhxJsonAppend out) {
    PHX_PROFILE_SCOPE("svc.appSection");
    std::string j = R"({"objects":[)";
    bool first = true;
    for (const auto& t : phx::executive::ObjectManager::get().types())
        j += std::format(R"({}{{"kind":{},"name":"{}","owner":"{}","live":{},"created":{},"destroyed":{},"staleAccesses":{}}})", first ? "" : ",", t.kind, esc(t.name),
                         esc(t.owner), t.live, t.created, t.destroyed, t.staleAccesses),
            first = false;
    append(w, out, j + "]}");
}

} // namespace

void registerDiagnostics(const PhxKernelApi& k, HModule self) {
    // the GPU memory the renderer holds (VMA, its own allocator) as external allocators: the
    // kernel's memory view shows it next to its own (from the published snapshot)
    if (k.memory) {
        const auto addProbe = [&](const char* name, PhxExternalProbe fn, void* user) {
            HAllocator h{};
            if (k.memory->registerExternal(phxStr(name), fn, user, self, &h) == PHX_OK) gMemoryProbes.push_back(h);
        };
        auto probe = [](void* which, uint64_t* bytes, uint64_t* count) {
            std::lock_guard l(gMutex);
            const PhxFrameStats& g = gSnapshot.graphics;
            const auto w = reinterpret_cast<std::uintptr_t>(which);
            *bytes = w == 0 ? g.vramBytes : w == 1 ? g.textureBytes : g.geometryBytes;
            *count = 0;
        };
        addProbe("gpu.vram (VMA)", probe, reinterpret_cast<void*>(std::uintptr_t(0)));
        addProbe("gpu.textures", probe, reinterpret_cast<void*>(std::uintptr_t(1)));
        addProbe("gpu.geometry", probe, reinterpret_cast<void*>(std::uintptr_t(2)));
        // VMA's allocations by use (phx/gpu/MemoryLedger): the engine's own buffers and images
        for (std::size_t u = 0; u < std::size_t(phx::gpu::GpuUse::Count); ++u) {
            const std::string name = std::string("gpu.use.") + phx::gpu::gpuUseName(phx::gpu::GpuUse(u));
            addProbe(name.c_str(), [](void* which, uint64_t* bytes, uint64_t* count) {
                const auto s = phx::gpu::ledger()[reinterpret_cast<std::uintptr_t>(which)];
                *bytes = s.bytes, *count = s.count;
            }, reinterpret_cast<void*>(u));
        }
    }
    if (!k.diagnostics) return;
    k.diagnostics->registerProvider(phxStr("graphics"), graphicsSection, nullptr, self);
    k.diagnostics->registerProvider(phxStr("physics"), physicsSection, nullptr, self);
    k.diagnostics->registerProvider(phxStr("opentrainsim"), appSection, nullptr, self);
    // GPU memory: heaps against the driver's budgets, VMA allocations by use, user pools
    k.diagnostics->registerProvider(phxStr("gpu"), [](void*, void* w, PhxJsonAppend out) {
        const std::string j = phx::gpu::diagnosticsJson();
        out(w, j.data(), j.size());
    }, nullptr, self);
}
void unregisterDiagnostics(const PhxKernelApi& k) {
    if (k.memory)
        for (HAllocator h : gMemoryProbes) k.memory->destroyAllocator(h);
    gMemoryProbes.clear();
    if (!k.diagnostics) return;
    for (const char* s : {"graphics", "physics", "opentrainsim", "gpu"}) k.diagnostics->unregisterProvider(phxStr(s));
}

void publish(Snapshot s) {
    s.live = true;
    std::lock_guard l(gMutex);
    gSnapshot = std::move(s);
}
Snapshot latest() {
    std::lock_guard l(gMutex);
    return gSnapshot;
}
void end() {
    std::lock_guard l(gMutex);
    gSnapshot.live = false;
}
void post(Command c) {
    std::lock_guard l(gMutex);
    if (gCommands.size() < 256) gCommands.push_back(std::move(c)); // (bounded: a flood is dropped, not queued forever)
}
std::vector<Command> drain() {
    std::lock_guard l(gMutex);
    return std::exchange(gCommands, {});
}

void registerServices(const PhxKernelApi& k, HModule self) {
    if (!k.services) return;
    k.services->registerService(self, phxStr(PHX_GRAPHICS_SERVICE), PHX_GRAPHICS_SERVICE_VERSION, &kGraphics, &gServices[0]);
    k.services->registerService(self, phxStr(PHX_AUDIO_SERVICE), PHX_AUDIO_SERVICE_VERSION, &kAudio, &gServices[1]);
    k.services->registerService(self, phxStr(PHX_UI_SERVICE), PHX_UI_SERVICE_VERSION, &kUi, &gServices[2]);
    k.services->registerService(self, phxStr(PHX_PHYSICS_SERVICE), PHX_PHYSICS_SERVICE_VERSION, &kPhysics, &gServices[3]);
    k.services->registerService(self, phxStr(PHX_NETWORK_SERVICE), PHX_NETWORK_SERVICE_VERSION, &kNetwork, &gServices[4]);
}

void unregisterServices(const PhxKernelApi& k) {
    if (!k.services) return;
    for (HService& s : gServices)
        if (s.value) k.services->unregisterService(s), s = {};
}

} // namespace ots::runtime
