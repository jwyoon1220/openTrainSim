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
#include <optional>
#include <vector>

namespace ots::world {

struct ScenePlacement {
    ObjectId object = kNoObject;
    glm::dvec3 position{0.0};
    glm::dmat3 rotation{1.0}; // columns: right, up, forward
    std::optional<u32> signal; // a signal head: the RailSnapshot signal whose aspect picks the mesh
    std::optional<glm::dvec3> lamp; // a lamp (platform lamp post): where its light is (local), lit after dusk (render/FrameLighting)
    // A screen door leaf (route/ScreenDoors): drawn moved along its forward axis by
    // dir · kTravel · the opening of the RailSnapshot platform's doors (world/WorldScreenDoors).
    struct DoorLeaf {
        u32 platform = 0;
        f32 dir = 1.0f;
    };
    std::optional<DoorLeaf> door;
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
    // Every partition: its index, whether it is loaded, a version that changes whenever its
    // placements are rebuilt, the placements and its centre (the GPU scene keeps a batch each).
    template <class F>
    void forEachPartition(F&& f) const {
        for (u32 i = 0; i < parts_.size(); ++i) f(i, parts_[i].loaded, parts_[i].version, parts_[i].placements, parts_[i].centre);
    }
    // A signal's mesh for an aspect number (0 R, 1 YY, 2 Y, 3 YG, 4 G): the colour-light head, or
    // for a shunting signal (kind "shunt") the dwarf, stop or proceed.
    [[nodiscard]] ObjectId signalObject(u32 signal, int aspect) const {
        if (signal < shunt_.size() && shunt_[signal]) return shuntHeads_[aspect > 0 ? 1 : 0];
        return signalHeads_[std::size_t(std::clamp(aspect, 0, 4))];
    }
    [[nodiscard]] std::size_t loadedParts() const;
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
    };
    void build(u32 part);
    const WorldTrack& track_;
    ObjectLibrary& lib_;
    track::Registry registry_;
    std::vector<Partition> parts_;
    std::array<ObjectId, 5> signalHeads_{};
    std::array<ObjectId, 2> shuntHeads_{};
    std::vector<char> shunt_; // per signal: a shunting signal (a dwarf)
    const class WorldTerrain* terrain_ = nullptr;
};

} // namespace ots::world
