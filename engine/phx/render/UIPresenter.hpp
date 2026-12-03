#pragma once
// Presents a UI-only screen (menus, tools, demos): clears the swapchain image, draws the
// phx::ui vertices and presents. Owns the frame's synchronisation and recreates the swapchain
// when the window changes size. Scenes use their own renderer; this is for windows that only
// show UI.
#include "phx/gpu/Swapchain.hpp"
#include "phx/render/UIRenderer.hpp"

#include <memory>
#include <span>

namespace phx {

class Window;

class UIPresenter {
public:
    UIPresenter(VulkanContext& ctx, Bindless& bindless, Window& window, PresentPolicy policy = PresentPolicy::Vsync);
    ~UIPresenter();
    UIPresenter(const UIPresenter&) = delete;
    UIPresenter& operator=(const UIPresenter&) = delete;

    // `vertices` are uploaded only when `changed` (phx::ui::UI::build's result). False: nothing
    // was presented (minimised, swapchain being recreated) — call again next frame.
    bool present(std::span<const ui::Vertex> vertices, bool changed, const float clear[4]);
    [[nodiscard]] VkExtent2D extent() const { return swapchain_->extent; }

private:
    void recreate();
    VulkanContext& ctx_;
    Window& window_;
    std::unique_ptr<Swapchain> swapchain_;
    std::unique_ptr<UIRenderer> ui_;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    VkSemaphore acquired_ = VK_NULL_HANDLE;
    bool upload_ = true; // the swapchain changed: upload the vertices again
};

} // namespace phx
