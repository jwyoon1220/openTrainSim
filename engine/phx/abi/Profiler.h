/* PHX runtime ABI: the unified profiler (docs/engine-kernel.md "프로파일러").
 *
 * Every thread records into its own preallocated ring of fixed-size events (single producer, no
 * lock, no allocation, no formatting); names are interned ids. The kernel's profiler is the one
 * collector of the process: a module's own copy of the profiler code attaches to it (names are
 * interned and thread buffers registered through this table), so one capture shows every thread.
 * Collection and serialisation happen outside the recording paths (the diagnostics thread,
 * phxctl, the monitor).
 *
 * Modes: 0 off (a scope costs one load and a branch), 1 counters (per-name call counts and
 * inclusive / exclusive times, no timeline), 2 trace (counters + every event into the rings). */
#ifndef PHX_ABI_PROFILER_H
#define PHX_ABI_PROFILER_H

#include "phx/abi/Types.h"

#define PHX_PROFILER_ABI_VERSION PHX_VERSION(1, 1)

typedef enum PhxProfileMode { PHX_PROFILE_OFF = 0, PHX_PROFILE_COUNTERS = 1, PHX_PROFILE_TRACE = 2 } PhxProfileMode;

/* Event types (ABI: append only). */
typedef enum PhxProfileEventType {
    PHX_EV_SCOPE = 1,       /* t: start, dur, name; arg2: thread CPU time ns (PHX_PROFILE_CPU=1, else 0) */
    PHX_EV_INSTANT = 2,     /* t, name, arg */
    PHX_EV_COUNTER = 3,     /* t, name, arg: value (int64) */
    PHX_EV_FRAME = 4,       /* t: frame start, dur: frame time, arg: frame number */
    PHX_EV_TICK = 5,        /* t, arg: simulation tick */
    PHX_EV_JOB_SUBMIT = 6,  /* t, name: level, arg: correlation */
    PHX_EV_JOB_RUN = 7,     /* t: start, dur, name: level, arg: correlation, arg2: queue wait ns */
    PHX_EV_WAIT = 8,        /* t: start, dur, name: what was waited on, arg: a job counter (0: none) */
    PHX_EV_IPC_SEND = 9,    /* t, name: port, arg: correlation, arg2: queue depth */
    PHX_EV_IPC_RECEIVE = 10,/* t, name: port, arg: correlation, arg2: queue latency ns */
    PHX_EV_ALLOC = 11,      /* t, name: allocator, arg: size, arg2: address */
    PHX_EV_FREE = 12,       /* t, name: allocator, arg: size, arg2: address */
    PHX_EV_GC = 13,         /* t: start, dur, name: phase (begin/mark/sweep/cycle), arg: objects */
    PHX_EV_GPU = 14,        /* t: start (CPU domain), dur, name: pass (queue in arg2: 0 graphics, 1 upload), arg: frame */
    PHX_EV_JOB_EXEC = 15,   /* job system job: t, dur, arg: the counter it signals (0: none), arg2: priority */
    PHX_EV_COUNTER_DONE = 16, /* t, arg: a job counter that reached zero (its waiters may go) */
    PHX_EV_JOB_AFTER = 17,  /* t, arg: the counter a job submitted with submitAfter waits for */
    PHX_EV_LOCK = 18        /* t: start, dur: time to acquire a contended lock, name: the lock */
} PhxProfileEventType;

typedef struct PhxProfileEvent { /* 40 bytes */
    uint64_t t;    /* ns, monotonic (the OSAL clock domain) */
    uint64_t dur;  /* ns */
    uint64_t arg;
    uint64_t arg2;
    uint32_t name; /* interned id */
    uint16_t type; /* PhxProfileEventType */
    uint16_t depth;/* scope nesting depth */
} PhxProfileEvent;

/* Counters mode: per name id, written by the owner thread only (relaxed), read by the collector. */
typedef struct PhxProfileStat {
    volatile uint64_t calls, inclusiveNs, exclusiveNs, maxNs;
    volatile uint64_t cpuNs; /* thread CPU time inside (PHX_PROFILE_CPU=1) */
} PhxProfileStat;
#define PHX_PROFILE_MAX_NAMES 4096

/* One thread's ring. Only the owner thread writes; `written` counts events ever written (release
 * store after the event), so a reader takes events [written - capacity, written) and drops what
 * the writer may be overwriting meanwhile (counted in its own result). */
typedef struct PhxProfileBuffer {
    PhxAbiHeader header;
    uint64_t osThread;
    uint32_t role;         /* PhxThreadRole */
    uint32_t capacity;     /* events, a power of two */
    PhxProfileEvent* events;
    volatile uint64_t written;
    volatile uint64_t lost;  /* events the writer could not record (trace off when full: not used; reserved) */
    volatile uint32_t alive; /* 0 once the thread ended (the buffer is kept for the capture) */
    uint32_t reserved;
    char name[48];
    PhxProfileStat* stats; /* PHX_PROFILE_MAX_NAMES entries */
    int64_t cpuClock;      /* the thread's CPU-time clock (clockid_t, negative on Linux; INT64_MIN: none) */
} PhxProfileBuffer;

/* Collection views (copied out; readers are viewers, never recording paths). */
typedef struct PhxProfileEventView {
    uint64_t thread; /* OS thread id */
    PhxProfileEvent event;
} PhxProfileEventView;
typedef struct PhxProfileStatView {
    uint32_t name, reserved;
    uint64_t calls, inclusiveNs, exclusiveNs, maxNs, cpuNs;
} PhxProfileStatView;
typedef struct PhxProfileThreadView {
    uint64_t osThread;
    uint32_t role, alive;
    char name[48];
} PhxProfileThreadView;
typedef struct PhxProfileCaptureView {
    uint32_t running, complete;
    uint64_t events, dropped, startNs, endNs, frames;
    char reason[48];
} PhxProfileCaptureView;

typedef struct PhxProfilerApi {
    PhxAbiHeader header;
    volatile uint32_t* mode;                   /* the process-wide mode (read on every scope) */
    uint32_t(PHX_CALL* intern)(const char* name); /* the same text: the same id; stable for the process */
    PhxResult(PHX_CALL* registerBuffer)(PhxProfileBuffer* buffer); /* a module's thread buffer */
    void(PHX_CALL* unregisterBuffer)(PhxProfileBuffer* buffer);    /* (its memory must stay valid until then) */
    void(PHX_CALL* setMode)(uint32_t mode);
    /* collection (each returns the total available; copies at most `capacity`) */
    uint64_t(PHX_CALL* copyEvents)(uint64_t fromNs, uint64_t toNs, PhxProfileEventView* out, uint64_t capacity);
    uint64_t(PHX_CALL* copyStats)(PhxProfileStatView* out, uint64_t capacity);
    uint64_t(PHX_CALL* copyThreads)(PhxProfileThreadView* out, uint64_t capacity);
    uint32_t(PHX_CALL* nameOf)(uint32_t id, char* buffer, uint32_t capacity); /* length (may exceed capacity); ~0: no such id */
    void(PHX_CALL* startCapture)(uint64_t frames, uint64_t durationNs);
    void(PHX_CALL* stopCapture)(void);
    void(PHX_CALL* captureStatus)(PhxProfileCaptureView* out);
    uint64_t(PHX_CALL* exportTrace)(char* buffer, uint64_t capacity); /* Chrome Trace JSON; length */
    void(PHX_CALL* resetStats)(void);
    /* 1.1: kept apart by the collector as it goes (a viewer need not walk the rings for them).
       Each returns the total available and copies the newest at most `capacity`, oldest first. */
    uint64_t(PHX_CALL* copyFrames)(PhxProfileEventView* out, uint64_t capacity);
    uint64_t(PHX_CALL* copyCounters)(uint64_t fromNs, PhxProfileEventView* out, uint64_t capacity); /* counter samples at or after fromNs */
} PhxProfilerApi;

#endif
