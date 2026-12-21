#pragma once
// What the world runtime draws, loaded by partition (docs/railway-world-architecture-spec.md §6.1:
// geometry resident, trackside and meshes per partition). A partition is one compiled part (a
// facility or a section). Near the camera its placements are made — track pieces swept along its
// edges' alignments (route/TrackBuilder, as native routes build theirs), platforms, signals — and
// dropped again when the camera is far; the meshes themselves stream through the renderer's mesh
// cache as for any route.
//
// Placements are in engine coordinates of the world's anchor (world/WorldFollower.hpp).
#include "bve/ObjectLibrary.hpp"
#include "route/TrackBuilder.hpp"
#include "world/WorldFollower.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <optional>
#include <vector>

namespace ots::world {

} // namespace ots::world
namespace ots {
// What a platform's train information board shows (world/WorldSession::board): rows of
// (destination, kind, where, state, place), and a whole-board message: mode 1 the next train left
// the station before, 2 it is coming in, 3 a train runs through, 4 it stands at the platform,
// 5 a train has just left; its destination, kind (1 행, 2 급행) and next stop's name.
struct BoardContent {
    std::vector<std::tuple<std::string, int, int, int, std::string>> rows;
    int mode = 0;
    std::string modeDest;
    int modeKind = 0;
    std::string modeNext;
};
} // namespace ots
namespace ots::world {

// A stretch of an edge the plain track leaves to a turnout (world/WorldTurnouts): one rail (the
// crossing's inner rails; side −1 left, +1 right, facing the edge's direction) or, side 0, the
// sleepers (the turnout's long bearers lie there); edge positions.
struct RailCut {
    int side = 0;
    double s0 = 0.0, s1 = 0.0;
};

struct ScenePlacement {
    ObjectId object = kNoObject;
    glm::dvec3 position{0.0};
    glm::dmat3 rotation{1.0}; // columns: right, up, forward
    std::optional<u32> signal; // a signal head: the RailSnapshot signal whose aspect picks the mesh
    std::optional<glm::dvec3> lamp; // a lamp (platform lamp post): where its light is (local), lit after dusk (render/FrameLighting)
    // A route object (RailSnapshot::objects) that is an animated object: drawn each frame by
    // the renderer, its functions reading the signal (`section`) and the platform
    // (`platformdoors`) it is bound to. `key` names its animation state.
    struct Animated {
        u64 key = 0;
        u32 signal = 0xFFFFFFFFu, platform = 0xFFFFFFFFu;
        // a train information board (its model has a <name>.board.json beside it): the
        // destinations its strip has, in state order (boarddest = index + 1)
        struct Names {
            std::vector<std::string> destinations, stations; // boarddest / boardplace = index + 1
        };
        std::shared_ptr<const Names> board;
        u32 sw = 0xFFFFFFFFu; // a turnout's moving parts (world/WorldTurnouts): the switch whose throw `switchposition` reads
    };
    std::optional<Animated> animated;
};

class WorldScene {
public:
    WorldScene(const WorldTrack& track, ObjectLibrary& lib);

    // Loads the partitions within `load` m of the camera (their bounds), drops those beyond `drop`.
    void update(const glm::dvec3& camera, double load, double drop);
    template <class F>
    void forEach(F&& f) const {
        for (const Partition& p : parts_)
            if (p.loaded)
                for (const ScenePlacement& x : p.placements) f(x);
    }
    // Only the placements that change each frame (animated objects, signal heads) of the loaded
    // partitions: the far view's partitions hold mostly static scenery, not looked at one by one.
    template <class F>
    void forEachDynamic(F&& f) const {
        for (const Partition& p : parts_)
            if (p.loaded)
                for (const u32 i : p.dynamic) f(p.placements[i]);
    }
    // Every partition: its index, whether it is loaded, a version that changes whenever its
    // placements are rebuilt, the placements and its centre (the GPU scene keeps a batch each).
    template <class F>
    void forEachPartition(F&& f) const {
        for (u32 i = 0; i < parts_.size(); ++i) f(i, parts_[i].loaded, parts_[i].version, parts_[i].placements, parts_[i].centre);
    }
    // A signal's mesh for an aspect number (0 R, 1 YY, 2 Y, 3 YG, 4 G): the colour-light head, or
    // for a shunting signal (kind "shunt") the dwarf, stop or proceed, for a starting signal (kind
    // "starting") its red / blue head.
    // `aspect` −1: the signal is extinguished (its lamps all dark).
    [[nodiscard]] ObjectId signalObject(u32 signal, int aspect) const {
        const bool dark = aspect < 0;
        if (signal < shunt_.size() && shunt_[signal]) return shuntHeads_[aspect > 0 ? 1 : 0];
        if (signal < calling_.size() && calling_[signal]) return callingHeads_[aspect > 0 ? 1 : 0];            // 유도: dark until cleared
        if (signal < repeating_.size() && repeating_[signal]) return repeatingHeads_[dark ? 3 : aspect == 0 ? 0 : aspect == 4 ? 2 : 1]; // 중계: horizontal / diagonal / vertical
        if (signal < starting_.size() && starting_[signal]) return startingHeads_[dark ? 2 : aspect > 0 ? 1 : 0]; // (red stop, blue 출발진행)
        if (signal < home_.size() && home_[signal]) return homeHeads_[dark ? 5 : std::size_t(std::clamp(aspect, 0, 4))];
        return signalHeads_[dark ? 5 : std::size_t(std::clamp(aspect, 0, 4))];
    }
    [[nodiscard]] bool signalIsStarting(u32 signal) const { return signal < starting_.size() && starting_[signal]; }
    [[nodiscard]] std::size_t loadedParts() const;
    // Where each package's files are (package address → directory holding its assets/): the
    // route objects' models are read from there (world/WorldRun).
    void setAssetRoots(std::map<std::string, std::filesystem::path> roots) { assetRoots_ = std::move(roots); }
    [[nodiscard]] std::size_t partCount() const { return parts_.size(); }
    // Terrain tiles join each partition's placements (those loaded already are rebuilt).
    void setTerrain(const class WorldTerrain* terrain);

private:
    struct Partition {
        glm::dvec3 centre{0.0};
        double radius = 0.0;
        bool loaded = false;
        u64 version = 0;
        std::vector<ScenePlacement> placements;
        std::vector<u32> dynamic; // the placements that change (animated, signal heads)
    };
    void build(u32 part);           // its placements, then which of them change
    void buildPlacements(u32 part);
    const WorldTrack& track_;
    ObjectLibrary& lib_;
    track::Registry registry_;
    std::vector<Partition> parts_;
    std::map<u32, std::vector<RailCut>> railCuts_; // per edge: rails left to the turnouts (world/WorldTurnouts)
    std::array<ObjectId, 6> signalHeads_{}, homeHeads_{}; // (aspects 0–4, 5 extinguished)
    std::array<ObjectId, 2> shuntHeads_{};
    std::array<ObjectId, 3> startingHeads_{};
    std::array<ObjectId, 2> callingHeads_{};
    std::array<ObjectId, 4> repeatingHeads_{};
    std::vector<char> shunt_, starting_, home_, calling_, repeating_;
    std::map<std::string, std::filesystem::path> assetRoots_;
    std::set<ObjectId> k0Logged_;
    std::map<std::string, std::shared_ptr<const ScenePlacement::Animated::Names>> boards_; // board sidecars read (null: none) // (OTS_WORLD_DEBUG: each route object's model reported once) // per signal: a shunting signal (a dwarf)
    const class WorldTerrain* terrain_ = nullptr;
};

} // namespace ots::world
