#pragma once
// Single include point for Vulkan: volk (function loader) + VMA.
#include <volk.h>

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#include <vk_mem_alloc.h>

#include "phx/core/Log.hpp"

const char* phxVkResultString(VkResult r);
// On VK_ERROR_DEVICE_LOST: what the driver reports about the fault (VK_EXT_device_fault: the
// faulting GPU addresses and their kind), written to stderr. Nothing without the extension.
void phxVkReportDeviceFault();
// A named point in a command buffer (VK_NV_device_diagnostic_checkpoints): after a device loss the
// last points the GPU reached are reported. `name` must outlive the command buffer (a literal).
void phxVkCheckpoint(VkCommandBuffer cmd, const char* name);

#define VK_CHECK(expr)                                                                             \
    do {                                                                                           \
        const VkResult phx_vk_result_ = (expr);                                                    \
        if (phx_vk_result_ == VK_ERROR_DEVICE_LOST) phxVkReportDeviceFault();                     \
        if (phx_vk_result_ != VK_SUCCESS)                                                          \
            PHX_FATAL("{} failed: {} ({}:{})", #expr, phxVkResultString(phx_vk_result_), __FILE__, \
                      __LINE__);                                                                   \
    } while (0)
