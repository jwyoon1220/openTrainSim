#pragma once
// The Executive's Service Manager (docs/engine-kernel.md 6.5, PhxServiceApi in phx/abi/Module.h):
// modules publish versioned function tables under a name; others look them up once and call them
// directly. A lookup takes the newest registration whose major matches and whose minor is high
// enough. The table stays the publisher's; it must unregister before it stops.
#include "phx/abi/Module.h"
#include "phx/executive/ObjectManager.hpp"

#include <mutex>
#include <string>
#include <vector>

namespace phx::executive {

class ServiceManager {
public:
    static ServiceManager& get();

    PhxResult add(HModule owner, std::string name, u32 version, const void* table, HService* out);
    PhxResult remove(HService service);
    // Every service of `owner` (the Module Manager calls this when a module stops).
    std::size_t removeAll(HModule owner);
    PhxResult find(const std::string& name, u32 minVersion, const void** table, HService* out) const;
    struct Info {
        std::string name;
        u32 version;
        HModule owner;
    };
    [[nodiscard]] std::vector<Info> list() const;

private:
    struct Entry {
        HModule owner;
        std::string name;
        u32 version;
        const void* table;
    };
    mutable std::mutex mutex_;
    mutable HandleTable<Entry> table_{PHX_KIND_SERVICE, &ObjectManager::get().counters(PHX_KIND_SERVICE)};
};

} // namespace phx::executive
