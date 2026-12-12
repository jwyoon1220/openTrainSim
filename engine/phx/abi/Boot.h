/* PHX runtime ABI: the user-space boot protocol between the bootloader (phxboot) and the
 * kernel (docs/engine-kernel.md 5).
 *
 * The bootloader loads the OSAL backend and the kernel library, checks both ABIs, builds a
 * PhxBootInfo and calls phxKernelEntry on the main thread. The kernel returns the process exit
 * code. Boot info and everything it points to stay valid until phxKernelEntry returns. */
#ifndef PHX_ABI_BOOT_H
#define PHX_ABI_BOOT_H

#include "phx/abi/Osal.h"

#define PHX_BOOT_ABI_MAJOR 1
#define PHX_BOOT_ABI_MINOR 1 /* 1.1: workers */
#define PHX_BOOT_ABI_VERSION PHX_VERSION(PHX_BOOT_ABI_MAJOR, PHX_BOOT_ABI_MINOR)

/* Exit codes of a failed boot (the application's own codes stay below 100). */
enum {
    PHX_BOOT_EXIT_USAGE = 119,
    PHX_BOOT_EXIT_OSAL = 120,        /* backend missing, no phxOsalQuery, or ABI rejected */
    PHX_BOOT_EXIT_KERNEL = 121,      /* kernel missing, entry points missing, or ABI rejected */
    PHX_BOOT_EXIT_BOOT_INFO = 122,   /* the kernel rejected the boot info */
    PHX_BOOT_EXIT_APPLICATION = 123, /* the application module failed to load or start */
    PHX_BOOT_EXIT_KERNEL_FAULT = 124 /* the kernel failed after boot (initialisation, shutdown) */
};

enum { PHX_BOOT_HEADLESS = 1 }; /* PhxBootInfo.flags: no window, graphics or audio services */

typedef struct PhxBootInfo {
    PhxAbiHeader header;
    const PhxOsalApi* osal;
    uint32_t os;   /* PhxOsKind (as the bootloader was built for) */
    uint32_t arch; /* PhxArchKind */
    int32_t argc;  /* the application's arguments (argv[0]: the application name) */
    uint32_t flags;
    const char* const* argv;
    PhxStringView runtimeDirectory; /* where phxboot, the OSAL backend and the kernel are */
    PhxStringView applicationPath;  /* the application module to run */
    uint64_t bootStartNs;           /* OSAL monotonic clock at bootloader entry */
    uint32_t bootloaderVersion;
    uint32_t reserved;
    /* 1.1 (read only when header.size covers it) */
    uint32_t workers; /* scheduler worker threads asked for (--phx-workers); 0: the kernel decides */
    uint32_t reserved2;
} PhxBootInfo;

typedef struct PhxKernelInfo {
    PhxAbiHeader header;
    uint32_t bootAbi;      /* PHX_BOOT_ABI_VERSION the kernel speaks */
    uint32_t osalAbi;      /* PHX_OSAL_ABI_VERSION it needs (same major, minor at least) */
    uint32_t kernelAbi;    /* PHX_KERNEL_ABI_VERSION it offers to modules */
    uint32_t reserved;
    char name[32];
} PhxKernelInfo;

typedef const PhxKernelInfo*(PHX_CALL* PhxKernelQueryFn)(void);
typedef int32_t(PHX_CALL* PhxKernelEntryFn)(const PhxBootInfo* boot);
#define PHX_KERNEL_QUERY_SYMBOL "phxKernelQuery"
#define PHX_KERNEL_ENTRY_SYMBOL "phxKernelEntry"

#endif
