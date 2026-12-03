#include "game/Camera.hpp"

#include "cab/Cab.hpp"
#include "util/Text.hpp"

#include <algorithm>
#include <cmath>

namespace ots {

std::string_view trainViewName(TrainView v) {
    switch (v) {
    case TrainView::Interior: return "cab";
    case TrainView::Exterior: return "exterior";
    case TrainView::Track: return "track";
    case TrainView::Free: return "free";
    }
    return "";
}

glm::dvec3 lookDir(const glm::dvec3& X, const glm::dvec3& Y, const glm::dvec3& Z, double yaw, double pitch) {
    return glm::normalize(std::cos(pitch) * (std::sin(yaw) * X + std::cos(yaw) * Z) + std::sin(pitch) * Y);
}

void basisFrom(const glm::dvec3& dir, const glm::dvec3& up, CameraState& c) {
    c.Z = glm::normalize(dir);
    glm::dvec3 x = glm::cross(up, c.Z);
    if (glm::length(x) < 1e-6) x = glm::cross(glm::dvec3(0, 0, 1), c.Z);
    c.X = glm::normalize(x);
    c.Y = glm::cross(c.Z, c.X);
}

void pixelRay(const CameraState& cam, const glm::dvec3& origin, const glm::dmat3& axes, double x, double y, Extent2D fb, glm::dvec3& o, glm::dvec3& d) {
    const double aspect = double(fb.width) / double(std::max(1u, fb.height));
    const double u = 2.0 * x / double(std::max(1u, fb.width)) - 1.0, v = 1.0 - 2.0 * y / double(std::max(1u, fb.height));
    const double ty = std::tan(0.5 * double(cam.fovY));
    const glm::dvec3 w = glm::normalize(cam.Z + cam.X * (u * ty * aspect) + cam.Y * (v * ty));
    const glm::dvec3 rel = cam.position - origin;
    o = {glm::dot(rel, axes[0]), glm::dot(rel, axes[1]), glm::dot(rel, axes[2])};
    d = {glm::dot(w, axes[0]), glm::dot(w, axes[1]), glm::dot(w, axes[2])};
}

double nearestTrackPosition(const Route& route, const glm::dvec3& p, double guess) {
    if (route.blocks.empty()) return 0.0;
    const int g = route.blockAt(guess);
    int best = g;
    double bestD = 1e300;
    for (int b = std::max(0, g - 400); b < std::min(int(route.blocks.size()), g + 400); ++b) {
        const double d = glm::length(route.blocks[std::size_t(b)].origin - p);
        if (d < bestD) bestD = d, best = b;
    }
    const RouteBlock& blk = route.blocks[std::size_t(best)];
    const glm::dvec3 dir(blk.startDir.x, 0.0, blk.startDir.y);
    const double t = std::clamp(glm::dot(p - blk.origin, dir), -route.blockLength, 2.0 * route.blockLength);
    return std::clamp(best * route.blockLength + t, 0.0, route.endPosition() - 1.0);
}

namespace {
// "1.5,-2,x" → {1.5, -2, nullopt}
std::vector<std::optional<double>> numbers(std::string_view csv) {
    std::vector<std::optional<double>> out;
    for (std::string_view part : split(csv, ',')) out.push_back(parseDouble(part));
    return out;
}
} // namespace

bool CameraRig::applyLaunchOption(std::string_view option) {
    if (option.starts_with("exterior")) {
        view = TrainView::Exterior;
        if (const auto c = option.find(':'); c != std::string_view::npos) { // "exterior:<distance>,<yaw>,<pitch>"
            const auto v = numbers(option.substr(c + 1));
            for (std::size_t k = 0; k < v.size() && k < 3; ++k)
                if (v[k]) (k == 0 ? extDist : k == 1 ? extYaw : extPitch) = *v[k];
        }
        return true;
    }
    if (option == "track") return view = TrainView::Track, true;
    if (option.starts_with("spot:")) { // a fixed camera beside the track looking at another track position
        const auto v = numbers(option.substr(5));
        if (v.size() >= 4 && v[0] && v[1] && v[2] && v[3])
            view = TrainView::Track, spot = std::array{*v[0], *v[1], *v[2], *v[3], v.size() > 4 && v[4] ? *v[4] : 0.0, v.size() > 5 && v[5] ? *v[5] : 0.0};
        return true;
    }
    if (option.starts_with("cab:")) { // "cab:<yaw>,<pitch>"
        const auto v = numbers(option.substr(4));
        if (v.size() > 0 && v[0]) yaw = *v[0];
        if (v.size() > 1 && v[1]) pitch = *v[1];
        return true;
    }
    return option.empty() || option == "cab";
}

void CameraRig::switchTo(TrainView v, const TrainSim& train) {
    if (v == TrainView::Track) trackCam = -1.0;
    if (v == TrainView::Free && view != TrainView::Free) { // start the fly-by behind the cab
        const auto [p, X, Y, Z] = train.driverPose();
        freePos = p + Y * 3.0 - Z * 10.0;
        freeYaw = std::atan2(Z.x, Z.z);
        freePitch = -0.1;
        freeTrackGuess = train.routePosition(train.front);
    }
    view = v;
}

void CameraRig::resetHead(double defaultFov) {
    yaw = pitch = 0.0;
    offset = glm::dvec3(0.0);
    fovDeg = defaultFov;
}

void CameraRig::steer(const LookInput& in, double dt) {
    switch (view) {
    case TrainView::Interior: yaw += in.yaw, pitch += in.pitch; break;
    case TrainView::Exterior: extYaw += in.yaw, extPitch -= in.pitch; break;
    case TrainView::Free: freeYaw += in.yaw, freePitch += in.pitch; break;
    default: break;
    }
    if (in.scroll != 0.0) {
        if (view == TrainView::Exterior) extDist = std::clamp(extDist * std::pow(0.9, in.scroll), 5.0, 2000.0);
        else if (view == TrainView::Free) freeSpeed = std::clamp(freeSpeed * std::pow(1.25, in.scroll), 1.0, 2000.0);
        else fovDeg = std::clamp(fovDeg - in.scroll * 3.0, 20.0, 110.0);
    }
    pitch = std::clamp(pitch, -1.4, 1.4);
    freePitch = std::clamp(freePitch, -1.5, 1.5);
    extPitch = std::clamp(extPitch, -0.2, 1.5);
    if (view == TrainView::Interior) offset = glm::clamp(offset + in.move * (1.5 * dt), glm::dvec3(-1.5), glm::dvec3(1.5));
    if (view == TrainView::Free) {
        const glm::dvec3 dir = lookDir(glm::dvec3(1, 0, 0), glm::dvec3(0, 1, 0), glm::dvec3(0, 0, 1), freeYaw, freePitch);
        CameraState c;
        basisFrom(dir, glm::dvec3(0, 1, 0), c);
        freePos += (c.X * in.move.x + glm::dvec3(0, 1, 0) * in.move.y + c.Z * in.move.z) * freeSpeed * dt;
    }
}

CameraState CameraRig::pose(const Simulation& sim, const Cab* cab, double) {
    const Route& route = sim.route;
    const TrainSim& train = *sim.train;
    CameraState cam;
    cam.fovY = float(glm::radians(fovDeg));
    cam.interior = false;
    switch (view) {
    case TrainView::Interior: {
        auto [dp, X, Y, Z] = train.driverPose();
        if (const auto eye = cab ? cab->eye() : std::nullopt) dp = train.driverFrame().position + X * eye->x + Y * eye->y + Z * eye->z;
        cam.position = dp + X * offset.x + Y * offset.y + Z * offset.z;
        basisFrom(lookDir(X, Y, Z, yaw, pitch), Y, cam);
        cam.trackPosition = train.routePosition(train.front);
        cam.interior = true;
        break;
    }
    case TrainView::Exterior: {
        const CarPose car = train.driverFrame();
        const glm::dvec3 target = car.position + car.Y * 2.0;
        const glm::dvec3 dir = lookDir(car.X, glm::dvec3(0, 1, 0), car.Z, extYaw, -extPitch);
        cam.position = target - dir * extDist;
        basisFrom(dir, glm::dvec3(0, 1, 0), cam);
        cam.trackPosition = train.routePosition(train.front - 0.5 * train.length());
        break;
    }
    case TrainView::Track: {
        if (spot) {
            const auto [s0, x, y, s1, lx, ly] = *spot;
            const TrackPose a = route.poseAt(s0), b = route.poseAt(s1);
            cam.position = a.position + a.side * x + a.up * y;
            basisFrom(b.position + b.side * lx + b.up * ly - cam.position, glm::dvec3(0, 1, 0), cam);
            cam.trackPosition = s0;
            break;
        }
        const double front = train.routePosition(train.front); // trackside camera on rail 0
        if (trackCam < 0 || front > trackCam + 60.0 || trackCam > front + 900.0) trackCam = std::min(front + 350.0, route.endPosition() - 2.0);
        const TrackPose tp = route.poseAt(trackCam);
        cam.position = tp.position + tp.side * 5.0 + tp.up * 2.5;
        const CarPose& car = train.cars.front();
        basisFrom(car.position + car.Y * 2.0 - cam.position, glm::dvec3(0, 1, 0), cam);
        cam.trackPosition = trackCam;
        break;
    }
    case TrainView::Free: {
        basisFrom(lookDir(glm::dvec3(1, 0, 0), glm::dvec3(0, 1, 0), glm::dvec3(0, 0, 1), freeYaw, freePitch), glm::dvec3(0, 1, 0), cam);
        cam.position = freePos;
        freeTrackGuess = nearestTrackPosition(route, freePos, freeTrackGuess);
        cam.trackPosition = freeTrackGuess;
        break;
    }
    }
    return cam;
}

} // namespace ots
