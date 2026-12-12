/* PHX runtime ABI: the kernel's execution services (docs/engine-kernel.md 6.7).
 *
 * Scheduler: tasks at one of six levels (0 Critical, 1 Near, 2 View | 3 Ahead, 4 Far | 5 Idle),
 * most urgent first, FIFO within a level; prefetch levels (3–5) never occupy every worker and,
 * under a frame budget, only start while it lasts (at least one per frame). A queued task can be
 * raised or cancelled. A PhxTask ticket is owned by the caller and released with releaseTask
 * (the task runs whether or not its ticket is kept).
 *
 * Threads: the registry of the runtime's threads by role, and service threads for blocking work
 * (stopped cooperatively: the body polls stopRequested). */
#ifndef PHX_ABI_SCHEDULER_H
#define PHX_ABI_SCHEDULER_H

#include "phx/abi/Kernel.h"

#define PHX_SCHEDULER_ABI_VERSION PHX_VERSION(1, 0)
#define PHX_THREAD_ABI_VERSION PHX_VERSION(1, 0)

typedef enum PhxTaskLevel {
    PHX_TASK_CRITICAL = 0,
    PHX_TASK_NEAR = 1,
    PHX_TASK_VIEW = 2,
    PHX_TASK_AHEAD = 3,
    PHX_TASK_FAR = 4,
    PHX_TASK_IDLE = 5
} PhxTaskLevel;
#define PHX_TASK_LEVELS 6

/* Values are ABI (the kernel's ThreadRole): append only. */
typedef enum PhxThreadRole {
    PHX_THREAD_EXTERNAL = 0,
    PHX_THREAD_SUPERVISOR = 1,
    PHX_THREAD_RENDER = 2,
    PHX_THREAD_WORKER = 3,
    PHX_THREAD_SERVICE = 4,
    PHX_THREAD_MEMORY = 5, /* allocators' housekeeping and the managed heap's collector ("mem") */
    PHX_THREAD_PHYSICS = 6, /* simulation steps */
    PHX_THREAD_AUDIO = 7,   /* audio update, mixing */
    PHX_THREAD_IO = 8,      /* file reads and writes */
    PHX_THREAD_NETWORK = 9, /* sockets, connection timers */
    PHX_THREAD_INPUT = 10,  /* input events */
    PHX_THREAD_LOGGING = 11, /* the log's output */
    PHX_THREAD_UI = 12       /* window manager, widgets, layout, geometry, the DWM's composition */
} PhxThreadRole;
#define PHX_THREAD_ROLES 13
#define PHX_THREAD_GC PHX_THREAD_MEMORY /* (the old name) */

typedef struct PhxTask PhxTask;
typedef struct PhxServiceThread PhxServiceThread;
typedef void(PHX_CALL* PhxTaskFn)(void* user);
typedef void(PHX_CALL* PhxRangeFn)(void* user, uint32_t begin, uint32_t end);
typedef void(PHX_CALL* PhxServiceFn)(void* user, PhxServiceThread* self);

typedef struct PhxSchedulerLoad {
    PhxAbiHeader header;
    uint64_t queued[PHX_TASK_LEVELS];
    uint32_t running;
    uint32_t workers;
} PhxSchedulerLoad;

typedef struct PhxSchedulerStats {
    PhxAbiHeader header;
    uint64_t submitted[PHX_TASK_LEVELS], executed[PHX_TASK_LEVELS], cancelled[PHX_TASK_LEVELS];
    uint64_t waitNsTotal[PHX_TASK_LEVELS], waitNsMax[PHX_TASK_LEVELS], runNsTotal[PHX_TASK_LEVELS];
    uint64_t deferredByReservation, deferredByBudget, jobsExecuted, jobsStolen;
} PhxSchedulerStats;

struct PhxSchedulerApi {
    PhxAbiHeader header;
    /* `ticket` may be NULL (fire and forget). PHX_E_CLOSED while the kernel shuts down. */
    PhxResult(PHX_CALL* submit)(PhxTaskFn fn, void* user, uint32_t level, PhxTask** ticket);
    uint32_t(PHX_CALL* raise)(PhxTask* ticket, uint32_t level);  /* 1: raised (it was queued and the level more urgent) */
    uint32_t(PHX_CALL* cancel)(PhxTask* ticket);                 /* 1: removed before it started */
    void(PHX_CALL* releaseTask)(PhxTask* ticket);
    void(PHX_CALL* waitIdle)(void);                              /* not from inside a task */
    void(PHX_CALL* beginFrame)(uint64_t backgroundBudgetNs);     /* 0: unlimited */
    /* Blocking parallel loop over [0, count) in chunks of at most `grain`, on the workers. */
    void(PHX_CALL* parallelFor)(uint32_t count, uint32_t grain, PhxRangeFn fn, void* user);
    PhxResult(PHX_CALL* load)(PhxSchedulerLoad* out);
    PhxResult(PHX_CALL* stats)(PhxSchedulerStats* out);
};

typedef struct PhxThreadInfo {
    PhxAbiHeader header;
    uint32_t id;
    uint32_t role; /* PhxThreadRole */
    uint64_t osId;
    char name[48];
} PhxThreadInfo;

struct PhxThreadApi {
    PhxAbiHeader header;
    uint32_t(PHX_CALL* registerCurrent)(uint32_t role, PhxStringView name); /* registry id */
    void(PHX_CALL* unregisterCurrent)(void);
    uint32_t(PHX_CALL* count)(void);
    PhxResult(PHX_CALL* describe)(uint32_t index, PhxThreadInfo* out); /* a snapshot entry */
    /* A dedicated named thread (role PHX_THREAD_SERVICE or later) running body(user, self). */
    PhxResult(PHX_CALL* startService)(PhxStringView name, uint32_t role, PhxServiceFn body, void* user, PhxServiceThread** out);
    uint32_t(PHX_CALL* stopRequested)(PhxServiceThread* thread); /* the body polls this */
    void(PHX_CALL* requestStop)(PhxServiceThread* thread);
    void(PHX_CALL* joinService)(PhxServiceThread* thread);       /* requests a stop, waits, frees */
};

#endif
