#include "phx/executive/ResourceManager.hpp"

#include <algorithm>

namespace phx::executive {

ResourceManager& ResourceManager::get() {
    static ResourceManager m;
    return m;
}

u32 ResourceManager::add(std::string name, std::function<ResourceUsage()> probe) {
    std::lock_guard lock(mutex_);
    pools_.push_back({next_, std::move(name), std::move(probe)});
    return next_++;
}

void ResourceManager::remove(u32 id) {
    std::lock_guard lock(mutex_);
    std::erase_if(pools_, [&](const Pool& p) { return p.id == id; });
}

std::vector<ResourceManager::Entry> ResourceManager::snapshot() const {
    std::lock_guard lock(mutex_);
    std::vector<Entry> out;
    for (const Pool& p : pools_) out.push_back({p.name, p.probe ? p.probe() : ResourceUsage{}});
    return out;
}

} // namespace phx::executive
