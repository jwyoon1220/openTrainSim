/* PHX runtime ABI: the Operating System Abstraction Layer (docs/engine-kernel.md 6.2).
 *
 * One dynamically loaded backend per host (Linux: libphxosal.so, Windows: phxosal.dll, macOS:
 * libphxosal.dylib) exports phxOsalQuery and hands back one PhxOsalApi table. The kernel reaches
 * the host only through it. Native types (pthread_t, HANDLE, HWND, file descriptors) stay
 * inside the backend: objects are pointers to incomplete structs, created and destroyed only by
 * the backend.
 *
 * Threads: Window functions only on the thread that booted the runtime (the main thread: GLFW,
 * Win32 and Cocoa all require it). Everything else may be called from any thread; destroying an
 * object while another thread uses it is the caller's error.
 *
 * A backend may answer PHX_E_UNSUPPORTED for a whole area (v1: Window may). */
#ifndef PHX_ABI_OSAL_H
#define PHX_ABI_OSAL_H

#include "phx/abi/Types.h"

#define PHX_OSAL_ABI_MAJOR 1
#define PHX_OSAL_ABI_MINOR 2
#define PHX_OSAL_ABI_VERSION PHX_VERSION(PHX_OSAL_ABI_MAJOR, PHX_OSAL_ABI_MINOR)

typedef struct PhxOsalThread PhxOsalThread;
typedef struct PhxOsalMutex PhxOsalMutex;
typedef struct PhxOsalCondition PhxOsalCondition;
typedef struct PhxOsalSemaphore PhxOsalSemaphore;
typedef struct PhxOsalEvent PhxOsalEvent;
typedef struct PhxOsalFile PhxOsalFile;
typedef struct PhxOsalDirectory PhxOsalDirectory;
typedef struct PhxOsalLibrary PhxOsalLibrary;
typedef struct PhxOsalProcess PhxOsalProcess;
typedef struct PhxOsalSocket PhxOsalSocket;
typedef struct PhxOsalWindow PhxOsalWindow;

#define PHX_WAIT_FOREVER UINT64_MAX

typedef enum PhxOsKind { PHX_OS_UNKNOWN = 0, PHX_OS_LINUX = 1, PHX_OS_WINDOWS = 2, PHX_OS_DARWIN = 3 } PhxOsKind;
typedef enum PhxArchKind { PHX_ARCH_UNKNOWN = 0, PHX_ARCH_X86_64 = 1, PHX_ARCH_ARM64 = 2 } PhxArchKind;

typedef struct PhxOsalInfo {
    PhxAbiHeader header;
    uint32_t os;            /* PhxOsKind */
    uint32_t arch;          /* PhxArchKind */
    uint32_t logicalCpus;
    uint32_t pageSize;
    uint32_t allocationGranularity; /* virtual memory reservations are multiples of this */
    uint32_t reserved;
    char osName[64];        /* e.g. "Linux 7.3.6", NUL-terminated */
    char backendName[32];   /* e.g. "phxosal-linux" */
} PhxOsalInfo;

typedef void(PHX_CALL* PhxThreadMain)(void* user);

typedef enum PhxFileMode {
    PHX_FILE_READ = 1,
    PHX_FILE_WRITE = 2,        /* create or truncate */
    PHX_FILE_APPEND = 4,       /* create, write at the end */
    PHX_FILE_READ_WRITE = 8    /* existing file, read and write */
} PhxFileMode;
typedef enum PhxSeekFrom { PHX_SEEK_SET = 0, PHX_SEEK_CURRENT = 1, PHX_SEEK_END = 2 } PhxSeekFrom;

typedef struct PhxDirectoryEntry {
    char name[512];  /* UTF-8, NUL-terminated (longer names: PHX_E_BUFFER_TOO_SMALL for that entry) */
    uint32_t isDirectory;
    uint32_t reserved;
    uint64_t size;
} PhxDirectoryEntry;

typedef enum PhxSocketType { PHX_SOCKET_TCP = 1, PHX_SOCKET_UDP = 2 } PhxSocketType;
typedef struct PhxSocketAddress {
    uint8_t ipv4[4]; /* v1: IPv4 only */
    uint16_t port;
    uint16_t reserved;
} PhxSocketAddress;

typedef enum PhxMemoryProtection { PHX_PROTECT_NONE = 0, PHX_PROTECT_READ = 1, PHX_PROTECT_READ_WRITE = 3, PHX_PROTECT_READ_EXECUTE = 5 } PhxMemoryProtection;

typedef struct PhxWindowDesc {
    uint32_t width, height;
    PhxStringView title;
} PhxWindowDesc;

typedef struct PhxOsalApi {
    PhxAbiHeader header;

    /* ---- Info */
    PhxResult(PHX_CALL* getInfo)(PhxOsalInfo* out); /* out->header.size: the caller's size */

    /* ---- Clock */
    uint64_t(PHX_CALL* monotonicNs)(void);
    uint64_t(PHX_CALL* wallClockNs)(void); /* since 1970-01-01 UTC */
    void(PHX_CALL* sleepNs)(uint64_t ns);

    /* ---- Thread */
    PhxResult(PHX_CALL* threadCreate)(PhxThreadMain main, void* user, PhxStringView name, PhxOsalThread** out);
    PhxResult(PHX_CALL* threadJoin)(PhxOsalThread* thread); /* also frees it */
    PhxResult(PHX_CALL* threadDetach)(PhxOsalThread* thread); /* frees it; the thread runs on */
    PhxResult(PHX_CALL* threadSetName)(PhxStringView name);  /* the calling thread */
    PhxResult(PHX_CALL* threadSetAffinity)(uint64_t cpuMask); /* the calling thread; 0 = all */
    uint64_t(PHX_CALL* threadCurrentId)(void);
    void(PHX_CALL* threadYield)(void);

    /* ---- Mutex (not recursive) */
    PhxResult(PHX_CALL* mutexCreate)(PhxOsalMutex** out);
    void(PHX_CALL* mutexDestroy)(PhxOsalMutex* m);
    void(PHX_CALL* mutexLock)(PhxOsalMutex* m);
    uint32_t(PHX_CALL* mutexTryLock)(PhxOsalMutex* m);
    void(PHX_CALL* mutexUnlock)(PhxOsalMutex* m);

    /* ---- Condition (with a Mutex; spurious wake-ups possible) */
    PhxResult(PHX_CALL* conditionCreate)(PhxOsalCondition** out);
    void(PHX_CALL* conditionDestroy)(PhxOsalCondition* c);
    PhxResult(PHX_CALL* conditionWait)(PhxOsalCondition* c, PhxOsalMutex* m, uint64_t timeoutNs); /* PHX_E_TIMEOUT */
    void(PHX_CALL* conditionSignal)(PhxOsalCondition* c);
    void(PHX_CALL* conditionBroadcast)(PhxOsalCondition* c);

    /* ---- Semaphore (counting) */
    PhxResult(PHX_CALL* semaphoreCreate)(uint32_t initial, PhxOsalSemaphore** out);
    void(PHX_CALL* semaphoreDestroy)(PhxOsalSemaphore* s);
    PhxResult(PHX_CALL* semaphoreWait)(PhxOsalSemaphore* s, uint64_t timeoutNs);
    void(PHX_CALL* semaphorePost)(PhxOsalSemaphore* s, uint32_t count);

    /* ---- Event (manual-reset when manualReset, else auto-reset: one waiter per set) */
    PhxResult(PHX_CALL* eventCreate)(uint32_t manualReset, uint32_t initiallySet, PhxOsalEvent** out);
    void(PHX_CALL* eventDestroy)(PhxOsalEvent* e);
    void(PHX_CALL* eventSet)(PhxOsalEvent* e);
    void(PHX_CALL* eventReset)(PhxOsalEvent* e);
    PhxResult(PHX_CALL* eventWait)(PhxOsalEvent* e, uint64_t timeoutNs);

    /* ---- File (paths UTF-8; read/write may transfer less than asked: *done says how much) */
    PhxResult(PHX_CALL* fileOpen)(PhxStringView path, uint32_t mode, PhxOsalFile** out);
    PhxResult(PHX_CALL* fileRead)(PhxOsalFile* f, void* buffer, uint64_t size, uint64_t* done);
    PhxResult(PHX_CALL* fileWrite)(PhxOsalFile* f, const void* data, uint64_t size, uint64_t* done);
    PhxResult(PHX_CALL* fileSeek)(PhxOsalFile* f, int64_t offset, uint32_t from, uint64_t* position);
    PhxResult(PHX_CALL* fileSize)(PhxOsalFile* f, uint64_t* size);
    PhxResult(PHX_CALL* fileFlush)(PhxOsalFile* f);
    void(PHX_CALL* fileClose)(PhxOsalFile* f);
    PhxResult(PHX_CALL* fileRemove)(PhxStringView path);
    PhxResult(PHX_CALL* fileRename)(PhxStringView from, PhxStringView to);

    /* ---- Directory */
    PhxResult(PHX_CALL* directoryOpen)(PhxStringView path, PhxOsalDirectory** out);
    PhxResult(PHX_CALL* directoryNext)(PhxOsalDirectory* d, PhxDirectoryEntry* entry); /* PHX_E_NOT_FOUND at the end; skips . and .. */
    void(PHX_CALL* directoryClose)(PhxOsalDirectory* d);
    PhxResult(PHX_CALL* directoryCreate)(PhxStringView path); /* one level; PHX_OK if it exists */
    PhxResult(PHX_CALL* directoryRemove)(PhxStringView path); /* empty directory */
    PhxResult(PHX_CALL* pathStatus)(PhxStringView path, uint32_t* isDirectory, uint64_t* size); /* PHX_E_NOT_FOUND */
    PhxResult(PHX_CALL* executablePath)(char* buffer, uint64_t capacity, uint64_t* length);
    PhxResult(PHX_CALL* tempDirectory)(char* buffer, uint64_t capacity, uint64_t* length);

    /* ---- Library (dynamic code) */
    PhxResult(PHX_CALL* libraryOpen)(PhxStringView path, PhxOsalLibrary** out);
    PhxResult(PHX_CALL* librarySymbol)(PhxOsalLibrary* l, PhxStringView name, void** out);
    void(PHX_CALL* libraryClose)(PhxOsalLibrary* l);
    PhxResult(PHX_CALL* lastError)(char* buffer, uint64_t capacity, uint64_t* length); /* this thread's last backend error text */
    const char*(PHX_CALL* librarySuffix)(void); /* ".so", ".dll", ".dylib" */

    /* ---- Process */
    PhxResult(PHX_CALL* processSpawn)(const PhxStringView* argv, uint32_t argc, PhxOsalProcess** out); /* argv[0]: program (PATH lookup) */
    PhxResult(PHX_CALL* processWait)(PhxOsalProcess* p, uint64_t timeoutNs, int32_t* exitCode); /* PHX_E_TIMEOUT */
    PhxResult(PHX_CALL* processTerminate)(PhxOsalProcess* p);
    void(PHX_CALL* processClose)(PhxOsalProcess* p); /* does not wait; the child is reaped if it already exited */
    uint64_t(PHX_CALL* processCurrentId)(void);

    /* ---- Socket (IPv4; blocking unless set non-blocking: then PHX_E_WOULD_BLOCK) */
    PhxResult(PHX_CALL* socketCreate)(uint32_t type, PhxOsalSocket** out);
    void(PHX_CALL* socketClose)(PhxOsalSocket* s);
    PhxResult(PHX_CALL* socketSetNonBlocking)(PhxOsalSocket* s, uint32_t nonBlocking);
    PhxResult(PHX_CALL* socketBind)(PhxOsalSocket* s, const PhxSocketAddress* address);
    PhxResult(PHX_CALL* socketLocalAddress)(PhxOsalSocket* s, PhxSocketAddress* out);
    PhxResult(PHX_CALL* socketListen)(PhxOsalSocket* s, uint32_t backlog);
    PhxResult(PHX_CALL* socketAccept)(PhxOsalSocket* s, PhxOsalSocket** out, PhxSocketAddress* peer);
    PhxResult(PHX_CALL* socketConnect)(PhxOsalSocket* s, const PhxSocketAddress* address);
    PhxResult(PHX_CALL* socketSend)(PhxOsalSocket* s, const void* data, uint64_t size, uint64_t* sent);
    PhxResult(PHX_CALL* socketReceive)(PhxOsalSocket* s, void* buffer, uint64_t capacity, uint64_t* received); /* 0 bytes + PHX_E_CLOSED at the end */
    PhxResult(PHX_CALL* socketSendTo)(PhxOsalSocket* s, const void* data, uint64_t size, const PhxSocketAddress* to);
    PhxResult(PHX_CALL* socketReceiveFrom)(PhxOsalSocket* s, void* buffer, uint64_t capacity, uint64_t* received, PhxSocketAddress* from);

    /* ---- VirtualMemory (sizes and addresses: multiples of the allocation granularity / page size) */
    PhxResult(PHX_CALL* memoryReserve)(uint64_t size, void** out);
    PhxResult(PHX_CALL* memoryCommit)(void* address, uint64_t size);   /* read-write, zeroed */
    PhxResult(PHX_CALL* memoryDecommit)(void* address, uint64_t size);
    PhxResult(PHX_CALL* memoryRelease)(void* address, uint64_t size);  /* the whole reservation */
    PhxResult(PHX_CALL* memoryProtect)(void* address, uint64_t size, uint32_t protection);

    /* ---- Window (main thread only) */
    PhxResult(PHX_CALL* windowCreate)(const PhxWindowDesc* desc, PhxOsalWindow** out);
    void(PHX_CALL* windowDestroy)(PhxOsalWindow* w);
    PhxResult(PHX_CALL* windowPumpEvents)(void); /* all windows */
    uint32_t(PHX_CALL* windowShouldClose)(PhxOsalWindow* w);
    PhxResult(PHX_CALL* windowFramebufferSize)(PhxOsalWindow* w, uint32_t* width, uint32_t* height);
    /* the backend's native window for graphics (GLFWwindow* on the GLFW-based backends) */
    PhxResult(PHX_CALL* windowNative)(PhxOsalWindow* w, void** out);

    /* ---- 1.1: VirtualMemory for allocators */
    /* a reservation starting at a multiple of `alignment` (a power of two, at least the granularity) */
    PhxResult(PHX_CALL* memoryReserveAligned)(uint64_t size, uint64_t alignment, void** out);
    /* the physical memory of committed pages goes back to the system, the pages stay usable
       (Linux: zero on the next touch; Windows: any content) */
    PhxResult(PHX_CALL* memoryPurge)(void* address, uint64_t size);
    /* 1.2: cryptographically secure random bytes (getrandom / BCryptGenRandom); never a weak fallback */
    PhxResult(PHX_CALL* randomBytes)(void* out, uint64_t size);
} PhxOsalApi;

/* Exported by every backend. `requestedMajor`: the major the caller speaks. */
typedef PhxResult(PHX_CALL* PhxOsalQueryFn)(uint32_t requestedMajor, const PhxOsalApi** out);
#define PHX_OSAL_QUERY_SYMBOL "phxOsalQuery"

#endif
