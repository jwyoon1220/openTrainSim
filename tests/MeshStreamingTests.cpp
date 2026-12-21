// Standalone Vulkan test: no game, route files, asset packs or persistent cache.
#include "render/MeshCache.hpp"
#include "phx/gpu/VulkanContext.hpp"
#include "phx/platform/Window.hpp"
#include "util/IOThread.hpp"
#include <cstdio>

using namespace ots;

int main() {
    phx::Window window(128, 96, "Mesh streaming test");
    phx::VulkanContext ctx(window, true);
    phx::Bindless bindless(ctx);
    phx::ImmediateSubmitter submit(ctx);
    phx::UploadQueue uploads(ctx, 1, 1024 * 1024);
    ThreadPool pool(3);
    ObjectLibrary lib;
    TextureCache textures(ctx, bindless, uploads, pool, {});
    MaterialTable materials(textures);
    GeometrySettings settings;
    settings.diskCache = false;
    settings.keepSeconds = 1000;
    MeshCache cache(ctx, uploads, pool, lib, materials, settings);
    std::vector<ObjectId> ids;
    for (unsigned i = 0; i < 2048; ++i) {
        const auto id = lib.addProcedural(std::to_string(i), [] {
            StaticMesh mesh;
            auto& part = mesh.parts.emplace_back();
            part.vertices = {{{0,0,0},{0,0,1},{}}, {{1,0,0},{0,0,1},{}}, {{0,1,0},{0,0,1},{}}};
            part.indices = {0,1,2};
            mesh.computeBounds();
            return mesh;
        });
        ids.push_back(id);
        cache.request(id, JobPriority::Ahead);
    }
    cache.pin(ids.back());
    cache.request(ids.front(), JobPriority::Near);
    if (cache.pendingCount() != ids.size() || cache.pendingCount(JobPriority::Near) != 2) return 1;
    u64 frame = 1;
    auto tick = [&] {
        uploads.beginFrame(0);
        cache.update(frame++, 1.0 / 60);
        submit.run([&](VkCommandBuffer cmd) { uploads.record(cmd); });
        ioThread().flush();
        pool.waitIdle();
    };
    tick();
    tick();
    if (cache.residentCount() > 512 || cache.pendingCount(JobPriority::Near)) return 2;
    for (int i = 0; cache.pendingCount() && i < 32; ++i) tick();
    if (cache.pendingCount() || cache.residentCount() != ids.size()) return 3;
    const auto bytes = [&] { return cache.vertexHeap().committedBytes() + cache.indexHeap().committedBytes(); };
    std::printf("meshes=%zu backed=%llu\n", cache.residentCount(), (unsigned long long)bytes());
    if (cache.evictIdle(frame + 1) != ids.size() - 1 || cache.knownRadius(ids.front()) <= 0) return 4;
    for (int i = 0; i < 5; ++i) tick();
    cache.request(ids.front(), JobPriority::Near);
    tick();
    tick();
    if (cache.residentCount() != 2 || cache.pendingCount() || !cache.drawable(ids.front(), frame, JobPriority::Near)) return 5;
    std::puts("promotion, retirement and reload passed");
}
