#include "game/TestHooks.hpp"

#include "cab/Cab.hpp"
#include "game/Camera.hpp"
#include "game/ControlDesk.hpp"
#include "game/Player.hpp"
#include "phx/core/Log.hpp"
#include "util/Text.hpp"

#include <cstdlib>

namespace ots {

std::vector<std::optional<double>> numberList(std::string_view csv) {
    std::vector<std::optional<double>> out;
    for (std::string_view part : split(csv, ',')) out.push_back(parseDouble(part));
    return out;
}

TestHooks::TestHooks(const LaunchOptions& opt) : opt_(opt) {
    if (!opt.cabClick.empty()) {
        const auto v = numberList(opt.cabClick);
        if (v.size() >= 2 && v[0] && v[1]) cab_ = Click{*v[0], *v[1], long(v.size() > 2 ? v[2].value_or(60.0) : 60.0)};
    }
    if (const char* clicks = std::getenv("OTS_CTC_CLICK"))
        for (std::string_view one : split(clicks, ';'))
            if (const auto v = numberList(one); v.size() == 3 && v[0] && v[1] && v[2]) ctc_.push_back({*v[0], *v[1], long(*v[2])});
}

void TestHooks::afterStart(Simulation& sim) const {
    if (const char* at = std::getenv("OTS_START")) {
        const auto v = numberList(at);
        if (v.size() >= 2 && v[0] && v[1]) sim.train->placeAt(*v[0], *v[1]);
        if (v.size() >= 3 && v[2] && *v[2] < 0) sim.train->changeEnds();
        log::info("Start: {:.0f} m, track {:.1f} m, heading {:+d}", sim.train->front, v.size() > 1 && v[1] ? *v[1] : 0.0, sim.train->heading);
    }
    if (const char* at = std::getenv("OTS_START_TRACK"))
        if (const auto s = parseDouble(at)) sim.train->placeAt(*s);
    // the doors told to open on a side ("left", "right", "both"; screen door screenshots)
    if (const char* d = std::getenv("OTS_DOORS")) {
        const std::string_view side(d);
        sim.train->leftDoorsTarget = side == "left" || side == "both";
        sim.train->rightDoorsTarget = side == "right" || side == "both";
    }
}

void TestHooks::controlRoomEye(Body& body) const {
    const char* at = std::getenv("OTS_CTC_EYE");
    if (!at) return;
    const auto v = numberList(at);
    if (v.size() > 1 && v[0] && v[1]) body.eye.x = *v[0], body.eye.z = *v[1];
    if (v.size() > 2 && v[2]) body.yaw = *v[2];
    if (v.size() > 3 && v[3]) body.pitch = *v[3];
}

void TestHooks::beforeFrame(long frame, Renderer& renderer) const {
    if (opt_.maxFrames <= 0 || frame != opt_.maxFrames - 3) return;
    if (!opt_.screenshot.empty()) renderer.requestScreenshot(opt_.screenshot.string());
    if (!opt_.pick.empty())
        if (const auto v = numberList(opt_.pick); v.size() == 2 && v[0] && v[1]) renderer.pick(f32(*v[0]), f32(*v[1]));
}

void TestHooks::clicks(long frame, const CameraState& cam, Extent2D fb, Simulation& sim, Cab* cab, ControlDesk* desk) {
    if (cab && cab_ && cab_->frame == frame) { // press now, release next frame
        glm::dvec3 o, d;
        pixelRay(cam, sim.train->driverFrame(), (cab_->u + 1.0) * 0.5 * fb.width, (1.0 - cab_->v) * 0.5 * fb.height, fb, o, d);
        const int el = cab->pick(o, d);
        const bool hit = cab->press(0, o, d);
        log::info("cab click {:.3f},{:.3f}: {} (ray {:.2f},{:.2f},{:.2f} → {:.2f},{:.2f},{:.2f})", cab_->u, cab_->v, el >= 0 ? cab->view(std::size_t(el)).name : "-", o.x, o.y,
                  o.z, d.x, d.y, d.z);
        if (!hit) cab_.reset();
    } else if (cab && cab_ && cab_->frame + 1 == frame) {
        cab->release(0);
    }
    if (desk)
        for (const Click& c : ctc_)
            if (c.frame == frame) desk->click(cam, c.u, c.v, fb, sim);
}

} // namespace ots
