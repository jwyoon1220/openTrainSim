#pragma once
// The Executive's Resource Manager (docs/engine-kernel.md 3): a registry of the runtime's resource
// pools — textures, meshes, materials, sounds, ... — each reporting how many it holds and how many
// bytes (CPU and GPU), for budgets and diagnostics. The pools themselves stay in their subsystems
// (MeshCache, TextureCache, MaterialTable): registration only publishes a probe, called on demand
// (never per frame by the Executive).
#include "phx/core/Types.hpp"

#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace phx::executive {

struct ResourceUsage {
    u64 count = 0, cpuBytes = 0, gpuBytes = 0, pending = 0;
};

class ResourceManager {
public:
    static ResourceManager& get();
    // The probe must stay callable until unregister (call it from the pool's destructor).
    u32 add(std::string name, std::function<ResourceUsage()> probe);
    void remove(u32 id);
    struct Entry {
        std::string name;
        ResourceUsage usage;
    };
    [[nodiscard]] std::vector<Entry> snapshot() const;

private:
    mutable std::mutex mutex_;
    struct Pool {
        u32 id;
        std::string name;
        std::function<ResourceUsage()> probe;
    };
    std::vector<Pool> pools_;
    u32 next_ = 1;
};

} // namespace phx::executive
