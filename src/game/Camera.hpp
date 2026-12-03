#pragma once
// The train views (cab, exterior, track, free fly): their state and the camera pose each frame.
// On foot and in the control room the player's own body gives the view (game/Player.hpp).
#include "render/Renderer.hpp"

#include <array>
#include <optional>
#include <string_view>

namespace ots {

class Cab;

enum class TrainView { Interior, Exterior, Track, Free };
std::string_view trainViewName(TrainView v);

// Direction from yaw (towards X from Z) and pitch (towards Y) in the basis X, Y, Z.
glm::dvec3 lookDir(const glm::dvec3& X, const glm::dvec3& Y, const glm::dvec3& Z, double yaw, double pitch);
// Camera axes looking along `dir` with `up` above.
void basisFrom(const glm::dvec3& dir, const glm::dvec3& up, CameraState& c);
// Ray through framebuffer pixel (x, y) in the coordinates of a frame (origin + axes).
void pixelRay(const CameraState& cam, const glm::dvec3& origin, const glm::dmat3& axes, double x, double y, Extent2D fb, glm::dvec3& o,
              glm::dvec3& d);
inline void pixelRay(const CameraState& cam, const CarPose& car, double x, double y, Extent2D fb, glm::dvec3& o, glm::dvec3& d) {
    pixelRay(cam, car.position, glm::dmat3(car.X, car.Y, car.Z), x, y, fb, o, d);
}
// Track position nearest to a world point (searching around `guess`).
double nearestTrackPosition(const Route& route, const glm::dvec3& p, double guess);

// Continuous input for a frame: look (radians), zoom (scroll steps), move (−1..1 per axis).
struct LookInput {
    double yaw = 0.0, pitch = 0.0, scroll = 0.0;
    glm::dvec3 move{0.0};
};

struct CameraRig {
    TrainView view = TrainView::Interior;
    double fovDeg = 55.0;
    // cab: head turn and offset (car frame)
    double yaw = 0.0, pitch = 0.0;
    glm::dvec3 offset{0.0};
    // exterior: orbit around the driven car
    double extYaw = 2.6, extPitch = 0.25, extDist = 45.0;
    // track: a fixed camera ahead of the train, or a scripted spot
    double trackCam = -1.0;
    std::optional<std::array<double, 6>> spot; // s, x, y, look s, look x, look y
    // free fly
    glm::dvec3 freePos{0.0};
    double freeYaw = 0.0, freePitch = 0.0, freeSpeed = 30.0, freeTrackGuess = 0.0;

    // `--camera` (exterior:d,yaw,pitch / track / spot:… / cab:yaw,pitch); false: not a train view
    bool applyLaunchOption(std::string_view option);
    void switchTo(TrainView v, const TrainSim& train);
    void resetHead(double defaultFov);
    // Mouse / keys for the current view.
    void steer(const LookInput& in, double dt);
    [[nodiscard]] CameraState pose(const Simulation& sim, const Cab* cab, double dt);
};

} // namespace ots
