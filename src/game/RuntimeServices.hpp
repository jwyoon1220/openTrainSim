#pragma once
// The game's side of the PHX subsystem services (docs/engine-kernel.md 7, phx/abi/Services.h):
// the running game publishes a snapshot of its state once per frame (graphics, audio, the
// simulation's trains, the network), which the services hand to other modules from any thread
// without touching the live objects; and commands from other modules (a notice on screen, the HUD,
// mute) are queued here and carried out by the main loop at the start of the next frame.
#include "phx/abi/Services.h"

#include <cstdint>
#include <string>
#include <vector>

namespace ots::runtime {

struct Snapshot {
    PhxFrameStats graphics{};
    std::string audio = "no sound", network = "offline";
    std::vector<PhxTrainState> trains; // the player's first
    std::uint64_t tick = 0, stateHash = 0;
    std::uint32_t players = 0;
    bool live = false; // a run is going on
};
void publish(Snapshot s);
Snapshot latest();
void end(); // the run ended: the services answer PHX_E_CLOSED

struct Command {
    enum class Kind { Message, HudVisible, ToggleMute } kind = Kind::Message;
    std::string text;
    bool flag = false;
};
void post(Command c); // any thread
std::vector<Command> drain(); // main loop

// Registers phx.graphics, phx.audio, phx.ui, phx.physics and phx.network with the kernel's
// Service Manager (the application module's start); unregisters them (its stop).
void registerServices(const PhxKernelApi& kernel, HModule self);
void unregisterServices(const PhxKernelApi& kernel);
// Diagnostics sections (graphics, physics, and this module's own object tables) for phxctl and the
// in-game monitor (phx/abi/Diagnostics.h).
void registerDiagnostics(const PhxKernelApi& kernel, HModule self);
void unregisterDiagnostics(const PhxKernelApi& kernel);

} // namespace ots::runtime
