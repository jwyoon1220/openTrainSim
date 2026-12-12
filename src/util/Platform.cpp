#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/lsan_interface.h>
#endif
#include <cstdio>
#include <cstdlib>
#include "util/Platform.hpp"

#include "phx/core/Log.hpp"

#include "phx/host/Host.hpp"

#include <cstdlib>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#else
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

namespace ots {

namespace {
const std::chrono::steady_clock::time_point gProcessStart = std::chrono::steady_clock::now();
}
std::chrono::steady_clock::time_point processStartTime() { return gProcessStart; }


namespace {
std::filesystem::path envPath(const char* name) {
#ifdef _WIN32
    // Wide API: the narrow environment is in the ANSI code page.
    std::wstring wname(name, name + std::char_traits<char>::length(name));
    const DWORD n = GetEnvironmentVariableW(wname.c_str(), nullptr, 0);
    if (n == 0) return {};
    std::wstring v(n, L'\0');
    const DWORD m = GetEnvironmentVariableW(wname.c_str(), v.data(), n);
    v.resize(m);
    return v.empty() ? std::filesystem::path() : std::filesystem::path(v);
#else
    const char* v = std::getenv(name);
    return v && *v ? std::filesystem::path(v) : std::filesystem::path();
#endif
}
} // namespace

// through the OSAL (docs/engine-kernel.md 7): no native API here any more
std::filesystem::path executablePath() {
    char buf[4096];
    uint64_t n = 0;
    if (phx::host::osal().executablePath(buf, sizeof buf, &n) != PHX_OK) return {};
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(buf), std::size_t(n)));
}

std::filesystem::path executableDir() {
    const std::filesystem::path exe = executablePath();
    if (!exe.empty()) return exe.parent_path();
    std::error_code ec;
    return std::filesystem::current_path(ec);
}

std::filesystem::path userHomeDir() {
#ifdef _WIN32
    return envPath("USERPROFILE");
#else
    return envPath("HOME");
#endif
}

std::filesystem::path userCacheDir() {
#ifdef _WIN32
    if (auto p = envPath("LOCALAPPDATA"); !p.empty()) return p / "openTrainSim" / "cache";
#else
    if (auto p = envPath("XDG_CACHE_HOME"); !p.empty()) return p / "openTrainSim";
    if (auto p = envPath("HOME"); !p.empty()) return p / ".cache" / "openTrainSim";
#endif
    std::error_code ec;
    return std::filesystem::temp_directory_path(ec) / "openTrainSim-cache";
}

std::filesystem::path userDataDir() {
#ifdef _WIN32
    if (auto p = envPath("APPDATA"); !p.empty()) return p / "openTrainSim";
#else
    if (auto p = envPath("XDG_DATA_HOME"); !p.empty()) return p / "openTrainSim";
    if (auto p = envPath("HOME"); !p.empty()) return p / ".local" / "share" / "openTrainSim";
#endif
    return userCacheDir() / "data";
}

void initConsole() {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
}

int runProcess(const std::vector<std::string>& args) {
    if (args.empty()) return -1;
    std::vector<PhxStringView> argv;
    for (const std::string& a : args) argv.push_back({a.data(), a.size()});
    const PhxOsalApi& os = phx::host::osal();
    PhxOsalProcess* p = nullptr;
    if (os.processSpawn(argv.data(), uint32_t(argv.size()), &p) != PHX_OK) return -1;
    int32_t code = -1;
    const PhxResult r = os.processWait(p, PHX_WAIT_FOREVER, &code);
    os.processClose(p);
    return r == PHX_OK ? int(code) : -1;
}

void finishProcess(int code) {
#if defined(__SANITIZE_ADDRESS__)
    __lsan_do_leak_check(); // _Exit skips LeakSanitizer's own exit check
#endif
    phx::log::flush(); // (the log writer thread's pending lines: _Exit would drop them)
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(code);
}

} // namespace ots
