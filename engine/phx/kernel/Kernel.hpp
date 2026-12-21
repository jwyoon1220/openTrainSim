#pragma once
// The PHX kernel (docs/engine-kernel.md 5, 6.3): entered by the bootloader with a PhxBootInfo,
// it owns the runtime from then on — logging, execution (scheduler, threads), the Executive
// (objects, modules, services), IPC, diagnostics, memory — and runs the application module.
// Internal C++: modules see only the PhxKernelApi table (phx/abi/Kernel.h).
#include "phx/abi/Diagnostics.h"
#include "phx/abi/Ipc.h"
#include "phx/abi/Memory.h"
#include "phx/abi/Object.h"
#include "phx/abi/Scheduler.h"

#include <atomic>
#include <format>
#include <memory>
#include <string>
#include <string_view>

namespace phx::kernel {

class Scheduler;
class Diagnostics;
class MemoryManager;
class ManagedHeap;
}
namespace phx::executive {
class ModuleManager;
const PhxObjectApi* objectApi();
const PhxModuleManagerApi* moduleManagerApi();
const PhxServiceApi* serviceApi();
}
namespace phx::kernel {

class Kernel {
public:
    // The one kernel of this process (valid between entry and return).
    static Kernel& get();

    int32_t run(const PhxBootInfo& boot);

    [[nodiscard]] const PhxBootInfo& boot() const { return *boot_; }
    [[nodiscard]] const PhxOsalApi& osal() const { return *boot_->osal; }
    [[nodiscard]] const PhxKernelApi& api() const { return api_; }
    [[nodiscard]] PhxKernelApi& mutableApi() { return api_; }

    void log(PhxLogLevel level, std::string_view source, std::string_view message) const;
    void requestShutdown(int32_t exitCode);
    [[nodiscard]] bool shutdownRequested() const { return shutdown_.load(std::memory_order_acquire); }
    [[nodiscard]] uint64_t nowNs() const { return boot_->osal->monotonicNs(); }
    [[nodiscard]] Scheduler& scheduler() { return *scheduler_; }
    [[nodiscard]] executive::ModuleManager& modules() { return *modules_; }
    [[nodiscard]] Diagnostics& diagnostics() { return *diagnostics_; }
    [[nodiscard]] MemoryManager& memory() { return *memory_; }
    [[nodiscard]] ManagedHeap& heap() { return *heap_; }
    void requestGcCycle();

private:
    bool start();     // the subsystems, in order
    void stop();      // and back
    int32_t runApplication();

    const PhxBootInfo* boot_ = nullptr;
    std::unique_ptr<Scheduler> scheduler_;
    std::unique_ptr<executive::ModuleManager> modules_;
    std::unique_ptr<Diagnostics> diagnostics_;
    std::unique_ptr<MemoryManager> memory_;
    HAllocator heapProbe_{};
    std::unique_ptr<ManagedHeap> heap_;
    std::unique_ptr<struct GcThread> gc_;
    PhxKernelApi api_{};
    std::atomic<bool> shutdown_{false};
    std::atomic<int32_t> exitCode_{0};
};

// The ABI tables of the kernel's areas (each in its own file), filled at start.
const PhxSchedulerApi* schedulerApi();
const PhxThreadApi* threadApi();
const PhxIpcApi* ipcApi();
const PhxDiagnosticsApi* diagnosticsApi();
const PhxMemoryApi* memoryApi();
const PhxGcApi* gcApi();

// The OSAL's last error text (for messages).
std::string osalError(const PhxOsalApi& osal);

} // namespace phx::kernel

// Logging from kernel code.
#define PHX_KLOG(level, source, ...) ::phx::kernel::Kernel::get().log(level, source, std::format(__VA_ARGS__))
