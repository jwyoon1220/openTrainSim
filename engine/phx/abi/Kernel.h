/* PHX runtime ABI: what the kernel offers to modules (docs/engine-kernel.md 6.3).
 *
 * One PhxKernelApi per runtime, handed to every module in phxModuleQuery / initialize. It is a
 * table of tables: each area (scheduler, objects, IPC, ...) has its own versioned table, defined
 * in its own header, so areas grow independently. A NULL area pointer means the kernel does not
 * offer that area. Modules look tables up once and call through them directly afterwards — the
 * kernel is not on the path of every operation. */
#ifndef PHX_ABI_KERNEL_H
#define PHX_ABI_KERNEL_H

#include "phx/abi/Boot.h"
#include "phx/abi/Handle.h"

#define PHX_KERNEL_ABI_MAJOR 1
#define PHX_KERNEL_ABI_MINOR 1
#define PHX_KERNEL_ABI_VERSION PHX_VERSION(PHX_KERNEL_ABI_MAJOR, PHX_KERNEL_ABI_MINOR)

typedef enum PhxLogLevel { PHX_LOG_DEBUG = 0, PHX_LOG_INFO = 1, PHX_LOG_WARN = 2, PHX_LOG_ERROR = 3 } PhxLogLevel;

typedef struct PhxSchedulerApi PhxSchedulerApi;     /* phx/abi/Scheduler.h */
typedef struct PhxThreadApi PhxThreadApi;           /* phx/abi/Scheduler.h */
typedef struct PhxObjectApi PhxObjectApi;           /* phx/abi/Object.h */
typedef struct PhxModuleManagerApi PhxModuleManagerApi; /* phx/abi/Module.h */
typedef struct PhxServiceApi PhxServiceApi;         /* phx/abi/Module.h */
typedef struct PhxIpcApi PhxIpcApi;                 /* phx/abi/Ipc.h */
typedef struct PhxDiagnosticsApi PhxDiagnosticsApi; /* phx/abi/Diagnostics.h */
typedef struct PhxMemoryApi PhxMemoryApi;           /* phx/abi/Memory.h */
typedef struct PhxProfilerApi PhxProfilerApi;       /* phx/abi/Profiler.h (1.1) */
typedef struct PhxGcApi PhxGcApi;                   /* phx/abi/Memory.h */

typedef struct PhxKernelApi {
    PhxAbiHeader header;
    const PhxBootInfo* boot;
    const PhxOsalApi* osal;
    /* The kernel's log (one sink for every module: modules must not keep their own). `source`:
     * a short subsystem name. */
    void(PHX_CALL* log)(uint32_t level, PhxStringView source, PhxStringView message);
    /* Ask the runtime to shut down: the application's run() should return soon after. */
    void(PHX_CALL* requestShutdown)(int32_t exitCode);
    uint32_t(PHX_CALL* shutdownRequested)(void);
    const PhxSchedulerApi* scheduler;
    const PhxThreadApi* threads;
    const PhxObjectApi* objects;
    const PhxModuleManagerApi* modules;
    const PhxServiceApi* services;
    const PhxIpcApi* ipc;
    const PhxDiagnosticsApi* diagnostics;
    const PhxMemoryApi* memory;
    const PhxGcApi* gc;
    /* 1.1: the process's profiler (modules attach their copy; null when not offered) */
    const PhxProfilerApi* profiler;
} PhxKernelApi;

#endif
