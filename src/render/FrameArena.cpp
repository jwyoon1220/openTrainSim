#include "render/FrameArena.hpp"

#include <algorithm>
#include <cstring>

namespace ots {

namespace {
constexpr VkDeviceSize align64(VkDeviceSize v) { return (v + 63) / 64 * 64; }
} // namespace

FrameArena::FrameArena(VulkanContext& ctx, u32 slots) : ctx_(ctx), slots_(slots) {
    for (Slot& s : slots_) reserve(s, 4096, 16384, 32768);
}

FrameArena::~FrameArena() {
    for (Slot& s : slots_) destroyBuffer(ctx_, s.buffer);
}

void FrameArena::reserve(Slot& s, std::size_t materials, std::size_t instances, std::size_t drawInstances) {
    if (s.buffer.buffer && materials <= s.materials && instances <= s.instances && drawInstances <= s.drawInstances) return;
    destroyBuffer(ctx_, s.buffer);
    s.materialVersion = ~0ull; // a new buffer: the material table must be written again
    s.materials = std::max(materials * 3 / 2, s.materials);
    s.instances = std::max(instances * 3 / 2, s.instances);
    s.drawInstances = std::max(drawInstances * 3 / 2, s.drawInstances);
    const VkDeviceSize bytes =
        kHeaderBytes + s.materials * sizeof(GPUMaterial) + 64 + s.instances * sizeof(GPUInstance) + 64 + s.drawInstances * sizeof(GPUDrawInstance);
    s.buffer = createBuffer(ctx_, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, MemoryUsage::HostUpload);
}

FrameArena::Layout FrameArena::write(u32 slot, const GPUFrame& header, MaterialTable& materials, const DynamicDraws& draws) {
    Slot& s = slots_[slot];
    // the indirect commands share the draw instances' room (12-byte units)
    const std::size_t commandUnits = (draws.commands.size() * sizeof(VkDrawIndexedIndirectCommand) + 11) / 12;
    reserve(s, materials.size() + 16, draws.instances.size() + 16, draws.drawInstances.size() + 16 + commandUnits);
    const VkDeviceSize matOffset = kHeaderBytes;
    const VkDeviceSize instOffset = align64(matOffset + s.materials * sizeof(GPUMaterial));
    const VkDeviceSize diOffset = align64(instOffset + s.instances * sizeof(GPUInstance));
    const VkDeviceSize cmdOffset = align64(diOffset + draws.drawInstances.size() * sizeof(GPUDrawInstance));
    auto* base = static_cast<u8*>(s.buffer.mapped);

    std::memcpy(base, &header, sizeof(header));
    const u64 version = materials.version();
    const bool materialsChanged = s.materialVersion != version;
    if (materialsChanged) materials.write(reinterpret_cast<GPUMaterial*>(base + matOffset), u32(s.materials)), s.materialVersion = version;
    std::ranges::copy(draws.instances, reinterpret_cast<GPUInstance*>(base + instOffset));
    std::ranges::copy(draws.drawInstances, reinterpret_cast<GPUDrawInstance*>(base + diOffset));
    std::memcpy(base + cmdOffset, draws.commands.data(), draws.commands.size() * sizeof(VkDrawIndexedIndirectCommand));

    // flush what was written (a no-op on coherent memory)
    const VmaAllocation a = s.buffer.allocation;
    const VkDeviceSize instBytes = draws.instances.size() * sizeof(GPUInstance);
    if (materialsChanged) vmaFlushAllocation(ctx_.allocator, a, 0, instOffset + instBytes);
    else {
        vmaFlushAllocation(ctx_.allocator, a, 0, sizeof(header));
        if (instBytes) vmaFlushAllocation(ctx_.allocator, a, instOffset, instBytes);
    }
    if (!draws.drawInstances.empty())
        vmaFlushAllocation(ctx_.allocator, a, diOffset, cmdOffset - diOffset + draws.commands.size() * sizeof(VkDrawIndexedIndirectCommand));

    const VkDeviceAddress at = s.buffer.address;
    return {s.buffer.buffer, at, at + matOffset, at + instOffset, at + diOffset, cmdOffset};
}

} // namespace ots
