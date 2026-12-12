#include "game/Player.hpp"

#include "ctc/ControlCenter.hpp"

#include <algorithm>
#include <cmath>

namespace ots {
namespace {
constexpr double kEyeHeight = 1.62;    // m above the ground
constexpr double kBoardReach = 6.0;    // m from the cab door
constexpr double kDoorReach = 8.0;     // m from the control centre's entrance
double horizontal(glm::dvec3 a, glm::dvec3 b) { return std::hypot(a.x - b.x, a.z - b.z); }
} // namespace

double Player::groundAt(const glm::dvec3& p) { // rail level of the nearest track (no terrain collision)
    foot_.trackGuess = nearestTrackPosition(sim_.route, p, foot_.trackGuess);
    return sim_.route.poseAt(foot_.trackGuess).position.y;
}

glm::dvec3 Player::centreDoor() const {
    const RigidPose& f = centre_->frame();
    return f.position + f.rotation * glm::dvec3(0.0, 0.0, -15.0);
}

Player::Interaction Player::interaction() const {
    switch (place_) {
    case Place::Foot:
        if (!rules_.dispatcher && horizontal(foot_.eye, sim_.train->driverPose().position) < kBoardReach) return Interaction::Board;
        if (centre_ && (rules_.dispatcher || !rules_.online) && horizontal(foot_.eye, centreDoor()) < kDoorReach) return Interaction::EnterCentre;
        return Interaction::None;
    case Place::ControlRoom:
        if (rules_.online && rules_.dispatcher) return Interaction::None; // the dispatcher stays at the desk
        return rules_.walkable ? Interaction::LeaveCentre : Interaction::BackToCab;
    case Place::Train: return rules_.walkable ? Interaction::Alight : Interaction::None;
    case Place::Fly: return Interaction::None;
    }
    return Interaction::None;
}

std::string Player::prompt() const {
    switch (interaction()) {
    case Interaction::Board: return "E: 열차 탑승 (운전실)";
    case Interaction::EnterCentre: return "E: " + centre_->name() + " 들어가기";
    default: return {};
    }
}

std::string Player::interact() {
    switch (interaction()) {
    case Interaction::Board: place_ = Place::Train; return "열차 탑승";
    case Interaction::Alight:
        if (std::abs(sim_.train->speed) > 0.3) return "열차가 움직이는 중에는 내릴 수 없습니다";
        standBesideTrain();
        return "하차";
    case Interaction::EnterCentre: enterControlRoom(); return {};
    case Interaction::BackToCab: place_ = Place::Train; return {};
    case Interaction::LeaveCentre: {
        place_ = Place::Foot;
        foot_.eye = centreDoor();
        foot_.eye.y = groundAt(foot_.eye) + kEyeHeight;
        const glm::dvec3 out = -centre_->frame().rotation[2]; // facing away from the building
        foot_.yaw = std::atan2(out.x, out.z), foot_.pitch = 0.0;
        return {};
    }
    case Interaction::None: return {};
    }
    return {};
}

std::string Player::toggleControlRoom() {
    if (rules_.online) return rules_.dispatcher ? "관제사는 관제실에 있습니다" : "관제실은 관제사 전용입니다";
    if (!centre_) return "No control centre ([ctc] enabled = false)";
    if (place_ == Place::ControlRoom) {
        place_ = beforeCentre_;
        return {};
    }
    beforeCentre_ = place_;
    place_ = Place::ControlRoom;
    if (!roomEntered_) room_.eye = centre_->entrance(), room_.yaw = centre_->entranceYaw(), room_.pitch = -0.05, roomEntered_ = true;
    return centre_->name() + " — WASD 이동, 드래그 시점, 클릭 조작, F7 복귀";
}

void Player::standBesideTrain() {
    const TrainSim& t = *sim_.train;
    const CarPose car = t.driverFrame();
    double side = 1.0; // the platform side of the next stop, else the right
    if (sim_.nextStation && sim_.route.stations[*sim_.nextStation].doors < 0) side = -1.0;
    const auto [dp, X, Y, Z] = t.driverPose();
    glm::dvec3 p = car.position + car.X * (side * 3.2) + car.Z * (glm::dot(dp - car.position, car.Z) - 2.0);
    foot_.trackGuess = t.routePosition(t.front);
    p.y = groundAt(p) + kEyeHeight;
    foot_.eye = p;
    const glm::dvec3 to = dp - p;
    foot_.yaw = std::atan2(to.x, to.z), foot_.pitch = 0.0;
    place_ = Place::Foot;
}

void Player::enterControlRoom() {
    place_ = Place::ControlRoom;
    room_.eye = centre_->entrance(), room_.yaw = centre_->entranceYaw(), room_.pitch = -0.05;
    roomEntered_ = true;
}

void Player::fly(const glm::dvec3& eye, double yaw, double pitch) {
    place_ = Place::Fly;
    foot_.eye = eye, foot_.yaw = yaw, foot_.pitch = pitch;
}

void Player::steer(const LookInput& in, bool run, double dt) {
    Body& b = place_ == Place::ControlRoom ? room_ : foot_;
    b.yaw += in.yaw, b.pitch = std::clamp(b.pitch + in.pitch, -1.4, 1.4);
    const double c = std::cos(b.yaw), s = std::sin(b.yaw);
    if (place_ == Place::ControlRoom) {
        const double speed = (run ? 3.2 : 1.4) * dt / std::max(1.0, std::hypot(in.move.x, in.move.z));
        b.eye = centre_->walk(b.eye, glm::dvec2((in.move.x * c + in.move.z * s) * speed, (in.move.z * c - in.move.x * s) * speed), dt);
    } else if (place_ == Place::Fly) {
        const double speed = (run ? 80.0 : 15.0) * dt;
        const double cp = std::cos(b.pitch), sp = std::sin(b.pitch);
        const glm::dvec3 fwd(s * cp, sp, c * cp), right(c, 0.0, -s); // the look and its horizontal right
        glm::dvec3 d = fwd * in.move.z + right * in.move.x + glm::dvec3(0.0, in.move.y, 0.0);
        if (glm::length(d) > 1.0) d = glm::normalize(d);
        b.eye += d * speed;
        b.eye.y = std::max(b.eye.y, groundAt(b.eye) + 0.5);
    } else if (place_ == Place::Foot) {
        const double speed = (run ? 4.0 : 1.4) * dt / std::max(1.0, std::hypot(in.move.x, in.move.z));
        b.eye.x += (in.move.x * c + in.move.z * s) * speed;
        b.eye.z += (in.move.z * c - in.move.x * s) * speed;
        const double target = groundAt(b.eye) + kEyeHeight;
        b.eye.y += (target - b.eye.y) * std::min(1.0, dt * 8.0); // steps eased
    }
}

CameraState Player::pose(double fovDeg) const {
    CameraState cam;
    cam.fovY = float(glm::radians(fovDeg));
    cam.interior = false;
    if (place_ == Place::ControlRoom) {
        const RigidPose& f = centre_->frame();
        cam.position = f.position + f.rotation * room_.eye;
        basisFrom(lookDir(f.rotation[0], f.rotation[1], f.rotation[2], room_.yaw, room_.pitch), f.rotation[1], cam);
        cam.trackPosition = centre_->trackPosition();
    } else {
        cam.position = foot_.eye;
        basisFrom(lookDir(glm::dvec3(1, 0, 0), glm::dvec3(0, 1, 0), glm::dvec3(0, 0, 1), foot_.yaw, foot_.pitch), glm::dvec3(0, 1, 0), cam);
        cam.trackPosition = foot_.trackGuess;
    }
    return cam;
}

} // namespace ots
