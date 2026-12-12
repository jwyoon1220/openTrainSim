#include "phx/gpu/RenderGraph.hpp"

#include <format>

namespace phx {

namespace {
constexpr VkAccessFlags2 kWriteBits = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                      VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_HOST_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT |
                                      VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
const char* useName(RenderGraph::Use u) {
    constexpr const char* names[]{"color", "depth", "read", "general-read", "general-rw", "storage", "transfer-src", "transfer-dst", "present"};
    return names[int(u)];
}
} // namespace

RenderGraph::State RenderGraph::stateOf(Use use) {
    constexpr auto all = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    constexpr auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    switch (use) {
    case Use::ColorAttachment:
        return {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT};
    case Use::DepthAttachment:
        return {VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, tests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT};
    case Use::ShaderRead: return {VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, all, VK_ACCESS_2_MEMORY_READ_BIT};
    case Use::GeneralRead: return {VK_IMAGE_LAYOUT_GENERAL, all, VK_ACCESS_2_MEMORY_READ_BIT};
    case Use::GeneralReadWrite: return {VK_IMAGE_LAYOUT_GENERAL, all, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    case Use::StorageCompute:
        return {VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
    case Use::TransferSrc: return {VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
    case Use::TransferDst: return {VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT};
    case Use::Present: return {VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE};
    }
    return {};
}

bool RenderGraph::writes(VkAccessFlags2 a) { return (a & kWriteBits) != 0; }

RenderGraph::ImageId RenderGraph::track(VkImage image, VkImageAspectFlags aspect, const char* name) {
    images_.push_back({image, aspect, name, {}});
    return ImageId(images_.size() - 1);
}

void RenderGraph::retrack(ImageId id, VkImage image) {
    if (id >= images_.size()) return;
    images_[id].image = image;
    images_[id].state = {};
}

void RenderGraph::assume(ImageId id, Use use) {
    if (id < images_.size()) images_[id].state = stateOf(use);
}

void RenderGraph::beginFrame(bool log) {
    logging_ = log;
    log_.clear();
    barriers_ = 0;
}

void RenderGraph::pass(VkCommandBuffer cmd, const char* name, std::initializer_list<Access> accesses, FunctionRef<void()> record) {
    phxVkCheckpoint(cmd, name);
    VkImageMemoryBarrier2 b[16];
    u32 n = 0;
    std::string note;
    for (const Access& a : accesses) {
        if (a.image >= images_.size() || !images_[a.image].image || n == 16) continue;
        Image& img = images_[a.image];
        const State to = stateOf(a.use);
        const State from = a.load == Load::Discard ? State{VK_IMAGE_LAYOUT_UNDEFINED, img.state.stage, img.state.access} : img.state;
        // a barrier unless both sides only read in the same layout
        if (from.layout != to.layout || writes(from.access) || writes(to.access) || a.load == Load::Discard) {
            VkImageMemoryBarrier2& m = b[n++];
            m = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            m.srcStageMask = from.stage ? from.stage : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            m.srcAccessMask = from.access;
            m.dstStageMask = to.stage ? to.stage : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            m.dstAccessMask = to.access;
            m.oldLayout = from.layout;
            m.newLayout = to.layout;
            m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            m.image = img.image;
            m.subresourceRange = {img.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            if (logging_) note += std::format(" {}{}→{}", img.name, a.load == Load::Discard ? "(discard)" : "", useName(a.use));
        }
        img.state = to;
    }
    if (n) {
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = n;
        di.pImageMemoryBarriers = b;
        vkCmdPipelineBarrier2(cmd, &di);
        barriers_ += n;
    }
    if (logging_) {
        if (name && *name) log_.push_back(std::format("{}:{}", name, note.empty() ? " (no barrier)" : note));
        else if (!note.empty()) log_.push_back(std::format("·{}", note));
    }
    if (record) record();
}

std::string RenderGraph::describe() const {
    std::string s;
    for (const std::string& l : log_) s += l + "\n";
    return s + std::format("{} barriers", barriers_);
}

} // namespace phx
