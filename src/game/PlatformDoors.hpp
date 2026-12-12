#pragma once
// The platform screen doors beside the player's train (route/ScreenDoors): they open and close
// with the train's doors on their side while the train stands alongside, with their sounds — the
// drive opening, the closing chime and the drive closing (route/ExternalAssets: the recorded
// door of tools/FetchAssets.sh, else synthesised).
//
//  * World runtime: each platform with "screenDoors" gets an opening (0 … 1) per frame, which the
//    renderer slides its leaves by (Renderer::setWorldScene). Alongside: a point every 5 m of the
//    train lies on the platform's edge between its ends; the train's side facing the platform
//    follows from the way it runs the edge.
//  * Native routes: the leaves are animated objects (their function reads the train's doors);
//    here only the sounds, at a station with "screenDoors" whose platform the train's front is on.
#include "phx/core/Types.hpp"

#include <array>
#include <vector>

namespace ots {
class Simulation;
class SoundManager;
namespace world {
struct WorldRun;
}

class PlatformDoors {
public:
    // After the simulation step, before the sound's update. On the world's railway the AI trains
    // open the screen doors beside them as the player's train does.
    void update(const Simulation& sim, const world::WorldRun* world, SoundManager& sound);
    // A world platform's opening (0 shut … 1 open).
    [[nodiscard]] double opening(phx::u32 platform) const { return platform < opening_.size() ? opening_[platform] : 0.0; }

private:
    std::vector<double> opening_;
    std::array<bool, 2> target_{}; // the train's door targets last frame (left, right)
    std::vector<std::array<bool, 2>> aiDoors_; // … each AI train's (world runtime)
};

} // namespace ots
