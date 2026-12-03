#pragma once
// Scripted runs (smoke tests, screenshots): where the train starts, where the eye is, clicks on
// the cab and the control panel at given frames, a screenshot and an object pick near the end.
//   OTS_START="<s>,<track offset>[,<heading>]"   OTS_START_TRACK=<s>
//   OTS_CTC_EYE="<x>,<z>[,<yaw>[,<pitch>]]"      OTS_CTC_CLICK="<u>,<v>,<frame>;…"
//   --cab-click u,v[,frame]   --screenshot / --pick (with --frames)
#include "game/Game.hpp"
#include "render/Renderer.hpp"

#include <optional>
#include <vector>

namespace ots {

class Cab;
class ControlDesk;
struct Body;

class TestHooks {
public:
    explicit TestHooks(const LaunchOptions& opt);
    void afterStart(Simulation& sim) const;      // the train's start position
    void controlRoomEye(Body& body) const;       // the eye in the control room
    void beforeFrame(long frame, Renderer& renderer) const; // screenshot / pick requests
    // Clicks due this frame. `cam`: the view of the last frame.
    void clicks(long frame, const CameraState& cam, Extent2D fb, Simulation& sim, Cab* cab, ControlDesk* desk);

private:
    struct Click {
        double u, v;
        long frame;
    };
    const LaunchOptions& opt_;
    std::optional<Click> cab_;
    std::vector<Click> ctc_;
};

// "1.5,-2,x" → {1.5, -2, nullopt}
std::vector<std::optional<double>> numberList(std::string_view csv);

} // namespace ots
