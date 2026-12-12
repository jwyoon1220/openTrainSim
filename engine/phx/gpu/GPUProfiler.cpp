#include "phx/gpu/GPUProfiler.hpp"

#include "phx/gpu/VulkanContext.hpp"

#include "phx/profile/Profiler.hpp"

#include <format>

namespace phx {

GPUProfiler::GPUProfiler(VulkanContext& ctx, u32 framesInFlight) : ctx_(ctx), frames_(framesInFlight) {
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(ctx.physicalDevice, &props);
    u32 n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(ctx.physicalDevice, &n, nullptr);
    std::vector<VkQueueFamilyProperties> fam(n);
    vkGetPhysicalDeviceQueueFamilyProperties(ctx.physicalDevice, &n, fam.data());
    supported_ = props.limits.timestampPeriod > 0 && fam[ctx.graphics.family].timestampValidBits > 0;
    periodNs_ = props.limits.timestampPeriod;
    validBits_ = fam[ctx.graphics.family].timestampValidBits;
    if (!supported_) return;
    // GPU → CPU clock: calibrated pairs when the device offers them on the CPU's monotonic clock
    // (the profiler's domain); else an estimate from the readback time (see beginFrame)
    if (ctx.caps.calibratedTimestamps) {
        calibrate_ = reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(vkGetDeviceProcAddr(ctx.device, "vkGetCalibratedTimestampsKHR"));
        if (!calibrate_) calibrate_ = reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(vkGetDeviceProcAddr(ctx.device, "vkGetCalibratedTimestampsEXT"));
    }
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = framesInFlight * kMaxScopes * 2;
    VK_CHECK(vkCreateQueryPool(ctx.device, &qi, nullptr, &pool_));
    vkResetQueryPool(ctx.device, pool_, 0, qi.queryCount);
}

GPUProfiler::~GPUProfiler() {
    if (pool_) vkDestroyQueryPool(ctx_.device, pool_, nullptr);
}

void GPUProfiler::beginFrame(u32 slot) {
    if (!supported_) return;
    Frame& f = frames_[slot];
    if (f.count) {
        u64 ts[kMaxScopes * 2];
        if (vkGetQueryPoolResults(ctx_.device, pool_, slot * kMaxScopes * 2, f.count * 2, sizeof(ts), ts, sizeof(u64),
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            u32 passes = 0;
            for (u32 i = 0; i < f.count; ++i) passes += !f.side[i];
            if (totals_.size() < passes) totals_.resize(passes);
            for (u32 i = 0, k = 0; i < f.count; ++i) {
                if (f.side[i]) continue;
                totals_[k].first = f.names[i];
                const f64 ms = f64(ts[i * 2 + 1] - ts[i * 2]) * periodNs_ * 1e-6;
                totals_[k].second += ms;
                if (smoothed_.size() < passes) smoothed_.resize(passes, {f.names[i], ms});
                smoothed_[k].first = f.names[i];
                smoothed_[k].second += (ms - smoothed_[k].second) * 0.05;
                ++k;
            }
            ++samples_;
            // into the profiler's timeline (trace mode), on the CPU clock
            if (profile::mode() == PHX_PROFILE_TRACE) {
                const u64 mask = validBits_ >= 64 ? ~0ull : (1ull << validBits_) - 1;
                const u64 first = ts[0] & mask;
                f64 cpuAtFirst = 0.0; // ns
                VkCalibratedTimestampInfoKHR info[2]{{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR}, {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR}};
#if defined(_WIN32)
                info[1].timeDomain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
#else
                info[1].timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
#endif
                info[0].timeDomain = VK_TIME_DOMAIN_DEVICE_KHR;
                u64 pair[2]{}, deviation = 0;
                if (calibrate_ && calibrate_(ctx_.device, 2, info, pair, &deviation) == VK_SUCCESS) {
#if defined(_WIN32)
                    LARGE_INTEGER fq;
                    QueryPerformanceFrequency(&fq);
                    const f64 cpuNow = f64(pair[1]) * 1e9 / f64(fq.QuadPart);
#else
                    const f64 cpuNow = f64(pair[1]);
#endif
                    cpuAtFirst = cpuNow - f64((pair[0] & mask) - first & mask) * periodNs_;
                    calibrated_ = true;
                } else { // estimate: the last scope ended no later than now (the slot's fence has passed)
                    const u64 last = ts[f.count * 2 - 1] & mask;
                    cpuAtFirst = f64(profile::now()) - f64((last - first) & mask) * periodNs_;
                    calibrated_ = false;
                }
                for (u32 i = 0; i < f.count; ++i) {
                    const f64 a = cpuAtFirst + f64(((ts[i * 2] & mask) - first) & mask) * periodNs_, b = f64(((ts[i * 2 + 1] & mask) - (ts[i * 2] & mask)) & mask) * periodNs_;
                    if (f.side[i]) profile::record(PHX_EV_GPU, profile::intern(f.names[i]), u64(a), u64(b), frameCounter_, 1);
                    else profile::gpu(profile::intern(f.names[i]), u64(a), u64(b), frameCounter_);
                }
            }
        }
        ++frameCounter_;
        vkResetQueryPool(ctx_.device, pool_, slot * kMaxScopes * 2, kMaxScopes * 2);
    }
    f.count = 0;
}

void GPUProfiler::begin(VkCommandBuffer cmd, u32 slot, const char* name) {
    phxVkCheckpoint(cmd, name);
    if (!supported_) return;
    Frame& f = frames_[slot];
    if (f.count >= kMaxScopes) return;
    f.names[f.count] = name;
    f.side[f.count] = false;
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, pool_, slot * kMaxScopes * 2 + f.count * 2);
}

void GPUProfiler::beginSide(VkCommandBuffer cmd, u32 slot, const char* name) {
    if (!supported_ || frames_[slot].count >= kMaxScopes) return;
    begin(cmd, slot, name);
    frames_[slot].side[frames_[slot].count] = true;
}

void GPUProfiler::end(VkCommandBuffer cmd, u32 slot) {
    if (!supported_) return;
    Frame& f = frames_[slot];
    if (f.count >= kMaxScopes) return;
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, pool_, slot * kMaxScopes * 2 + f.count * 2 + 1);
    ++f.count;
}

std::string GPUProfiler::report() {
    std::string s = "gpu:";
    f64 sum = 0;
    for (auto& [name, total] : totals_) {
        const f64 avg = samples_ ? total / samples_ : 0.0;
        sum += avg;
        s += std::format(" {} {:.3f}", name, avg);
        total = 0;
    }
    s += std::format(" | total {:.3f} ms", sum);
    samples_ = 0;
    return s;
}

} // namespace phx
