/* PHX runtime ABI: diagnostics (docs/engine-kernel.md 6.9). One registry for the whole process:
 * counters and gauges modules register (a counter add is one atomic add: cheap enough for release
 * builds), providers that contribute a JSON section on demand (a module's own tables), and a ring
 * of runtime events (boot, module loads, shutdown). snapshotJson writes everything the kernel
 * knows — modules, services, threads, scheduler, objects, IPC ports, counters, providers, events —
 * as one JSON document: the in-game monitor, phxctl and external tools all read this. */
#ifndef PHX_ABI_DIAGNOSTICS_H
#define PHX_ABI_DIAGNOSTICS_H

#include "phx/abi/Kernel.h"

#define PHX_DIAGNOSTICS_ABI_VERSION PHX_VERSION(1, 0)

typedef enum PhxCounterKind { PHX_COUNTER = 0, PHX_GAUGE = 1 } PhxCounterKind;
typedef uint32_t PhxCounterId; /* 0: none */

/* A provider appends one JSON value (an object or array) for its section, through `append`. */
typedef void(PHX_CALL* PhxJsonAppend)(void* writer, const char* json, uint64_t length);
typedef void(PHX_CALL* PhxDiagnosticsProvider)(void* user, void* writer, PhxJsonAppend append);

struct PhxDiagnosticsApi {
    PhxAbiHeader header;
    /* The same name twice gives the same id. */
    PhxCounterId(PHX_CALL* registerCounter)(PhxStringView name, uint32_t kind, HModule owner);
    void(PHX_CALL* add)(PhxCounterId counter, int64_t delta); /* any thread */
    void(PHX_CALL* set)(PhxCounterId counter, int64_t value); /* gauges; any thread */
    int64_t(PHX_CALL* value)(PhxCounterId counter);
    PhxResult(PHX_CALL* registerProvider)(PhxStringView section, PhxDiagnosticsProvider provider, void* user, HModule owner);
    PhxResult(PHX_CALL* unregisterProvider)(PhxStringView section);
    void(PHX_CALL* event)(uint32_t level, PhxStringView source, PhxStringView text); /* into the event ring (and the log) */
    /* The whole state as JSON into the caller's buffer (*length: the full size; PHX_E_BUFFER_TOO_SMALL
     * if it does not fit, then call again with a larger one). */
    PhxResult(PHX_CALL* snapshotJson)(char* buffer, uint64_t capacity, uint64_t* length);
    /* The local TCP port phxctl reaches this runtime on (127.0.0.1); 0: not listening. */
    uint32_t(PHX_CALL* port)(void);
};

#endif
