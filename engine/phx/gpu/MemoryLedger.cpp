#include "phx/gpu/MemoryLedger.hpp"

#include "phx/core/Log.hpp"

#include <atomic>

namespace phx::gpu {

namespace {
struct Counters {
    std::atomic<u64> bytes{0}, count{0}, peak{0}, budget{0};
    std::atomic<bool> warned{false};
};
Counters gUse[std::size_t(GpuUse::Count)];
} // namespace

const char* gpuUseName(GpuUse u) {
    static constexpr const char* names[] = {"geometry", "textures", "targets", "staging", "readback", "frame", "buffers"};
    return u < GpuUse::Count ? names[std::size_t(u)] : "?";
}

GpuUse classifyBuffer(VkBufferUsageFlags usage, bool hostUpload, bool hostReadback) {
    if (hostReadback) return GpuUse::Readback;
    if (hostUpload) return usage & (VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) ? GpuUse::Frame : GpuUse::Staging;
    if (usage & (VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                 VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR))
        return GpuUse::Geometry;
    if (usage & (VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT)) return GpuUse::Frame;
    return GpuUse::Buffers;
}
GpuUse classifyImage(VkImageUsageFlags usage) {
    return usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT) ? GpuUse::Targets : GpuUse::Textures;
}

void track(VmaAllocator allocator, VmaAllocation allocation, GpuUse use) {
    if (!allocation) return;
    vmaSetAllocationUserData(allocator, allocation, reinterpret_cast<void*>(std::uintptr_t(use) + 1));
    VmaAllocationInfo info{};
    vmaGetAllocationInfo(allocator, allocation, &info);
    Counters& c = gUse[std::size_t(use)];
    const u64 now = c.bytes.fetch_add(info.size, std::memory_order_relaxed) + info.size;
    c.count.fetch_add(1, std::memory_order_relaxed);
    u64 p = c.peak.load(std::memory_order_relaxed);
    while (now > p && !c.peak.compare_exchange_weak(p, now, std::memory_order_relaxed)) {
    }
    const u64 b = c.budget.load(std::memory_order_relaxed);
    if (b && now > b && !c.warned.exchange(true))
        log::warn("GPU memory: {} over its budget ({:.0f} MB of {:.0f} MB)", gpuUseName(use), double(now) / 1048576.0, double(b) / 1048576.0);
}

void untrack(VmaAllocator allocator, VmaAllocation allocation) {
    if (!allocation) return;
    VmaAllocationInfo info{};
    vmaGetAllocationInfo(allocator, allocation, &info);
    const auto tag = reinterpret_cast<std::uintptr_t>(info.pUserData);
    if (!tag || tag > std::uintptr_t(GpuUse::Count)) return; // (not tracked)
    Counters& c = gUse[tag - 1];
    c.bytes.fetch_sub(info.size, std::memory_order_relaxed);
    c.count.fetch_sub(1, std::memory_order_relaxed);
    const u64 b = c.budget.load(std::memory_order_relaxed);
    if (c.warned.load(std::memory_order_relaxed) && (!b || c.bytes.load(std::memory_order_relaxed) <= b)) c.warned = false;
}

std::array<UseStats, std::size_t(GpuUse::Count)> ledger() {
    std::array<UseStats, std::size_t(GpuUse::Count)> out{};
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = {gUse[i].bytes.load(), gUse[i].count.load(), gUse[i].peak.load(), gUse[i].budget.load()};
    return out;
}
void setBudget(GpuUse use, u64 bytes) { gUse[std::size_t(use)].budget = bytes; }

namespace {
std::atomic<VmaAllocator> gAllocator{VK_NULL_HANDLE};
VmaPool gStaging = VK_NULL_HANDLE;
} // namespace

void attach(VmaAllocator allocator) {
    gAllocator = allocator;
    // the staging pool: the memory type an upload buffer would get by default
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = 65536;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO;
    ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    u32 type = 0;
    if (vmaFindMemoryTypeIndexForBufferInfo(allocator, &bi, &ai, &type) != VK_SUCCESS) return;
    VmaPoolCreateInfo pi{};
    pi.memoryTypeIndex = type;
    pi.blockSize = std::size_t(64) << 20;
    if (vmaCreatePool(allocator, &pi, &gStaging) == VK_SUCCESS) vmaSetPoolName(allocator, gStaging, "staging");
    else gStaging = VK_NULL_HANDLE;
}

void detach() {
    if (const VmaAllocator a = gAllocator.exchange(VK_NULL_HANDLE); a && gStaging) vmaDestroyPool(a, gStaging);
    gStaging = VK_NULL_HANDLE;
}

VmaPool poolFor(GpuUse use) { return use == GpuUse::Staging ? gStaging : VK_NULL_HANDLE; }

std::string diagnosticsJson() {
    std::string j = "{\"uses\":[";
    const auto l = ledger();
    for (std::size_t i = 0; i < l.size(); ++i)
        j += (i ? "," : "") + std::string("{\"use\":\"") + gpuUseName(GpuUse(i)) + "\",\"bytes\":" + std::to_string(l[i].bytes) + ",\"count\":" +
             std::to_string(l[i].count) + ",\"peak\":" + std::to_string(l[i].peak) + ",\"budget\":" + std::to_string(l[i].budget) + "}";
    j += "],\"heaps\":[";
    const VmaAllocator a = gAllocator.load();
    if (a) {
        const VkPhysicalDeviceMemoryProperties* mp = nullptr;
        vmaGetMemoryProperties(a, &mp);
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS];
        vmaGetHeapBudgets(a, budgets);
        for (u32 h = 0; mp && h < mp->memoryHeapCount; ++h)
            j += (h ? "," : "") + std::string("{\"heap\":") + std::to_string(h) + ",\"deviceLocal\":" +
                 ((mp->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? "true" : "false") + ",\"usage\":" + std::to_string(budgets[h].usage) +
                 ",\"budget\":" + std::to_string(budgets[h].budget) + ",\"blocks\":" + std::to_string(budgets[h].statistics.blockBytes) +
                 ",\"allocations\":" + std::to_string(budgets[h].statistics.allocationBytes) + "}";
    }
    j += "],\"pools\":[";
    if (a && gStaging) {
        VmaDetailedStatistics st{};
        vmaCalculatePoolStatistics(a, gStaging, &st);
        j += "{\"name\":\"staging\",\"blocks\":" + std::to_string(st.statistics.blockCount) + ",\"blockBytes\":" + std::to_string(st.statistics.blockBytes) +
             ",\"allocations\":" + std::to_string(st.statistics.allocationCount) + ",\"allocationBytes\":" + std::to_string(st.statistics.allocationBytes) + "}";
    }
    return j + "]}";
}

std::string vmaStatistics(VmaAllocator allocator) {
    char* s = nullptr;
    vmaBuildStatsString(allocator, &s, VK_FALSE);
    std::string out = s ? s : "";
    vmaFreeStatsString(allocator, s);
    return out;
}

} // namespace phx::gpu
