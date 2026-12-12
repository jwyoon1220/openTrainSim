#pragma once
// The world runtime's CTC panel (세계 관제반, docs/world-compile.md "세계 모드"): the compiled
// railway as a schematic (rail::Schematic) in a window — track free / occupied (red) / in a set
// route (green), signals by aspect, switches by position, platforms, trains by name. A click on
// an entry signal sets its next route (all set: releases them), on a switch throws it
// (world/WorldControl). Opened with the control centre key in world mode.
//
// Threads: the board is painted where the UI runs from a model the game thread makes twice a
// second (BoardModel: what changes — occupancy, routes, switches, aspects, trains); the layout
// and the compiled railway it is drawn over never change. A click picks its signal or switch
// there and hands the press to the game thread.
#include "phx/platform/UIHost.hpp"
#include "phx/ui/UI.hpp"
#include "sim/World.hpp"
#include "world/WorldRun.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace ots {

// What the board shows that changes (made on the game thread).
struct BoardModel {
    std::vector<u8> edges;    // per schematic edge (Schematic::edges): 0 free, 1 occupied, 2 in a set route
    std::vector<u8> switches; // per switch: bit 0 reverse, bit 1 locked
    std::vector<int> aspects; // per signal
    struct Train {
        rail::EdgeHandle edge;
        double offset = 0.0;
        std::string label; // name and speed
    };
    std::vector<Train> trains;
    std::optional<std::pair<double, double>> focus; // the player's train: schematic x and units per metre (the first view)
};

class WorldBoard {
public:
    // `say`: shows a message on the HUD (game thread).
    WorldBoard(phx::UIHost& host, const Simulation& sim, world::WorldRun& run, std::function<void(std::string)> say);
    void toggle();
    [[nodiscard]] bool visible() const { return visible_; }
    void update(double dt); // (game thread) twice a second while shown: the model again

private:
    [[nodiscard]] std::shared_ptr<const BoardModel> model() const;
    phx::UIHost& host_;
    const Simulation& sim_;
    world::WorldRun& run_;
    std::function<void(std::string)> say_;
    phx::ui::Window& window_;
    phx::ui::Component* view_ = nullptr;
    phx::ui::Label* status_ = nullptr;
    std::atomic<bool> visible_{false}; // (written where the UI runs, read by the game)
    double refresh_ = 0.0;
};

} // namespace ots
