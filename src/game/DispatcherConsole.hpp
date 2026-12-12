#pragma once
// The human dispatcher's 2D console (multiplayer, --dispatcher): the route as a text diagram,
// a row per driver with their position and order buttons. The texts are made on the game thread
// and handed to the UI; the buttons hand their orders back.
#include "phx/platform/UIHost.hpp"
#include "phx/ui/UI.hpp"
#include "sim/World.hpp"

#include <map>
#include <vector>

namespace ots {

namespace net {
class SessionClient;
}

class DispatcherConsole {
public:
    DispatcherConsole(phx::UIHost& host, Simulation& sim, net::SessionClient& session);
    void toggle();
    void show();
    // Rebuilds the rows when the roster changes, refreshes the diagram twice a second.
    void update(double dt);

private:
    phx::UIHost& host_;
    Simulation& sim_;
    net::SessionClient& session_;
    phx::ui::Window& window_;
    phx::ui::Label* diagram_ = nullptr;
    phx::ui::Container* rows_ = nullptr;
    std::vector<u32> roster_;               // ids the rows were built for
    std::map<u32, phx::ui::Label*> status_; // per driver (the UI's)
    double refresh_ = 0.0;
};

} // namespace ots
