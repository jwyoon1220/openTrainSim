#pragma once
// The world runtime's CTC panel (세계 관제반, docs/world-compile.md "세계 모드"): the compiled
// railway as a schematic (rail::Schematic) in a window — track free / occupied (red) / in a set
// route (green), signals by aspect, switches by position, platforms, trains by name. A click on
// an entry signal sets its next route (all set: releases them), on a switch throws it
// (world/WorldControl). Opened with the control centre key in world mode.
#include "phx/ui/UI.hpp"
#include "sim/World.hpp"
#include "world/WorldRun.hpp"

#include <functional>
#include <string>

namespace ots {

class WorldBoard {
public:
    // `say`: shows a message on the HUD.
    WorldBoard(phx::ui::UI& gui, const Simulation& sim, world::WorldRun& run, std::function<void(std::string)> say);
    void toggle();
    [[nodiscard]] bool visible() const { return window_.visible(); }
    void update(double dt); // twice a second: the board again

private:
    phx::ui::Window& window_;
    phx::ui::Component* view_ = nullptr;
    phx::ui::Label* status_ = nullptr;
    double refresh_ = 0.0;
};

} // namespace ots
