#pragma once
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <format>
#include <string_view>

namespace phx::log {
enum class Level { Debug, Info, Warn, Error };

// Lines are printed by the logging thread (errors at once, after what is queued).
void write(Level level, std::string_view msg);
// Prints whatever is still queued, on the calling thread.
void flush();
// Called once on the logging thread, as soon as one is set (the thread is made on the first line,
// maybe before anyone could register threads): the runtime registers it as a Logging thread.
// Each module's copy of the log has its own thread and needs its own registrar.
using ThreadRegistrar = void (*)();
void setThreadRegistrar(ThreadRegistrar registrar);
// Every message also goes here (nullptr: none), under the log's lock; e.g. a tool collecting the
// warnings of one operation.
using Hook = void (*)(void* user, Level level, std::string_view msg);
void setHook(Hook hook, void* user);

template <class... A> void debug(std::format_string<A...> f, A&&... a) { write(Level::Debug, std::format(f, std::forward<A>(a)...)); }
template <class... A> void info(std::format_string<A...> f, A&&... a) { write(Level::Info, std::format(f, std::forward<A>(a)...)); }
template <class... A> void warn(std::format_string<A...> f, A&&... a) { write(Level::Warn, std::format(f, std::forward<A>(a)...)); }
template <class... A> void error(std::format_string<A...> f, A&&... a) { write(Level::Error, std::format(f, std::forward<A>(a)...)); }
} // namespace phx::log

#define PHX_FATAL(...)                                                         \
    do {                                                                       \
        ::phx::log::error(__VA_ARGS__);                                        \
        std::abort();                                                          \
    } while (0)
