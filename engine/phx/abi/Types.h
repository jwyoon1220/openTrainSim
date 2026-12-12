/* PHX runtime ABI: the basic types every binary boundary uses (docs/engine-kernel.md 6.1).
 *
 * Rules (the contract; the headers are the source of truth for layouts, the document for
 * behaviour):
 *  - C ABI, fixed-width integers, PHX_CALL calling convention; booleans are uint32_t.
 *  - Every table / info structure starts with PhxAbiHeader {abiVersion, size}; abiVersion is
 *    (major << 16) | minor. A different major is rejected; a size below the major's required
 *    prefix is rejected; fields added in later minors are read only after checking size.
 *  - Fields are only ever appended. The side that allocates frees.
 *  - Strings in: UTF-8 PhxStringView, valid for the call. Strings out: caller buffer + length.
 *  - Every call returns PhxResult; values come back through out parameters. No exception
 *    crosses a boundary. */
#ifndef PHX_ABI_TYPES_H
#define PHX_ABI_TYPES_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#define PHX_CALL __cdecl
#define PHX_EXPORT __declspec(dllexport)
#else
#define PHX_CALL
#define PHX_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
#define PHX_EXTERN_C extern "C"
#else
#define PHX_EXTERN_C
#endif

#define PHX_VERSION(major, minor) ((uint32_t)(((uint32_t)(major) << 16) | (uint32_t)(minor)))
#define PHX_VERSION_MAJOR(v) ((uint32_t)(v) >> 16)
#define PHX_VERSION_MINOR(v) ((uint32_t)(v)&0xFFFFu)

typedef int32_t PhxResult;
enum {
    PHX_OK = 0,
    PHX_E_INVALID_ARGUMENT = -1,
    PHX_E_STALE_HANDLE = -2,     /* a handle whose object is gone (generation mismatch) */
    PHX_E_OUT_OF_MEMORY = -3,
    PHX_E_EXHAUSTED = -4,        /* a table / pool / generation space is used up */
    PHX_E_VERSION_MISMATCH = -5,
    PHX_E_FULL = -6,             /* a bounded queue is full (backpressure) */
    PHX_E_CANCELLED = -7,
    PHX_E_TIMEOUT = -8,
    PHX_E_UNSUPPORTED = -9,
    PHX_E_NOT_FOUND = -10,
    PHX_E_CLOSED = -11,          /* the other end / the object was closed */
    PHX_E_BUSY = -12,            /* refused for now (outstanding work, wrong state) */
    PHX_E_IO = -13,
    PHX_E_ACCESS = -14,
    PHX_E_BUFFER_TOO_SMALL = -15,
    PHX_E_WOULD_BLOCK = -16,
    PHX_E_INTERNAL = -100
};

typedef struct PhxAbiHeader {
    uint32_t abiVersion;
    uint32_t size; /* bytes of the whole structure as the producer knows it */
} PhxAbiHeader;

typedef struct PhxStringView {
    const char* data; /* UTF-8, not necessarily NUL-terminated */
    uint64_t length;  /* bytes */
} PhxStringView;

/* Whether `header` describes a structure of major version `major` whose size covers at least
 * `requiredPrefix` bytes. */
static inline int phxAbiAccepts(const PhxAbiHeader* header, uint32_t major, uint32_t requiredPrefix) {
    return header != NULL && PHX_VERSION_MAJOR(header->abiVersion) == major && header->size >= requiredPrefix;
}
/* Whether a structure (already accepted) carries the field ending at byte `fieldEnd`. */
#define PHX_ABI_HAS(ptr, type, field) ((ptr)->header.size >= offsetof(type, field) + sizeof(((type*)0)->field))

static inline PhxStringView phxStr(const char* zeroTerminated) {
    PhxStringView s;
    uint64_t n = 0;
    if (zeroTerminated)
        while (zeroTerminated[n]) ++n;
    s.data = zeroTerminated;
    s.length = n;
    return s;
}

#endif
