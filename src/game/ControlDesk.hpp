#pragma once
// The game's side of the CTC control centre: builds it, feeds it the mouse while the player is in
// the control room, and carries out the orders given at its panel (on the local simulation, or
// through the server in multiplayer).
#include "ctc/ControlCenter.hpp"
#include "render/Renderer.hpp"
#include "util/Config.hpp"

#include <memory>
#include <string>

namespace ots {

namespace net {
class SessionClient;
}

class ControlDesk {
public:
    // Builds the centre for the route ([ctc] enabled / file, else <route>.ctc.json); null if off.
    static std::unique_ptr<ControlDesk> create(const Route& route, ObjectLibrary& lib, Renderer& renderer, const Config& cfg,
                                               const std::filesystem::path& routeFile);

    [[nodiscard]] ctc::ControlCenter& centre() { return *centre_; }
    [[nodiscard]] const ctc::ControlCenter& centre() const { return *centre_; }

    // Mouse in the control room (framebuffer pixels; `cam` is the view the click was made in).
    void press(const CameraState& cam, double x, double y, Extent2D fb);
    void release();
    void hover(const CameraState* cam, double x, double y, Extent2D fb); // null: not pointing at anything
    [[nodiscard]] bool capturing() const { return centre_->capturing(); }
    // A scripted click at screen coordinates u, v (−1 … 1); logs the result.
    void click(const CameraState& cam, double u, double v, Extent2D fb, const Simulation& sim);

    // Once per frame: board and lamps, then the orders. Returns a HUD message (empty: none).
    std::string update(Simulation& sim, net::SessionClient* session, double dt, const std::string& playerTrainNumber);

private:
    template <class Dispatch>
    std::string interlock(Simulation& sim, std::size_t index, bool set, net::SessionClient* session, Dispatch&& dispatch);
    std::unique_ptr<ctc::ControlCenter> centre_;
};

} // namespace ots
