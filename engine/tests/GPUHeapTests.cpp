// Standalone GPU check, separate from the headless test suite.
#include "phx/gpu/Upload.hpp"
#include "phx/gpu/VulkanContext.hpp"
#include "phx/platform/Window.hpp"
#include <cstdio>
#include <cstring>

using namespace phx;

int main() {
    Window window(128, 96, "PHX GPU heap test");
    VulkanContext ctx(window, true);
    constexpr VkDeviceSize mib = 1024 * 1024;
    const auto usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                       (ctx.caps.rayQuery ? VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR : 0);
    for (bool paged : {false, true}) {
        GPUHeap heap(ctx, 16 * mib, 4, usage, paged);
        GPUHeap::Range a, b, c;
        const bool sparse = paged && ctx.caps.sparseBuffers;
        if (!heap.buffer().address || heap.committedBytes() != (sparse ? 0 : 64 * mib)) return 1;
        if (!heap.allocate(128, a) || !heap.allocate(2 * mib, b)) return 2;
        heap.commitPages();
        const auto peak = heap.committedBytes();
        if (peak < 8 * mib || (sparse && peak >= 64 * mib)) return 3;
        ImmediateSubmitter submit(ctx);
        Buffer readback = createBuffer(ctx, 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUsage::HostReadback);
        const auto verify = [&](VkDeviceSize index) {
            const VkDeviceSize offset = index * 4;
            submit.run([&](VkCommandBuffer cmd) {
                vkCmdFillBuffer(cmd, heap.buffer().buffer, offset, 4, 0x12345678);
                VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
                VkBufferCopy region{offset, 0, 4};
                vkCmdCopyBuffer(cmd, heap.buffer().buffer, readback.buffer, 1, &region);
            });
            vmaInvalidateAllocation(ctx.allocator, readback.allocation, 0, VK_WHOLE_SIZE);
            u32 word = 0;
            std::memcpy(&word, readback.mapped, sizeof(word));
            return word == 0x12345678;
        };
        if (!verify(b.offset + b.size - 1)) return 4;
        heap.free(b, 1);
        heap.retireFrame();
        heap.commitPages();
        if (heap.committedBytes() != peak) return 5;
        heap.retireFrame();
        heap.commitPages();
        if (!verify(a.offset) || (sparse && heap.committedBytes() >= peak)) return 6;
        if (!heap.allocate(2 * mib, c)) return 7;
        heap.commitPages();
        if (!verify(c.offset + c.size - 1)) return 8;
        heap.free(a, 0);
        heap.free(c, 0);
        heap.retireFrame();
        heap.commitPages();
        destroyBuffer(ctx, readback);
        if (heap.used() || (sparse && heap.committedBytes())) return 9;
        std::printf("sparse=%d peak=%llu final=%llu\n", int(sparse), (unsigned long long)peak, (unsigned long long)heap.committedBytes());
    }
}
