#pragma once
// What a thread is for (the kernel's thread registry, diagnostics, traces).

#include "phx/core/Types.hpp"

namespace phx::jobs {

// Values are ABI (PhxThreadRole, phx/abi/Scheduler.h): append only. Roles are not priorities.
enum class ThreadRole : u8 {
    External = 0,
    Supervisor = 1,
    Render = 2,
    Worker = 3,
    Service = 4,
    Memory = 5, // allocators' housekeeping and the managed heap's collector ("mem"; was GC)
    Physics = 6, // simulation steps
    Audio = 7,   // audio update, mixing
    IO = 8,      // file reads and writes
    Network = 9, // sockets, connection timers
    Input = 10,  // input events
    Logging = 11, // the log's output
    UI = 12       // window manager, widgets, layout, geometry, the DWM's composition
};
inline constexpr u32 kThreadRoles = 13;
// "external", "supervisor", … (diagnostics, traces); "?" past the known roles.
inline const char* threadRoleName(u32 role) {
    static constexpr const char* n[kThreadRoles] = {"external", "supervisor", "render", "worker", "service", "mem",
                                                    "physics", "audio", "io", "network", "input", "logging", "ui"};
    return role < kThreadRoles ? n[role] : "?";
}
inline const char* threadRoleName(ThreadRole role) { return threadRoleName(u32(role)); }

// Hardware threads kept for the threads that make frames (the supervisor's game loop, render,
// physics); the default number of workers is the rest.
inline constexpr u32 kFrameThreads = 3;
inline u32 defaultWorkerCount(u32 hardwareThreads) { return hardwareThreads > kFrameThreads ? hardwareThreads - kFrameThreads : 1; }

} // namespace phx::jobs
