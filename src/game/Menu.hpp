#pragma once
// Main menu: lists the routes and trains under the data folders (Catalogue), shows the route's
// and the train's description and picture, and fills LaunchOptions for runGame().
#include "game/Game.hpp"

namespace ots {

// false: the player quit. `opt.maxFrames > 0`: scripted (tests) — picks the remembered or first
// route after that many frames.
bool runMenu(LaunchOptions& opt, Config& cfg);

} // namespace ots
