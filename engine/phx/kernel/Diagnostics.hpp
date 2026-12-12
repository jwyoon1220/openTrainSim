#pragma once
// The kernel's diagnostics (docs/engine-kernel.md 6.9, phx/abi/Diagnostics.h): counters and
// gauges, JSON providers, the runtime event ring, the whole-runtime JSON snapshot, and the local
// endpoint phxctl talks to (127.0.0.1, a port written to <temp>/phx-<pid>.port).
#include "phx/abi/Diagnostics.h"
#include "phx/kernel/ThreadManager.hpp"

#include <array>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace phx::kernel {

class Diagnostics {
public:
    explicit Diagnostics(const PhxOsalApi& osal);
    ~Diagnostics();

    PhxCounterId counter(const std::string& name, PhxCounterKind kind, const std::string& owner);
    void add(PhxCounterId id, i64 delta);
    void set(PhxCounterId id, i64 value);
    i64 value(PhxCounterId id) const;
    PhxResult addProvider(const std::string& section, PhxDiagnosticsProvider fn, void* user, const std::string& owner);
    PhxResult removeProvider(const std::string& section);
    void event(PhxLogLevel level, const std::string& source, const std::string& text);
    std::string snapshotJson() const;

    // The phxctl endpoint: a service thread answering one command per connection.
    bool listen(u16 port); // 0: any free port
    [[nodiscard]] u16 port() const { return port_; }
    void stopListening();

private:
    struct Counter {
        std::string name, owner;
        PhxCounterKind kind;
        std::atomic<i64> value{0};
    };
    struct Provider {
        PhxDiagnosticsProvider fn;
        void* user;
        std::string owner;
    };
    struct Event {
        double t;
        PhxLogLevel level;
        std::string source, text;
    };
    void serve(std::stop_token stop);
    std::string handle(const std::string& command);
    std::string profileCommand(const std::string& args);

    const PhxOsalApi& osal_;
    u64 startNs_;
    mutable std::mutex mutex_;
    static constexpr std::size_t kMaxCounters = 4096;
    std::array<std::unique_ptr<Counter>, kMaxCounters> counters_; // fixed: add() reads without the lock
    std::atomic<std::size_t> counterCount_{0};
    std::map<std::string, PhxCounterId> counterIds_;
    std::map<std::string, Provider> providers_;
    std::deque<Event> events_;
    PhxOsalSocket* listener_ = nullptr;
    u16 port_ = 0;
    std::string portFile_;
    ServiceThread server_;
};

} // namespace phx::kernel
