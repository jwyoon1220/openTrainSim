#include "phx/core/Log.hpp"
#include "phx/memory/Heap.h"
#include "phx/memory/Pool.h"
#include "phx/kernel/Kernel.hpp"

#include "phx/abi/Module.h"
#include "phx/executive/ModuleManager.hpp"
#include "phx/executive/ObjectManager.hpp"
#include "phx/kernel/Diagnostics.hpp"
#include "phx/kernel/Gc.hpp"
#include "phx/kernel/Ipc.hpp"
#include "phx/kernel/Memory.hpp"
#include "phx/kernel/Scheduler.hpp"
#include "phx/kernel/ThreadManager.hpp"
#include "phx/profile/Profiler.hpp"

#include <chrono>
#include <cstring>
#include <vector>
#ifndef _WIN32
#include <cxxabi.h>
#include <dlfcn.h>
#endif
#include <condition_variable>
#include <cstdio>
#include <thread>
#include <cstdlib>
#include <format>
#include <mutex>
#include <string>

namespace phx::kernel {

namespace {

Kernel gKernel;
std::mutex gLogMutex;

constexpr uint32_t kRequiredOsal = PHX_OSAL_ABI_VERSION;

const PhxKernelInfo kInfo = {
    {PHX_VERSION(1, 0), sizeof(PhxKernelInfo)}, PHX_BOOT_ABI_VERSION, kRequiredOsal, PHX_KERNEL_ABI_VERSION, 0, "phxkernel",
};

std::string_view view(PhxStringView s) { return s.data ? std::string_view(s.data, std::size_t(s.length)) : std::string_view(); }

// ---- the PhxKernelApi entry points (C ABI: no exception may leave them)
void PHX_CALL apiLog(uint32_t level, PhxStringView source, PhxStringView message) {
    try {
        Kernel::get().log(PhxLogLevel(level > uint32_t(PHX_LOG_ERROR) ? uint32_t(PHX_LOG_ERROR) : level), view(source), view(message));
    } catch (...) {
    }
}
void PHX_CALL apiRequestShutdown(int32_t exitCode) { Kernel::get().requestShutdown(exitCode); }
uint32_t PHX_CALL apiShutdownRequested() { return Kernel::get().shutdownRequested(); }

} // namespace

namespace {
// "function+0x1c (libOpenTrainSim.so)" for a return address (the memory debugger's call sites).
std::string symbolize(const void* pc) {
#ifndef _WIN32
    Dl_info info{};
    if (dladdr(pc, &info) && info.dli_fname) {
        const char* lib = std::strrchr(info.dli_fname, '/');
        lib = lib ? lib + 1 : info.dli_fname;
        if (info.dli_sname) {
            int st = 0;
            char* d = abi::__cxa_demangle(info.dli_sname, nullptr, nullptr, &st);
            std::string name = st == 0 && d ? d : info.dli_sname;
            std::free(d);
            if (name.size() > 120) name = name.substr(0, 117) + "...";
            return std::format("{}+{:#x} ({})", name, std::uintptr_t(pc) - std::uintptr_t(info.dli_saddr), lib);
        }
        return std::format("{:#x} ({})", std::uintptr_t(pc) - std::uintptr_t(info.dli_fbase), lib);
    }
#endif
    return std::format("{:#x}", std::uintptr_t(pc));
}

// The heap's tags and (full tracking) its largest live sites, as the diagnostics section "heap".
std::string heapSection(u32 maxSites) {
    PhxHeapStats st;
    phxHeapStats(&st);
    std::string j = std::format(R"({{"replacesMalloc":{},"hardenLevel":{},"tracking":{},"policyLocked":{},"mapped":{},"active":{},"dirty":{},"purged":{},"allocations":{},"frees":{},"foreignFrees":{},"arenas":{},"segments":{},"threads":{},"tags":[)",
                                st.replacesMalloc, st.hardenLevel, st.tracking, st.policyLocked, st.mapped, st.active, st.dirty, st.purged, st.allocations, st.frees,
                                st.foreignFrees, st.arenas, st.segments, st.threads);
    static PhxHeapTagStats tags[256]; // (diagnostics thread only)
    const u32 n = phxHeapTagStats(tags, 256);
    for (u32 i = 0; i < n; ++i)
        j += std::format(R"({}{{"name":"{}","allocations":{},"bytes":{},"frees":{},"liveCount":{},"liveBytes":{}}})", i ? "," : "", tags[i].name, tags[i].allocations, tags[i].bytes,
                         tags[i].frees, tags[i].liveCount, tags[i].liveBytes);
    j += "],\"sites\":[";
    if (st.tracking == 2 && maxSites) {
        std::vector<PhxHeapSite> sites(maxSites);
        const u32 k = phxHeapTopSites(sites.data(), maxSites);
        for (u32 i = 0; i < k; ++i) {
            j += std::format(R"({}{{"tag":"{}","count":{},"bytes":{},"stack":[)", i ? "," : "", phxHeapTagName(sites[i].tag), sites[i].count, sites[i].bytes);
            for (u32 f = 0; f < sites[i].frames; ++f) {
                std::string sym = symbolize(sites[i].stack[f]);
                std::erase_if(sym, [](char c) { return c == '"' || c == '\\'; });
                j += std::format(R"({}"{}")", f ? "," : "", sym);
            }
            j += "]}";
        }
    }
    j += "],\"pools\":[";
    {
        static PhxPoolStats pools[256];
        const u32 np = phxPoolStatsAll(pools, 256);
        for (u32 i = 0; i < np; ++i)
            j += std::format(R"({}{{"name":"{}","blockSize":{},"slabs":{},"emptySlabs":{},"live":{},"allocations":{}}})", i ? "," : "", pools[i].name, pools[i].blockSize,
                             pools[i].slabs, pools[i].emptySlabs, pools[i].live, pools[i].allocations);
    }
    j += "],\"hot\":[";
    if (st.tracking == 2 && maxSites) {
        std::vector<PhxHeapSite> sites(maxSites);
        const u32 k = phxHeapHotSites(sites.data(), maxSites);
        for (u32 i = 0; i < k; ++i) {
            j += std::format(R"({}{{"tag":"{}","count":{},"bytes":{},"stack":[)", i ? "," : "", phxHeapTagName(sites[i].tag), sites[i].count, sites[i].bytes);
            for (u32 f = 0; f < sites[i].frames; ++f) {
                std::string sym = symbolize(sites[i].stack[f]);
                std::erase_if(sym, [](char c) { return c == '"' || c == '\\'; });
                j += std::format(R"({}"{}")", f ? "," : "", sym);
            }
            j += "]}";
        }
    }
    uint64_t tc = 0, tb = 0;
    phxHeapTrackedTotals(&tc, &tb);
    j += std::format(R"(],"trackedCount":{},"trackedBytes":{}}})", tc, tb);
    return j;
}

void kernelSampler(void*) { // (profiler collector thread, during captures)
    Kernel& k = Kernel::get();
    { // live bytes per heap tag
        static PhxHeapTagStats tags[256];
        const u32 n = phxHeapTagStats(tags, 256);
        for (u32 i = 0; i < n; ++i) profile::counter(profile::intern((std::string("mem.tag.") + tags[i].name).c_str()), i64(tags[i].liveBytes));
    }
    for (const auto& a : k.memory().list()) {
        const u32 id = profile::intern(("mem." + a.name).c_str());
        profile::counter(id, i64(a.bytes));
    }
    const PhxGcStats g = k.heap().stats();
    profile::counter(PHX_PROFILE_NAME("gc.heapBytes"), i64(g.bytes));
    profile::counter(PHX_PROFILE_NAME("gc.objects"), i64(g.objects));
    u64 queued = 0;
    const auto load = k.scheduler().load();
    for (const std::size_t q : load.queued) queued += q;
    profile::counter(PHX_PROFILE_NAME("sched.queued"), i64(queued));
    profile::counter(PHX_PROFILE_NAME("sched.running"), i64(load.running));
    for (const auto& p : Ipc::get().ports()) profile::counter(profile::intern(("ipc.depth." + p.name).c_str()), i64(p.depth));
}
} // namespace

Kernel& Kernel::get() { return gKernel; }

// The memory thread (role Memory, "phx-mem"): the allocators' housekeeping and the collector.
// Every 50 ms (or when a cycle is asked for) it gives the general-purpose heap ~1 ms (free pages
// idle past the decay purged, huge allocations freed meanwhile released: system calls frame
// threads then never make), then collects the managed heap in 1 ms slices if it wants a cycle.
struct GcThread {
    ManagedHeap& heap;
    std::mutex m;
    std::condition_variable_any cv;
    bool requested = false;
    ServiceThread thread;
    explicit GcThread(ManagedHeap& h) : heap(h) {
        phxHeapSetDeferred(1); // (the frame threads no longer purge or unmap: this thread does)
        thread = ServiceThread("phx-mem", [this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                bool collect;
                {
                    std::unique_lock l(m);
                    cv.wait_for(l, stop, std::chrono::milliseconds(50), [&] { return requested; });
                    if (stop.stop_requested()) break;
                    collect = requested || heap.wantsCycle();
                    requested = false;
                }
                {
                    PHX_PROFILE_SCOPE("mem.heapMaintain");
                    phxHeapMaintain(1000000);
                }
                if (!collect) continue;
                while (!stop.stop_requested() && !heap.collect(1000000)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }, jobs::ThreadRole::Memory);
    }
    ~GcThread() {
        phxHeapSetDeferred(0);
        thread.requestStop();
        cv.notify_all();
        thread.join();
    }
};

void Kernel::requestGcCycle() {
    if (!gc_) return;
    {
        std::lock_guard l(gc_->m);
        gc_->requested = true;
    }
    gc_->cv.notify_all();
}

std::string osalError(const PhxOsalApi& osal) {
    char b[512];
    uint64_t n = 0;
    return osal.lastError(b, sizeof b, &n) == PHX_OK ? std::string(b) : std::string("(no detail)");
}

void Kernel::log(PhxLogLevel level, std::string_view source, std::string_view message) const {
    static constexpr const char* kNames[] = {"DBG", "INF", "WRN", "ERR"};
    const double t = boot_ ? double(nowNs() - boot_->bootStartNs) * 1e-9 : 0.0;
    std::lock_guard lock(gLogMutex);
    std::FILE* out = level >= PHX_LOG_WARN ? stderr : stdout;
    std::fprintf(out, "[%9.3f %s] %.*s: %.*s\n", t, kNames[level], int(source.size()), source.data(), int(message.size()), message.data());
    std::fflush(out);
}

void Kernel::requestShutdown(int32_t exitCode) {
    exitCode_.store(exitCode, std::memory_order_relaxed);
    shutdown_.store(true, std::memory_order_release);
}

int32_t Kernel::run(const PhxBootInfo& boot) {
    boot_ = &boot;
    shutdown_ = false, exitCode_ = 0;
    api_ = {};
    api_.header = {PHX_KERNEL_ABI_VERSION, sizeof(PhxKernelApi)};
    api_.boot = &boot;
    api_.osal = boot.osal;
    api_.log = apiLog;
    api_.requestShutdown = apiRequestShutdown;
    api_.shutdownRequested = apiShutdownRequested;
    PhxOsalInfo info{};
    info.header.size = sizeof info;
    osal().getInfo(&info);
    PHX_KLOG(PHX_LOG_INFO, "kernel", "PHX kernel {}.{} on {} ({}, {} CPUs, page {} B), boot ABI {}.{}, OSAL ABI {}.{}", PHX_VERSION_MAJOR(kInfo.header.abiVersion),
             PHX_VERSION_MINOR(kInfo.header.abiVersion), info.osName, info.backendName, info.logicalCpus, info.pageSize, PHX_VERSION_MAJOR(boot.header.abiVersion),
             PHX_VERSION_MINOR(boot.header.abiVersion), PHX_VERSION_MAJOR(boot.osal->header.abiVersion), PHX_VERSION_MINOR(boot.osal->header.abiVersion));
    if (!start()) {
        stop();
        return PHX_BOOT_EXIT_KERNEL_FAULT;
    }
    PHX_KLOG(PHX_LOG_INFO, "kernel", "up in {:.1f} ms since boot{}", double(nowNs() - boot.bootStartNs) * 1e-6, boot.flags & PHX_BOOT_HEADLESS ? " (headless)" : "");
    const int32_t code = runApplication();
    stop();
    PHX_KLOG(PHX_LOG_INFO, "kernel", "shut down, exit code {}", code);
    boot_ = nullptr;
    return code;
}

// The subsystems, in dependency order; stop() takes them down in reverse.
bool Kernel::start() {
    // execution: the booting thread is the supervisor; the scheduler's workers register themselves
    ThreadManager::get().registerCurrent(jobs::ThreadRole::Supervisor, "phx-supervisor");
    log::setThreadRegistrar([] { ThreadManager::get().registerCurrent(jobs::ThreadRole::Logging, "phx-log"); });
    PhxOsalInfo info{};
    info.header.size = sizeof info;
    osal().getInfo(&info);
    u32 workers = jobs::defaultWorkerCount(info.logicalCpus);
    if (PHX_ABI_HAS(boot_, PhxBootInfo, workers) && boot_->workers) workers = boot_->workers; // --phx-workers
    scheduler_ = std::make_unique<Scheduler>(Scheduler::Config{.workers = workers});
    api_.scheduler = schedulerApi();
    api_.threads = threadApi();
    PHX_KLOG(PHX_LOG_INFO, "kernel", "scheduler: {} workers", scheduler_->workers());
    // the Executive
    modules_ = std::make_unique<executive::ModuleManager>(osal(), api_);
    api_.objects = executive::objectApi();
    api_.modules = executive::moduleManagerApi();
    api_.services = executive::serviceApi();
    api_.ipc = ipcApi();
    // diagnostics, and the local endpoint phxctl talks to (PHX_DIAG_PORT, else any free port)
    diagnostics_ = std::make_unique<Diagnostics>(osal());
    api_.diagnostics = diagnosticsApi();
    const char* p = std::getenv("PHX_DIAG_PORT");
    if (!(p && std::string_view(p) == "off")) {
        if (diagnostics_->listen(u16(p ? std::atoi(p) : 0))) PHX_KLOG(PHX_LOG_INFO, "kernel", "diagnostics on 127.0.0.1:{} (phxctl)", diagnostics_->port());
        else PHX_KLOG(PHX_LOG_WARN, "kernel", "diagnostics endpoint not available");
    }
    // memory: the allocator registry; pressure → diagnostics event + IPC topic "phx.memory.pressure"
    memory_ = std::make_unique<MemoryManager>(&osal());
    memory_->onPressure([this](const Allocator& a) {
        diagnostics_->event(PHX_LOG_WARN, "memory", std::format("{} over budget: {} / {} bytes", a.name(), a.bytes.load(), a.budget.load()));
        Message m;
        m.type = 1;
        m.payload.assign(a.name().begin(), a.name().end());
        Ipc::get().publish("phx.memory.pressure", m);
    });
    { // the general-purpose heap (the process's malloc) in the registry: its bytes in use and calls
        memory_->registerExternal("heap", [](void*, uint64_t* bytes, uint64_t* allocations) {
            PhxHeapStats s;
            phxHeapStats(&s);
            *bytes = s.smallAllocated + s.largeAllocated + s.hugeAllocated;
            *allocations = s.allocations - s.frees;
        }, nullptr, "kernel", &heapProbe_);
    }
    api_.memory = memoryApi();
    // the managed heap and its GC-role thread (idle until there is something to collect)
    heap_ = std::make_unique<ManagedHeap>();
    if (const char* g = std::getenv("PHX_GC_THREAD"); !(g && std::string_view(g) == "off")) gc_ = std::make_unique<GcThread>(*heap_); // (off: ablation)
    api_.gc = gcApi();
    api_.profiler = profile::api(); // (this library's copy is the process's master)
    profile::addSampler(kernelSampler, nullptr);
    diagnostics_->addProvider("memory", [](void*, void* w, PhxJsonAppend out) {
        std::string j = "{\"allocators\":[";
        bool first = true;
        for (const auto& a : Kernel::get().memory().list()) {
            static constexpr const char* kinds[] = {"general", "arena", "pool", "page", "external"};
            j += std::format(R"({}{{"name":"{}","kind":"{}","owner":"{}","bytes":{},"peak":{},"allocations":{},"total":{},"budget":{},"overBudget":{}}})", first ? "" : ",",
                             a.name, kinds[a.kind], a.owner, a.bytes, a.peak, a.allocations, a.total, a.budget, a.overBudget ? "true" : "false");
            first = false;
        }
        j += "]}";
        out(w, j.data(), j.size());
    }, nullptr, "kernel");
    diagnostics_->addProvider("heap", [](void*, void* w, PhxJsonAppend out) {
        const std::string j = heapSection(20);
        out(w, j.data(), j.size());
    }, nullptr, "kernel");
    diagnostics_->addProvider("gc", [](void*, void* w, PhxJsonAppend out) {
        const PhxGcStats g = Kernel::get().heap().stats();
        static constexpr const char* phases[] = {"idle", "mark", "sweep"};
        const std::string j = std::format(R"({{"phase":"{}","objects":{},"bytes":{},"roots":{},"pinned":{},"weak":{},"cycles":{},"collected":{},"finalized":{},"reclaimedBytes":{},"lastPauseUs":{:.1f},"maxPauseUs":{:.1f}}})",
                                          phases[g.phase], g.objects, g.bytes, g.roots, g.pinned, g.weak, g.cycles, g.collected, g.finalized, g.reclaimedBytes,
                                          double(g.lastPauseNs) * 1e-3, double(g.maxPauseNs) * 1e-3);
        out(w, j.data(), j.size());
    }, nullptr, "kernel");
    diagnostics_->event(PHX_LOG_INFO, "kernel", std::format("booted: {} workers", scheduler_->workers()));
    return true;
}

void Kernel::stop() {
    if (diagnostics_) diagnostics_->event(PHX_LOG_INFO, "kernel", "shutting down");
    if (modules_) {
        modules_->unloadAll(5000000000ull); // reverse load order
        modules_.reset();
    }
    if (phxHeapTracking() == 2) { // the memory debugger: what is still allocated, by site (modules stay mapped for the names)
        uint64_t count = 0, bytes = 0;
        phxHeapTrackedTotals(&count, &bytes);
        PHX_KLOG(PHX_LOG_WARN, "heap", "{} allocation(s), {} bytes still live at shutdown (largest sites follow)", count, bytes);
        PhxHeapSite sites[16];
        const u32 n = phxHeapTopSites(sites, 16);
        for (u32 i = 0; i < n; ++i) {
            std::string where;
            for (u32 f = 0; f < sites[i].frames && f < 6; ++f) where += (f ? " <- " : "") + symbolize(sites[i].stack[f]);
            PHX_KLOG(PHX_LOG_WARN, "heap", "  {} x{} {} B: {}", phxHeapTagName(sites[i].tag), sites[i].count, sites[i].bytes, where);
        }
    }
    gc_.reset(); // (stops the GC thread before the heap goes)
    profile::removeSampler(kernelSampler, nullptr);
    // Stop memory and GC diagnostics before removing the objects they query.
    api_.diagnostics = nullptr;
    diagnostics_.reset();
    api_.gc = nullptr, api_.memory = nullptr;
    heap_.reset();
    if (memory_ && heapProbe_.value) memory_->destroy(heapProbe_);
    heapProbe_ = {};
    memory_.reset();
    for (const auto& t : executive::ObjectManager::get().leaks())
        PHX_KLOG(PHX_LOG_WARN, "objects", "{} {} object(s) of type {} ({}) still alive at shutdown", t.live, t.owner.empty() ? "" : t.owner, t.name, t.kind);
    api_.objects = nullptr, api_.modules = nullptr, api_.services = nullptr, api_.ipc = nullptr;
    api_.scheduler = nullptr, api_.threads = nullptr;
    if (scheduler_) {
        const Scheduler::Stats st = scheduler_->stats();
        u64 executed = 0;
        for (u64 n : st.executed) executed += n;
        scheduler_.reset(); // drops what is still queued, waits for what runs
        PHX_KLOG(PHX_LOG_INFO, "kernel", "scheduler stopped: {} tasks, {} jobs, {} steals", executed, st.jobs.executed, st.jobs.steals);
    }
    ThreadManager::get().unregisterCurrent();
}

// The application: a module like any other, loaded and started by the Module Manager, then run
// on this (the main) thread; it is unloaded with everything else in stop().
int32_t Kernel::runApplication() {
    const std::string path(boot_->applicationPath.data, std::size_t(boot_->applicationPath.length));
    HModule app{};
    std::string error;
    if (modules_->load(path, &app, &error, true) != PHX_OK) {
        PHX_KLOG(PHX_LOG_ERROR, "kernel", "application: {}", error);
        return PHX_BOOT_EXIT_APPLICATION;
    }
    diagnostics_->event(PHX_LOG_INFO, "kernel", "application " + path + " started");
    int32_t code = PHX_BOOT_EXIT_APPLICATION;
    const PhxResult r = modules_->run(app, boot_->argc, boot_->argv, &code);
    diagnostics_->event(PHX_LOG_INFO, "kernel", std::format("application ended with {}", code));
    if (r == PHX_E_UNSUPPORTED) PHX_KLOG(PHX_LOG_ERROR, "kernel", "{} is a module, not an application (no run)", path);
    return r == PHX_OK ? code : PHX_BOOT_EXIT_APPLICATION;
}

} // namespace phx::kernel

PHX_EXTERN_C PHX_EXPORT const PhxKernelInfo* PHX_CALL phxKernelQuery() { return &phx::kernel::kInfo; }

PHX_EXTERN_C PHX_EXPORT int32_t PHX_CALL phxKernelEntry(const PhxBootInfo* boot) {
    // (the 1.0 prefix is required; 1.1 fields are read when present)
    if (!boot || !phxAbiAccepts(&boot->header, PHX_BOOT_ABI_MAJOR, offsetof(PhxBootInfo, workers)) || !boot->osal ||
        !phxAbiAccepts(&boot->osal->header, PHX_OSAL_ABI_MAJOR, sizeof(PhxOsalApi)) || boot->argc < 1 || !boot->argv) {
        std::fprintf(stderr, "phxkernel: boot info rejected (wrong boot protocol or OSAL)\n");
        return PHX_BOOT_EXIT_BOOT_INFO;
    }
    try {
        return phx::kernel::Kernel::get().run(*boot);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "phxkernel: fault: %s\n", e.what());
    } catch (...) {
        std::fprintf(stderr, "phxkernel: fault\n");
    }
    return PHX_BOOT_EXIT_KERNEL_FAULT;
}
