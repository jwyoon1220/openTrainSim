#pragma once
// A render graph for one command buffer (docs/architecture.md "렌더 그래프"): passes in the
// order they run, each declaring how it uses which images; the graph knows every image's last
// layout / stage / access (across frames too) and puts the barrier each use needs before the
// pass records. Nothing is reordered or culled: the graph is built while it executes
// (immediate mode), so a renderer keeps its branches and only loses its hand-written barriers.
//
//   RenderGraph g;                                   // once
//   const auto hdr = g.track(sceneColor.image);      // when the image is (re)created
//   g.pass(cmd, "scene", {{hdr, Use::ColorAttachment, Load::Discard}, {depth, Use::DepthAttachment, Load::Discard}},
//          [&] { ...vkCmdBeginRendering... });
//   g.pass(cmd, "post", {{hdr, Use::ShaderRead}}, [&] { ... });
#include "phx/core/FunctionRef.hpp"
#include "phx/gpu/VulkanContext.hpp"

#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

namespace phx {

class RenderGraph {
public:
    using ImageId = u32;
    static constexpr ImageId kNone = ~0u;

    enum class Use : u8 {
        ColorAttachment,  // rendered to (read and write)
        DepthAttachment,  // depth test and write
        ShaderRead,       // sampled by anything later (bindless): read-only layout
        GeneralRead,      // read by anything later, GENERAL layout (upscalers, frame generation)
        GeneralReadWrite, // read and written by an external library (NGX), GENERAL
        StorageCompute,   // storage image of a compute pass (read and write)
        TransferSrc,
        TransferDst,
        Present,
    };
    enum class Load : u8 { Keep, Discard }; // Discard: the old contents are not needed (UNDEFINED)

    struct Access {
        ImageId image = kNone;
        Use use = Use::ShaderRead;
        Load load = Load::Keep;
    };

    // An image the graph keeps the state of; `aspect` colour or depth. Call again when the image
    // is recreated (the same id may be passed back to start over from UNDEFINED).
    ImageId track(VkImage image, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT, const char* name = "");
    void retrack(ImageId id, VkImage image);
    // track() the first time, retrack() when the handle changed (the image was recreated);
    // VK_NULL_HANDLE images are skipped by pass().
    void ensure(ImageId& id, VkImage image, VkImageAspectFlags aspect, const char* name) {
        if (id == kNone) id = track(image, aspect, name);
        else if (images_[id].image != image) retrack(id, image);
    }
    // Something outside the graph (a library, a helper with its own barriers) left the image in
    // this use: the graph's state follows without a barrier.
    void assume(ImageId id, Use use);

    // The barriers the accesses need, then `record`.
    void pass(VkCommandBuffer cmd, const char* name, std::initializer_list<Access> accesses, FunctionRef<void()> record = {});
    // Only the barriers (an access between passes).
    void transition(VkCommandBuffer cmd, std::initializer_list<Access> accesses) { pass(cmd, "", accesses); }

    // This frame's passes and barrier count (debugging: OTS_GRAPH_DEBUG prints them). The pass log
    // is only built for a frame that asked for it (its strings were made every frame).
    void beginFrame(bool log = false);
    [[nodiscard]] std::string describe() const;
    [[nodiscard]] u32 barriers() const { return barriers_; }

private:
    struct State {
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkAccessFlags2 access = VK_ACCESS_2_NONE;
    };
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        std::string name;
        State state;
    };
    static State stateOf(Use use);
    static bool writes(VkAccessFlags2 a);
    std::vector<Image> images_;
    std::vector<std::string> log_; // this frame: passes and their barriers (when logging_)
    bool logging_ = false;
    u32 barriers_ = 0;
};

} // namespace phx
