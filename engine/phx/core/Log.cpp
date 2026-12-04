#include "phx/core/Log.hpp"

#include <chrono>
#include <cstdlib>
#include <mutex>

namespace phx::log {
namespace {
std::mutex gMutex;
const auto gStart = std::chrono::steady_clock::now();
Hook gHook = nullptr;
void* gHookUser = nullptr;
} // namespace

void setHook(Hook hook, void* user) {
    std::lock_guard lock(gMutex);
    gHook = hook, gHookUser = user;
}

void write(Level level, std::string_view msg) {
    static constexpr const char* kTag[] = {"DBG", "INF", "WRN", "ERR"};
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - gStart).count();
    std::lock_guard lock(gMutex);
    std::FILE* out = level >= Level::Warn ? stderr : stdout;
    std::fprintf(out, "[%9.3f %s] %.*s\n", t, kTag[int(level)], int(msg.size()), msg.data());
    if (gHook) gHook(gHookUser, level, msg);
}
} // namespace phx::log
