// The Executive's building blocks without a kernel: handle tables (stale handles refused and
// counted, slot reuse with a new generation, generation exhaustion retires the slot), the Object
// Manager's reference counts, owners and destructors, and the Service Manager's version matching.
#include "phx/executive/HandleTable.hpp"
#include "phx/executive/ObjectManager.hpp"
#include "phx/executive/ServiceManager.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace phx;
using namespace phx::executive;

namespace {
int failures = 0;
#define CHECK(...)                                                                                     \
    do {                                                                                               \
        if (!(__VA_ARGS__)) ++failures, std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
    } while (0)

void handleTable() {
    ObjectCounters c;
    HandleTable<std::string> t(PHX_KIND_TEXTURE, &c);
    const PhxHandle a = t.create("a");
    CHECK(phxHandleIsWellFormed(a) && phxHandleKind(a) == PHX_KIND_TEXTURE && phxHandleIndex(a) == 1);
    CHECK(t.get(a) && *t.get(a) == "a");
    CHECK(t.destroy(a));
    CHECK(!t.get(a) && !t.destroy(a));            // stale: refused...
    CHECK(c.staleAccesses == 2);                  // ...and counted
    const PhxHandle b = t.create("b");            // reuses slot 1 with a new generation
    CHECK(phxHandleIndex(b) == phxHandleIndex(a) && phxHandleGeneration(b) == phxHandleGeneration(a) + 1);
    CHECK(!t.get(a) && t.get(b) && *t.get(b) == "b"); // the old handle never reaches the new object
    CHECK(!t.get(phxHandleMake(phxHandleIndex(b), phxHandleGeneration(b), PHX_KIND_MESH))); // wrong kind
    CHECK(!t.get(PHX_HANDLE_INVALID) && !t.get(phxHandleMake(999, 1, PHX_KIND_TEXTURE)));
    CHECK(c.created == 2 && c.destroyed == 1 && c.live() == 1 && t.live() == 1);
    // a slot whose generation is used up is retired, not reused
    t.setGenerationForTest(1, PHX_HANDLE_GENERATION_MAX);
    t.destroy(b); // (b's generation no longer matches after the test hook: stale)
    const PhxHandle last = phxHandleMake(1, PHX_HANDLE_GENERATION_MAX, PHX_KIND_TEXTURE);
    CHECK(t.destroy(last));
    CHECK(t.retired() == 1 && c.retiredSlots == 1);
    const PhxHandle n = t.create("n");
    CHECK(phxHandleIndex(n) == 2); // slot 1 is gone for good
    int seen = 0;
    t.forEach([&](PhxHandle, std::string& s) { seen += s == "n"; });
    CHECK(seen == 1);
}

std::vector<std::string> destroyed;
void PHX_CALL record(void* user, PhxHandle) { destroyed.push_back(static_cast<const char*>(user)); }

void objects() {
    ObjectManager& om = ObjectManager::get();
    CHECK(om.registerType(PhxObjectKind(PHX_KIND_FIRST_APP + 1), "World", "test") == PHX_OK);
    CHECK(om.registerType(PhxObjectKind(PHX_KIND_FIRST_APP + 1), "World", "test") == PHX_OK);    // same owner: fine
    CHECK(om.registerType(PhxObjectKind(PHX_KIND_FIRST_APP + 1), "World", "other") == PHX_E_BUSY); // another owner
    const PhxObjectKind kWorld = PhxObjectKind(PHX_KIND_FIRST_APP + 1), kScene = PhxObjectKind(PHX_KIND_FIRST_APP + 2);
    PhxHandle world = 0, scene = 0;
    CHECK(om.create(kWorld, 0, record, (void*)"world", &world) == PHX_OK);
    CHECK(om.create(kScene, world, record, (void*)"scene", &scene) == PHX_OK); // owned by the world
    CHECK(om.release(world) == PHX_OK); // the caller lets go of the world...
    CHECK(om.alive(world) && destroyed.empty()); // ...but the scene keeps it alive
    CHECK(om.reference(scene) == PHX_OK && om.release(scene) == PHX_OK && om.alive(scene));
    CHECK(om.release(scene) == PHX_OK);
    CHECK(destroyed == std::vector<std::string>{"scene", "world"}); // dependents first
    CHECK(!om.alive(scene) && !om.alive(world));
    CHECK(om.release(scene) == PHX_E_STALE_HANDLE && om.reference(world) == PHX_E_STALE_HANDLE);
    void* u = nullptr;
    CHECK(om.userData(scene, &u) == PHX_E_STALE_HANDLE);
    CHECK(om.create(kScene, world, record, nullptr, &scene) == PHX_E_STALE_HANDLE); // a dead owner
    bool listed = false;
    for (const auto& t : om.types()) listed = listed || (t.name == "World" && t.owner == "test" && t.created == 1 && t.live == 0);
    CHECK(listed && om.leaks().empty());
}

void services() {
    ServiceManager& sm = ServiceManager::get();
    int t10 = 0, t13 = 0, t20 = 0;
    HService a{}, b{}, c{};
    const HModule owner{phxHandleMake(1, 1, PHX_KIND_MODULE)};
    CHECK(sm.add(owner, "svc", PHX_VERSION(1, 0), &t10, &a) == PHX_OK);
    CHECK(sm.add(owner, "svc", PHX_VERSION(1, 3), &t13, &b) == PHX_OK);
    CHECK(sm.add(owner, "svc", PHX_VERSION(2, 0), &t20, &c) == PHX_OK);
    CHECK(sm.add(owner, "svc", PHX_VERSION(2, 0), &t20, &c) == PHX_E_BUSY);
    const void* got = nullptr;
    CHECK(sm.find("svc", PHX_VERSION(1, 1), &got, nullptr) == PHX_OK && got == &t13); // newest 1.x at least 1.1
    CHECK(sm.find("svc", PHX_VERSION(2, 0), &got, nullptr) == PHX_OK && got == &t20);
    CHECK(sm.find("svc", PHX_VERSION(1, 4), &got, nullptr) == PHX_E_NOT_FOUND);
    CHECK(sm.find("svc", PHX_VERSION(3, 0), &got, nullptr) == PHX_E_NOT_FOUND);
    CHECK(sm.remove(b) == PHX_OK && sm.remove(b) == PHX_E_STALE_HANDLE);
    CHECK(sm.find("svc", PHX_VERSION(1, 0), &got, nullptr) == PHX_OK && got == &t10);
    CHECK(sm.removeAll(owner) == 2 && sm.list().empty());
}

} // namespace

int main() {
    for (auto [name, fn] : {std::pair{"handleTable", handleTable}, {"objects", objects}, {"services", services}}) {
        const int before = failures;
        fn();
        std::printf("%s %s\n", failures == before ? "ok  " : "FAIL", name);
    }
    std::printf("executive: %d failed\n", failures);
    return failures ? 1 : 0;
}
