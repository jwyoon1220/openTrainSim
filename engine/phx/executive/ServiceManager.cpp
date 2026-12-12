#include "phx/executive/ServiceManager.hpp"

namespace phx::executive {

ServiceManager& ServiceManager::get() {
    static ServiceManager m = [] {
        ObjectManager::get().registerType(PHX_KIND_SERVICE, "Service", "kernel");
        return ServiceManager();
    }();
    return m;
}

PhxResult ServiceManager::add(HModule owner, std::string name, u32 version, const void* table, HService* out) {
    if (name.empty() || !table || !out) return PHX_E_INVALID_ARGUMENT;
    std::lock_guard lock(mutex_);
    bool taken = false;
    table_.forEach([&](PhxHandle, Entry& e) { taken = taken || (e.name == name && e.version == version); });
    if (taken) return PHX_E_BUSY; // the same name and version twice
    out->value = table_.create(Entry{owner, std::move(name), version, table});
    return out->value ? PHX_OK : PHX_E_EXHAUSTED;
}

PhxResult ServiceManager::remove(HService service) {
    std::lock_guard lock(mutex_);
    return table_.destroy(service.value) ? PHX_OK : PHX_E_STALE_HANDLE;
}

std::size_t ServiceManager::removeAll(HModule owner) {
    std::vector<PhxHandle> gone;
    {
        std::lock_guard lock(mutex_);
        table_.forEach([&](PhxHandle h, Entry& e) {
            if (e.owner.value == owner.value) gone.push_back(h);
        });
    }
    for (PhxHandle h : gone) remove(HService{h});
    return gone.size();
}

PhxResult ServiceManager::find(const std::string& name, u32 minVersion, const void** table, HService* out) const {
    std::lock_guard lock(mutex_);
    const Entry* best = nullptr;
    PhxHandle bestHandle = PHX_HANDLE_INVALID;
    table_.forEach([&](PhxHandle h, Entry& e) {
        if (e.name != name || PHX_VERSION_MAJOR(e.version) != PHX_VERSION_MAJOR(minVersion) || PHX_VERSION_MINOR(e.version) < PHX_VERSION_MINOR(minVersion)) return;
        if (!best || e.version > best->version) best = &e, bestHandle = h;
    });
    if (!best) return PHX_E_NOT_FOUND;
    if (table) *table = best->table;
    if (out) out->value = bestHandle;
    return PHX_OK;
}

std::vector<ServiceManager::Info> ServiceManager::list() const {
    std::lock_guard lock(mutex_);
    std::vector<Info> out;
    table_.forEach([&](PhxHandle, Entry& e) { out.push_back({e.name, e.version, e.owner}); });
    return out;
}

} // namespace phx::executive
