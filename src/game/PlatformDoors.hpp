#pragma once
// The platform screen doors beside the player's train (their look: the route's objects): they open and close
// with the train's doors on their side while the train stands alongside, with their sounds — the
// drive opening, the closing chime and the drive closing (route/ExternalAssets: the recorded
// door of tools/FetchAssets.sh, else synthesised).
//
//  * World runtime: each platform with "screenDoors" gets an opening (0 … 1) per frame, which the
//    route's animated objects bound to it read as `platformdoors` (Renderer::setWorldScene). Alongside: a point every 5 m of the
//    train lies on the platform's edge between its ends; the train's side facing the platform
//    follows from the way it runs the edge.
//  * Native routes: the route's animated objects read the train's doors (`platformdoors`);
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
    // open the screen doors beside them as the player's train does. A commuter train (전철:
    // `playerCommuter`, an AI train's TrafficOptions::commuter) closing its doors plays the
    // operator's announcement (world.json "operator.doorChime") in its cars, in place of the
    // screen doors' chime.
    void update(const Simulation& sim, const world::WorldRun* world, SoundManager& sound, bool playerCommuter = false);
    // A world platform's opening (0 shut … 1 open).
    [[nodiscard]] double opening(phx::u32 platform) const { return platform < opening_.size() ? opening_[platform] : 0.0; }

private:
    std::vector<double> opening_;
    std::array<bool, 2> target_{}; // the train's door targets last frame (left, right)
    std::vector<std::array<bool, 2>> aiDoors_; // … each AI train's (world runtime)
};

} // namespace ots
