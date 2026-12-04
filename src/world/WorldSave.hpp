#pragma once
// Saving and loading a game on a compiled world (the world runtime; docs/world-compile.md "저장"):
// the rail save format (rail/Save: positions by persistent address, switches, set routes; across
// package updates through migrations.json) with the game's clock, each train's speed and cab,
// and the AI trains that have finished.
//
// Loading resolves every key against the world now running (refused whole when one does not
// resolve, nothing moved), then puts the player's train and each saved AI train where it was
// (their drivers find their way on to `to` again), throws the switches, sets the routes again
// and the clock.
#include "rail/Save.hpp"
#include "util/Expected.hpp"

#include <string>

namespace ots {
class Simulation;
}

namespace ots::world {

struct WorldRun;
class WorldSession;

inline constexpr std::string_view kPlayerName = "#player"; // the player's train in a save

[[nodiscard]] rail::SaveData captureSave(const WorldRun& run, const Simulation& sim);
// Returns a summary for the HUD ("저장 불러옴: …").
Expected<std::string> applySave(WorldRun& run, WorldSession& session, Simulation& sim, const rail::SaveData& save);

} // namespace ots::world
