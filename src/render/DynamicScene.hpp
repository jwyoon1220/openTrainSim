#pragma once
// What moves, drawn by the CPU (docs/architecture.md "렌더러 구조"): trains (the player's, AI
// and other players'), animated route objects (their functions run here), the cab, the control
// centre, the world's signal heads. Each frame they are gathered as items (one per visible
// placement), grouped by object in first-appearance order (a counting sort: stable, no
// hashing), and laid out as flat arrays the GPU draws by multi-draw indirect:
//
//   instances      one transform per placement shared by the view and shadow cascades
//   drawInstances  gl_InstanceIndex → (instance, material), as the GPU scene's draws read them
//   commands       VkDrawIndexedIndirectCommand, grouped into lists (one call per pipeline):
//                  [opaque one-sided][opaque two-sided][translucent, back to front][shadow 0..3]
#include "world/WorldScene.hpp"
#include "phx/memory/Pool.hpp"
#include "render/FrameView.hpp"
#include "render/MeshCache.hpp"
#include "render/TextureCache.hpp"

#include "phx/render/ShadowCascades.hpp"

#include <array>
#include <functional>
#include <span>
#include <unordered_map>
#include <vector>

namespace ots {

class Cab;
class Simulation;
class ScriptContext;
class SceneStreamer;
class TrainSim;
struct AnimatedDef;
namespace ctc {
class ControlCenter;
}
namespace world {
class WorldScene;
}

// A moving object the ray queries see (trains: their shade in the GI, on the platform, under
// the cars): its object and camera-relative transform (GPUInstance rows).
struct RayItem {
    ObjectId object;
    glm::vec4 row0, row1, row2;
};

struct DynamicDraws {
    static constexpr u32 kCascades = 4;
    enum List : u32 { Opaque, OpaqueTwoSided, Translucent, Shadow0, ListCount = Shadow0 + kCascades };
    struct Range {
        u32 first = 0, count = 0; // into commands
    };
    u32 instanceCount = 0; // view and shadow occurrences for frame statistics
    std::vector<GPUInstance> instances;
    std::vector<GPUDrawInstance> drawInstances;
    std::vector<VkDrawIndexedIndirectCommand> commands;
    std::array<Range, ListCount> lists{};
};

class DynamicScene {
public:
    DynamicScene(ObjectLibrary& lib, MeshCache& meshes, MaterialTable& materials) : lib_(lib), meshes_(meshes), materials_(materials) {}

    void setCab(const Cab* cab);
    void setControlCenter(const ctc::ControlCenter* centre) { ctc_ = centre; }
    // `doors`: a platform's screen door opening (0 shut … 1 open), for route objects bound to it.
    // `route`: the route set from a signal (its number among the signal's routes, 1 …; 0 none).
    // `board`: a platform's train information board rows (destination name, kind, where, state).
    using BoardRows = BoardContent;
    void setWorld(world::WorldScene* world, std::function<int(u32)> aspect, std::function<double(u32)> doors = {}, std::function<int(u32)> route = {},
                  std::function<BoardRows(u32)> board = {}, std::function<double(u32)> switchThrow = {}) {
        world_ = world, worldAspect_ = std::move(aspect), worldDoors_ = std::move(doors), worldRoute_ = std::move(route), worldBoard_ = std::move(board);
        worldSwitch_ = std::move(switchThrow);
    }
    void setTrainCars(std::size_t cars) { carAnim_.assign(cars, {}); }

    struct Inputs {
        const FrameView& view;
        std::span<const ShadowCascade> cascades; // this frame's (empty: no shadows)
        const SceneStreamer& streamer;           // the route's animated placements
        double dt = 0.0;                         // real seconds since the last frame
        bool backfaceCulling = true;
        bool cabSunlight = true; // the hidden driver car body still casts (light through the windows)
        double detailDistance = 3000.0; // animated objects and signal heads: only this near (m)
        double pixelsPerMetre = 500.0;  // on screen at 1 m (the view's projection)
        double minPixels = 0.0;         // trains' cars smaller on screen than this radius: not drawn
    };
    // This frame's dynamic objects, as items (runs the animation functions).
    void gather(const Simulation& sim, const Inputs& in);
    // … laid out as draws (after gather()).
    const DynamicDraws& layOut();
    [[nodiscard]] const DynamicDraws& draws() const { return draws_; }
    // This frame's moving objects for the ray tracing scene (trains near the camera, the car the
    // eye is in left out).
    [[nodiscard]] std::span<const RayItem> rayItems() const { return rayItems_; }

    struct Stats {
        u32 placementsVisible = 0, animatedEvaluated = 0;
    };
    [[nodiscard]] const Stats& stats() const { return stats_; }
    // Debug: logs the objects the ray through screen point (u, v ∈ [-1, 1]) hits, next build.
    void pick(f32 u, f32 v) { pick_ = true, pickU_ = u, pickV_ = v; }

private:
    static constexpr u8 kView = 1, kCaster = 2, kBroadOnly = 0x80;
    // How an object is emitted: into which lists, sheltered from the weather (the cab), its
    // own motion since the last frame (previous − current world position).
    struct Emit {
        u8 mask = kView | kCaster;
        bool sheltered = false;
        glm::dvec3 motion{0.0};
        f32 brightness = 1.0f;
        bool traced = false; // also into the ray tracing scene (rayItems)
        bool frozen = false; // far away: the animation keeps its last state (functions not run)
    };
    struct PartState {
        int state = 0;
        double timer = 0.0;
        std::array<double, 10> last{}; // per-function last results ("value")
        std::array<double, 3> angle{}, angVel{};
        bool init = false;
        glm::mat3 rot{1.0f};
        glm::vec3 offset{0.0f};
        glm::vec2 shift{0.0f};
    };
    struct AnimState {
        std::vector<PartState> parts;
        u64 lastFrame = 0;
    };
    struct TrainState { // a train's cars: animation, last positions (motion vectors)
        std::vector<AnimState> cars;
        std::vector<glm::dvec3> prev;
    };
    struct Item {
        ObjectId object;
        const GPUMesh* mesh;
        GPUInstance instance;
        f32 distance;
        u32 group = 0; // its object's first appearance (draw order)
        u8 flags = 0;  // kView and one bit per shadow cascade starting at kCaster
    };
    struct Cmd {
        const GPUDraw* draw;
        u32 firstInstance, count;
        f32 distance;
        AlphaMode mode;
        long key = 0; // back-to-front sort key (mm)
    };

    // gathering
    void gatherRoute(const Simulation& sim, ScriptContext& ctx);
    void gatherWorld(ScriptContext& ctx);
    void gatherPlayerTrain(const Simulation& sim, ScriptContext& ctx);
    void gatherOtherTrains(const Simulation& sim, ScriptContext& ctx);
    void gatherControlCenter();
    void emitTrainCars(const TrainSim& t, TrainState& ts, ScriptContext& ctx);
    void emit(ObjectId id, const glm::dmat3& rot, const glm::dvec3& pos, AnimState& st, ScriptContext& ctx, const Emit& e);
    void emitStatic(ObjectId id, const glm::dmat3& rot, const glm::dvec3& pos, const Emit& e, glm::vec2 shift = {});
    void emitAnimated(ObjectId id, const glm::dmat3& rot, const glm::dvec3& pos, AnimState& st, ScriptContext& ctx, const Emit& e);
    [[nodiscard]] u8 casterMask(const glm::dvec3& centre, f32 radius) const;
    // laying out
    void groupByObject();
    void logPick(const FrameView& view) const;

    ObjectLibrary& lib_;
    MeshCache& meshes_;
    MaterialTable& materials_;
    const Cab* cab_ = nullptr;
    const ctc::ControlCenter* ctc_ = nullptr;
    double ctcRadius_ = 0.0; // the control room's drawables around its frame (m), grown as they spread
    world::WorldScene* world_ = nullptr;
    std::function<int(u32)> worldAspect_;
    std::function<double(u32)> worldDoors_;
    std::function<double(u32)> worldSwitch_; // a switch's throw (0 its state 0 … 1 its state 1), for the turnouts' moving parts
    std::function<int(u32)> worldRoute_;
    std::function<BoardRows(u32)> worldBoard_;
    std::unordered_map<u32, BoardRows> boardFrame_; // this frame's boards, by platform
    const Inputs* in_ = nullptr;             // during gather()
    std::span<const ShadowCascade> cascades_; // this frame's (layOut())
    bool backfaceCulling_ = true;

    // animation state
    // per route placement (entries come and go as placements pass in and out of view: their
    // nodes from the shared pool of their size)
    std::unordered_map<u32, AnimState, std::hash<u32>, std::equal_to<u32>, phx::mem::PoolAllocator<std::pair<const u32, AnimState>>> routeAnim_;
    std::unordered_map<u64, AnimState> worldAnim_; // per animated world route object (ScenePlacement::Animated::key)
    std::vector<AnimState> carAnim_, cabBodyAnim_, cabElementAnim_;
    AnimState cabAnim_;
    std::vector<glm::dvec3> prevCarPos_;
    std::vector<TrainState> traffic_;                    // per Simulation::traffic entry
    std::unordered_map<u32, TrainState> playerTrains_;   // per Simulation::players id

    // this frame (reused: steady-state frames allocate nothing)
    std::vector<Item> items_, sorted_;
    std::vector<RayItem> rayItems_;
    std::vector<std::pair<u32, u32>> objectGroup_; // ObjectId → (stamp, group)
    std::vector<u32> groupStart_, group_, instanceIndices_;
    u32 groupStamp_ = 0;
    std::vector<Cmd> opaque_, blended_;
    std::array<std::vector<Cmd>, DynamicDraws::kCascades> shadow_;
    DynamicDraws draws_;
    Stats stats_;
    bool pick_ = false;
    f32 pickU_ = 0.0f, pickV_ = 0.0f;
};

} // namespace ots
