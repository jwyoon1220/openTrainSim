#pragma once
// Each frame in flight's host-visible buffer (docs/architecture.md "렌더러 구조"), one block the
// shaders read by address:
//
//   [GPUFrame header][material table][dynamic instances][draw instances][indirect commands]
//
// The material table is written again only when it changed since this slot last had it; the
// rest every frame, and only what was written is flushed. The buffer grows by half again when
// a frame needs more.
#include "render/DynamicScene.hpp"
#include "render/GPUTypes.hpp"

#include "phx/gpu/Resources.hpp"
#include "phx/gpu/VulkanContext.hpp"

#include <array>

namespace ots {

class FrameArena {
public:
    static constexpr VkDeviceSize kHeaderBytes = 2048;
    static_assert(sizeof(GPUFrame) <= kHeaderBytes);

    FrameArena(VulkanContext& ctx, u32 slots);
    ~FrameArena();
    FrameArena(const FrameArena&) = delete;
    FrameArena& operator=(const FrameArena&) = delete;

    // Where this frame's parts are (device addresses for the push constants, offsets for the
    // indirect draws).
    struct Layout {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceAddress frame = 0, materials = 0, instances = 0, drawInstances = 0;
        VkDeviceSize commands = 0; // offset of the indirect commands
    };
    // Writes `slot`'s block: the header, the material table (when changed), the draws.
    Layout write(u32 slot, const GPUFrame& header, MaterialTable& materials, const DynamicDraws& draws);

private:
    struct Slot {
        Buffer buffer;
        std::size_t materials = 0, instances = 0, drawInstances = 0; // capacities
        u64 materialVersion = ~0ull; // MaterialTable::version() last written here
    };
    void reserve(Slot& s, std::size_t materials, std::size_t instances, std::size_t drawInstances);
    VulkanContext& ctx_;
    std::vector<Slot> slots_;
};

} // namespace ots
