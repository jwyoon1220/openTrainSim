#pragma once
// CTC (열차집중제어) control centre: a building beside the route with the dispatcher's control
// room inside, entered on foot (first-person view). Modelled on a Korean railway traffic control
// centre (철도교통관제센터):
//  * front wall: the large display board (대형표시반) — a video wall of rear-projection cubes
//    showing the route schematically: block sections (free / occupied red / route set green /
//    held yellow), signals, switches, stations, train number windows (열번창) and a clock;
//  * curved rows of dispatcher consoles (관제 콘솔) with monitors, a supervisor desk on a raised
//    tier behind them and a visitor gallery behind a glass partition;
//  * the route control panel (진로 제어반) on the centre console: illuminated push buttons that
//    select a section, station or switch and issue orders (departure, hold, stop, slow, release,
//    switch normal / reverse, all-stop).
// Everything is built in memory from the route (no files needed); placement and labels come
// from an optional JSON file (docs/ctc.md). Text is baked into textures in the user cache.
// Coordinates of the centre: x right, y up (floor 0), z towards the display board.
#include "bve/ObjectLibrary.hpp"
#include "sim/World.hpp"
#include "util/Expected.hpp"

#include <glm/glm.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ots::ctc {

// An order the dispatcher gave at the panel; the game applies it (locally or over the network).
struct Action {
    // Route: set (reverse = false) or release (true) the interlocking route `index`
    // (Route::interlocking); the game throws its switches and clears its entry signal.
    enum class Kind : u8 { Dispatch, Switch, Route } kind = Kind::Dispatch;
    std::size_t index = 0; // section / switch / interlocking route
    DispatchOrder order = DispatchOrder::None;
    std::optional<double> speedLimit; // m/s
    bool reverse = false;
};

// One object to draw, in centre coordinates.
struct Drawable {
    ObjectId object = kNoObject;
    RigidPose pose;
    f32 brightness = 1.0f;
};

class ControlCenter {
public:
    ~ControlCenter();
    ControlCenter(const ControlCenter&) = delete;
    ControlCenter& operator=(const ControlCenter&) = delete;

    // Builds the building, the room and the board for `route`. `config` may be empty (defaults).
    static Expected<std::unique_ptr<ControlCenter>> build(const Route& route, ObjectLibrary& lib, const std::filesystem::path& config);

    // Centre → world (rotation columns: the centre's x, y, z axes).
    [[nodiscard]] const RigidPose& frame() const;
    [[nodiscard]] double trackPosition() const; // the route position it stands at (streaming)
    [[nodiscard]] const std::string& name() const;

    // Walking: where one comes in (eye, centre coordinates) and the direction one faces (yaw
    // about y, 0 = towards the board). walk() moves the eye by `move` (x, z, metres) with
    // collisions against the walls and the furniture; the eye height follows the floor tiers.
    [[nodiscard]] glm::dvec3 entrance() const;
    [[nodiscard]] double entranceYaw() const;
    [[nodiscard]] glm::dvec3 walk(const glm::dvec3& eye, glm::dvec2 move, double dt) const;

    // Once per frame: board states, train numbers, clock, button lamps. `playerNumber` is the
    // number shown for the local train.
    void update(const Simulation& sim, double dt, const std::string& playerNumber);

    // Mouse rays in centre coordinates. press() returns true when a button or the board took it.
    void hover(const glm::dvec3& origin, const glm::dvec3& dir);
    bool press(const glm::dvec3& origin, const glm::dvec3& dir);
    void release();
    [[nodiscard]] bool capturing() const;
    [[nodiscard]] std::string tooltip() const;           // the button under the mouse
    [[nodiscard]] std::string status(const Simulation& sim) const; // the selection (HUD line)

    std::vector<Action> actions; // drained by the game
    // Interlocking routes set from the panel (Route::interlocking). A set route whose entry
    // signal's proceed order has gone (the train passed it) releases itself in update().
    [[nodiscard]] bool routeSet(std::size_t route) const;
    void markRoute(std::size_t route, bool set);
    // A set route needs this switch: it cannot be thrown by hand (the route that locks it).
    [[nodiscard]] std::optional<std::size_t> switchLockedBy(std::size_t sw) const;

    [[nodiscard]] const std::vector<Drawable>& drawables() const; // this frame
    [[nodiscard]] const std::vector<ObjectId>& objects() const;   // every object (pinning)

    struct Impl; // ControlCenter.cpp

private:
    ControlCenter();
    std::unique_ptr<Impl> impl_;
};

} // namespace ots::ctc
