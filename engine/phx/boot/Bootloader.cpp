// phxboot: the PHX runtime's user-space bootloader (docs/engine-kernel.md 5). Host-native and
// minimal: it knows only how to load two libraries (it cannot use the OSAL before loading it),
// checks their ABIs, hands the kernel a PhxBootInfo and returns the kernel's exit code. No game,
// rendering or engine services here.
//
//   phxboot [--phx-app <module>] [--phx-osal <lib>] [--phx-kernel <lib>] [--phx-headless] [--phx-workers <n>] [app arguments...]
//
// Options start with --phx- so that everything else passes to the application untouched. The
// OSAL backend and the kernel are looked for next to the executable. A build for one application
// (PHX_BOOT_DEFAULT_APP, e.g. openTrainSim) needs no --phx-app.
#include "phx/abi/Boot.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <ostream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#include <time.h>
#include <limits.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

namespace {

constexpr uint32_t kBootloaderVersion = PHX_VERSION(1, 0);

#if defined(_WIN32)
constexpr uint32_t kHostOs = PHX_OS_WINDOWS;
constexpr const char* kOsal = "phxosal.dll";
constexpr const char* kKernel = "phxkernel.dll";
constexpr const char* kModulePrefix = "";
constexpr const char* kModuleSuffix = ".dll";
#elif defined(__APPLE__)
constexpr uint32_t kHostOs = PHX_OS_DARWIN;
constexpr const char* kOsal = "libphxosal.dylib";
constexpr const char* kKernel = "libphxkernel.dylib";
constexpr const char* kModulePrefix = "lib";
constexpr const char* kModuleSuffix = ".dylib";
#else
constexpr uint32_t kHostOs = PHX_OS_LINUX;
constexpr const char* kOsal = "libphxosal.so";
constexpr const char* kKernel = "libphxkernel.so";
constexpr const char* kModulePrefix = "lib";
constexpr const char* kModuleSuffix = ".so";
#endif
#if defined(__x86_64__) || defined(_M_X64)
constexpr uint32_t kHostArch = PHX_ARCH_X86_64;
#elif defined(__aarch64__) || defined(_M_ARM64)
constexpr uint32_t kHostArch = PHX_ARCH_ARM64;
#else
constexpr uint32_t kHostArch = PHX_ARCH_UNKNOWN;
#endif

// ---- the host loader (the bootloader's only platform code)
struct Library {
    void* handle = nullptr;
    std::string error;
    explicit Library(const std::string& path) {
#if defined(_WIN32)
        handle = LoadLibraryExA(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!handle) error = "LoadLibrary failed, error " + std::to_string(GetLastError());
#else
        handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle) error = dlerror();
#endif
    }
    ~Library() {
#if defined(_WIN32)
        if (handle) FreeLibrary(static_cast<HMODULE>(handle));
#else
        if (handle) dlclose(handle);
#endif
    }
    Library(const Library&) = delete;
    Library& operator=(const Library&) = delete;
    template <class F> F symbol(const char* name) const {
#if defined(_WIN32)
        return reinterpret_cast<F>(GetProcAddress(static_cast<HMODULE>(handle), name));
#else
        return reinterpret_cast<F>(dlsym(handle, name));
#endif
    }
};

std::string executableDirectory() {
    std::string p;
#if defined(_WIN32)
    char b[32768];
    const DWORD n = GetModuleFileNameA(nullptr, b, sizeof b);
    p.assign(b, n);
    const auto slash = p.find_last_of("\\/");
#else
#if defined(__APPLE__)
    char b[PATH_MAX];
    uint32_t n = sizeof b;
    if (_NSGetExecutablePath(b, &n) == 0) p = b;
#else
    char b[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", b, sizeof b - 1);
    if (n > 0) p.assign(b, std::size_t(n));
#endif
    const auto slash = p.find_last_of('/');
#endif
    return slash == std::string::npos ? std::string(".") : p.substr(0, slash);
}

uint64_t hostMonotonicNs() {
#if defined(_WIN32)
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f), QueryPerformanceCounter(&c);
    return uint64_t(c.QuadPart / f.QuadPart) * 1000000000ull + uint64_t(c.QuadPart % f.QuadPart) * 1000000000ull / uint64_t(f.QuadPart);
#else
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000ull + uint64_t(t.tv_nsec);
#endif
}

int fail(int code, const std::string& message) {
    std::fprintf(stderr, "phxboot: %s\n", message.c_str());
    return code;
}

bool hasSeparator(const std::string& s) { return s.find('/') != std::string::npos || s.find('\\') != std::string::npos; }

} // namespace

int main(int argc, char** argv) {
    const uint64_t bootStart = hostMonotonicNs();
    const std::string dir = executableDirectory();
    std::string osalPath = dir + "/" + kOsal, kernelPath = dir + "/" + kKernel, app;
#ifdef PHX_BOOT_DEFAULT_APP
    app = PHX_BOOT_DEFAULT_APP;
#endif
    uint32_t flags = 0, workers = 0;
#ifdef PHX_BOOT_DEFAULT_FLAGS
    flags = PHX_BOOT_DEFAULT_FLAGS;
#endif
    std::vector<std::string> appArgs;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--phx-app") app = value();
        else if (a == "--phx-osal") osalPath = value();
        else if (a == "--phx-kernel") kernelPath = value();
        else if (a == "--phx-headless") flags |= PHX_BOOT_HEADLESS;
        else if (a == "--phx-workers") workers = uint32_t(std::strtoul(value().c_str(), nullptr, 10));
        else appArgs.push_back(a);
    }
    if (app.empty()) return fail(PHX_BOOT_EXIT_USAGE, "no application (--phx-app <module>)");
    // a bare module name: <dir>/lib<name>.so (or <name>.dll)
    std::string appPath = app;
    if (!hasSeparator(app) && app.find('.') == std::string::npos) appPath = dir + "/" + kModulePrefix + app + kModuleSuffix;

    // 1. the OSAL backend
    Library osal(osalPath);
    if (!osal.handle) return fail(PHX_BOOT_EXIT_OSAL, "cannot load the OSAL backend " + osalPath + ": " + osal.error);
    const auto osalQuery = osal.symbol<PhxOsalQueryFn>(PHX_OSAL_QUERY_SYMBOL);
    if (!osalQuery) return fail(PHX_BOOT_EXIT_OSAL, osalPath + " has no " PHX_OSAL_QUERY_SYMBOL);
    const PhxOsalApi* osalApi = nullptr;
    if (osalQuery(PHX_OSAL_ABI_MAJOR, &osalApi) != PHX_OK || !osalApi)
        return fail(PHX_BOOT_EXIT_OSAL, osalPath + " does not offer OSAL ABI " + std::to_string(PHX_OSAL_ABI_MAJOR) + ".x");
    if (!phxAbiAccepts(&osalApi->header, PHX_OSAL_ABI_MAJOR, sizeof(PhxOsalApi)))
        return fail(PHX_BOOT_EXIT_OSAL, osalPath + ": OSAL table " + std::to_string(PHX_VERSION_MAJOR(osalApi->header.abiVersion)) + "." +
                                            std::to_string(PHX_VERSION_MINOR(osalApi->header.abiVersion)) + ", " + std::to_string(osalApi->header.size) +
                                            " bytes: not ABI " + std::to_string(PHX_OSAL_ABI_MAJOR) + " (" + std::to_string(sizeof(PhxOsalApi)) + " bytes)");
    PhxOsalInfo info{};
    info.header.size = sizeof info;
    if (osalApi->getInfo(&info) != PHX_OK || info.os != kHostOs) return fail(PHX_BOOT_EXIT_OSAL, osalPath + " is a backend for another operating system");

    // 2. the kernel
    Library kernel(kernelPath);
    if (!kernel.handle) return fail(PHX_BOOT_EXIT_KERNEL, "cannot load the kernel " + kernelPath + ": " + kernel.error);
    const auto kernelQuery = kernel.symbol<PhxKernelQueryFn>(PHX_KERNEL_QUERY_SYMBOL);
    const auto kernelEntry = kernel.symbol<PhxKernelEntryFn>(PHX_KERNEL_ENTRY_SYMBOL);
    if (!kernelQuery || !kernelEntry) return fail(PHX_BOOT_EXIT_KERNEL, kernelPath + " lacks " PHX_KERNEL_QUERY_SYMBOL " / " PHX_KERNEL_ENTRY_SYMBOL);
    const PhxKernelInfo* k = kernelQuery();
    if (!k || !phxAbiAccepts(&k->header, 1, sizeof(PhxKernelInfo)) || PHX_VERSION_MAJOR(k->bootAbi) != PHX_BOOT_ABI_MAJOR)
        return fail(PHX_BOOT_EXIT_KERNEL, kernelPath + " speaks another boot protocol");
    if (PHX_VERSION_MAJOR(k->osalAbi) != PHX_VERSION_MAJOR(osalApi->header.abiVersion) ||
        PHX_VERSION_MINOR(k->osalAbi) > PHX_VERSION_MINOR(osalApi->header.abiVersion))
        return fail(PHX_BOOT_EXIT_KERNEL, kernelPath + " needs a newer OSAL than " + info.backendName);

    // 3. the boot info, and control to the kernel
    std::vector<const char*> args{appPath.c_str()};
    for (const std::string& a : appArgs) args.push_back(a.c_str());
    args.push_back(nullptr);

    PhxBootInfo boot{};
    boot.header = {PHX_BOOT_ABI_VERSION, sizeof boot};
    boot.osal = osalApi;
    boot.os = kHostOs, boot.arch = kHostArch;
    boot.argc = int32_t(args.size() - 1), boot.argv = args.data();
    boot.flags = flags;
    boot.runtimeDirectory = {dir.data(), dir.size()};
    boot.applicationPath = {appPath.data(), appPath.size()};
    boot.bootStartNs = bootStart; // (the host clock: the same monotonic source the backend uses)
    boot.bootloaderVersion = kBootloaderVersion;
    boot.workers = workers;
    std::cout << "phxboot: Jump to bootloader." << std::endl;
    const int code = kernelEntry(&boot);
    // The kernel has shut the runtime down in order. The process ends here without running the
    // loaded code's static destructors (GPU drivers and other libraries may still have threads in
    // it); the libraries are not unmapped.
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(code);
}
