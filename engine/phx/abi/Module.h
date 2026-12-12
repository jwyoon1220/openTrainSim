/* PHX runtime ABI: modules, services and applications (docs/engine-kernel.md 6.5).
 *
 * A module is a dynamically loaded library exporting phxModuleQuery. Its table names it, its
 * version and the modules it depends on, and the lifecycle functions the Module Manager calls on
 * the main thread, never re-entrantly:
 *
 *   Loaded -initialize-> Initialized -start-> Running -stop-> Stopped -drain-> Drained
 *   Initialized / Drained -shutdown-> ShutDown (may be unloaded)
 *
 * A failing initialize unloads the module; a failing start goes to shutdown. drain refuses new
 * requests and waits (up to its timeout) for outstanding jobs, callbacks and requests; on
 * PHX_E_TIMEOUT or PHX_E_BUSY the module is not unloaded before process exit. An application
 * module also has run(), called after start on the main thread; its return value is the exit
 * code. Hot reloading is not supported. */
#ifndef PHX_ABI_MODULE_H
#define PHX_ABI_MODULE_H

#include "phx/abi/Kernel.h"

#define PHX_MODULE_ABI_MAJOR 1
#define PHX_MODULE_ABI_MINOR 0
#define PHX_MODULE_ABI_VERSION PHX_VERSION(PHX_MODULE_ABI_MAJOR, PHX_MODULE_ABI_MINOR)

typedef enum PhxModuleState {
    PHX_MODULE_LOADED = 0,
    PHX_MODULE_INITIALIZED = 1,
    PHX_MODULE_RUNNING = 2,
    PHX_MODULE_STOPPED = 3,
    PHX_MODULE_DRAINED = 4,
    PHX_MODULE_SHUT_DOWN = 5,
    PHX_MODULE_FAILED = 6
} PhxModuleState;

typedef struct PhxModuleApi {
    PhxAbiHeader header;
    const char* name;                /* unique, e.g. "phx.test", "opentrainsim" */
    uint32_t version;                /* PHX_VERSION(major, minor) of the module itself */
    uint32_t dependencyCount;
    const char* const* dependencies; /* names of modules that must be running first */
    PhxResult(PHX_CALL* initialize)(const PhxKernelApi* kernel, HModule self);
    PhxResult(PHX_CALL* start)(void);
    PhxResult(PHX_CALL* stop)(void);
    PhxResult(PHX_CALL* drain)(uint64_t timeoutNs);
    PhxResult(PHX_CALL* shutdown)(void);
    /* Applications only (NULL for other modules): the main loop. */
    int32_t(PHX_CALL* run)(int32_t argc, const char* const* argv);
} PhxModuleApi;

typedef PhxResult(PHX_CALL* PhxModuleQueryFn)(uint32_t kernelAbiMajor, const PhxModuleApi** out);
#define PHX_MODULE_QUERY_SYMBOL "phxModuleQuery"

/* ---- Module Manager (kernel side) */
#define PHX_MODULE_MANAGER_ABI_VERSION PHX_VERSION(1, 0)
typedef struct PhxModuleInfo {
    PhxAbiHeader header;
    HModule handle;
    uint32_t state; /* PhxModuleState */
    uint32_t version;
    char name[64];
    char path[256];
} PhxModuleInfo;
struct PhxModuleManagerApi {
    PhxAbiHeader header;
    /* Loads, initialises and starts the module at `path` (and nothing else: dependencies must be
     * running already, or PHX_E_NOT_FOUND). */
    PhxResult(PHX_CALL* load)(PhxStringView path, HModule* out);
    /* stop → drain → shutdown → unload; PHX_E_BUSY if others depend on it or drain timed out. */
    PhxResult(PHX_CALL* unload)(HModule module, uint64_t drainTimeoutNs);
    PhxResult(PHX_CALL* find)(PhxStringView name, HModule* out);
    uint32_t(PHX_CALL* count)(void);
    PhxResult(PHX_CALL* info)(uint32_t index, PhxModuleInfo* out); /* in load order */
};

/* ---- Services: versioned function tables modules offer each other */
#define PHX_SERVICE_ABI_VERSION PHX_VERSION(1, 0)
struct PhxServiceApi {
    PhxAbiHeader header;
    /* `table` stays owned by the module and valid until it unregisters (at the latest in stop). */
    PhxResult(PHX_CALL* registerService)(HModule owner, PhxStringView name, uint32_t version, const void* table, HService* out);
    PhxResult(PHX_CALL* unregisterService)(HService service);
    /* The newest registered `name` whose major equals minVersion's and minor is at least it. */
    PhxResult(PHX_CALL* findService)(PhxStringView name, uint32_t minVersion, const void** table, HService* out);
    uint32_t(PHX_CALL* count)(void);
    PhxResult(PHX_CALL* describe)(uint32_t index, char* name, uint64_t capacity, uint32_t* version, HModule* owner);
};

#endif
