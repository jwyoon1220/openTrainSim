#include "game/ControlDesk.hpp"

#include "game/Camera.hpp"
#include "net/Session.hpp"
#include "phx/core/Log.hpp"
#include "util/Paths.hpp"

namespace ots {

std::unique_ptr<ControlDesk> ControlDesk::create(const Route& route, ObjectLibrary& lib, Renderer& renderer, const Config& cfg,
                                                 const std::filesystem::path& routeFile) {
    if (!cfg.getBool("ctc", "enabled", true)) return nullptr;
    std::filesystem::path file = cfg.get("ctc", "file", "");
    if (file.empty()) { // <route>.ctc.json next to the route, if there is one
        const std::filesystem::path beside = routeFile.parent_path() / (routeFile.stem().string() + ".ctc.json");
        if (fileExists(beside)) file = beside;
    }
    auto built = ctc::ControlCenter::build(route, lib, file);
    if (!built) {
        log::warn("CTC: {}", built.error());
        return nullptr;
    }
    auto desk = std::make_unique<ControlDesk>();
    desk->centre_ = std::move(*built);
    renderer.setControlCenter(desk->centre_.get());
    return desk;
}

void ControlDesk::press(const CameraState& cam, double x, double y, Extent2D fb) {
    glm::dvec3 o, d;
    pixelRay(cam, centre_->frame().position, centre_->frame().rotation, x, y, fb, o, d);
    centre_->press(o, d);
}

void ControlDesk::release() { centre_->release(); }

void ControlDesk::hover(const CameraState* cam, double x, double y, Extent2D fb) {
    if (!cam) return centre_->hover(glm::dvec3(0.0), glm::dvec3(0.0));
    glm::dvec3 o, d;
    pixelRay(*cam, centre_->frame().position, centre_->frame().rotation, x, y, fb, o, d);
    centre_->hover(o, d);
}

void ControlDesk::click(const CameraState& cam, double u, double v, Extent2D fb, const Simulation& sim) {
    glm::dvec3 o, d;
    pixelRay(cam, centre_->frame().position, centre_->frame().rotation, (u + 1.0) * 0.5 * fb.width, (1.0 - v) * 0.5 * fb.height, fb, o, d);
    const bool hit = centre_->press(o, d);
    centre_->release();
    log::info("CTC click {:.3f},{:.3f}: {} → {}", u, v, hit ? "hit" : "-", centre_->status(sim));
}

// Sets or releases an interlocking route (Route::interlocking, spec §15 C5 on the converted
// world): set = no conflicting route set, every switch it needs free to go its way (no train on
// it), then the switches thrown and locked and the entry signal given proceed. Returns a
// message for the HUD (empty: done).
template <class Dispatch>
std::string ControlDesk::interlock(Simulation& sim, std::size_t index, bool set, net::SessionClient* session, Dispatch&& dispatch) {
    const Route& route = sim.route;
    if (index >= route.interlocking.size()) return {};
    const Route::InterlockingRoute& r = route.interlocking[index];
    if (!set) {
        if (!centre_->routeSet(index)) return {};
        if (r.entry) dispatch(*r.entry, DispatchOrder::None);
        centre_->markRoute(index, false);
        return std::format("진로 {} 해정", r.name);
    }
    if (centre_->routeSet(index)) return std::format("진로 {} 이미 설정", r.name);
    for (const std::size_t c : r.conflicts)
        if (centre_->routeSet(c)) return std::format("진로 {}: 경합 진로 {} 설정 중", r.name, route.interlocking[c].name);
    for (const auto& [k, reverse] : r.switches)
        if (k < sim.switchPositions.size() && bool(sim.switchPositions[k]) != reverse && sim.switchLocked(k))
            return std::format("진로 {}: 전철기 쇄정 (열차 점유)", r.name);
    for (const auto& [line, a, b] : r.path) {
        bool occupied = false;
        sim.forEachTrain([&](const TrainSim& t, auto&&, bool) { occupied = occupied || sim.occupiesLine(t, line, a, b); });
        if (occupied) return std::format("진로 {}: 진로 위 선로 점유", r.name);
    }
    for (const auto& [k, reverse] : r.switches) {
        if (k >= sim.switchPositions.size() || bool(sim.switchPositions[k]) == reverse) continue;
        if (!sim.setSwitch(k, reverse)) return std::format("진로 {}: 전철기 {} 전환 실패", r.name, route.network.switches[k].name);
        if (session) session->sendSwitch(u32(k), reverse);
    }
    if (r.entry) dispatch(*r.entry, DispatchOrder::Proceed);
    centre_->markRoute(index, true);
    return std::format("진로 {} 설정", r.name);
}

std::string ControlDesk::update(Simulation& sim, net::SessionClient* session, double dt, const std::string& playerTrainNumber) {
    centre_->update(sim, dt, playerTrainNumber);
    std::string message;
    const bool allowed = !session || session->role() == net::Role::Dispatcher;
    for (const ctc::Action& a : centre_->actions) {
        if (!allowed) {
            message = "관제 권한 없음 (관제사로 접속해야 합니다)";
            break;
        }
        auto dispatch = [&](std::size_t section, DispatchOrder o) {
            if (session) session->sendDispatch(u32(section), o, std::nullopt);
            else sim.dispatch(section, o, std::nullopt);
        };
        if (a.kind == ctc::Action::Kind::Dispatch) {
            if (session) session->sendDispatch(u32(a.index), a.order, a.speedLimit);
            else sim.dispatch(a.index, a.order, a.speedLimit);
        } else if (a.kind == ctc::Action::Kind::Route) {
            message = interlock(sim, a.index, !a.reverse, session, dispatch);
        } else if (const auto by = centre_->switchLockedBy(a.index)) {
            message = std::format("전철기 쇄정 중 (진로 {})", sim.route.interlocking[*by].name);
        } else if (sim.setSwitch(a.index, a.reverse)) {
            if (session) session->sendSwitch(u32(a.index), a.reverse);
        } else {
            message = "전철기 쇄정 중 (열차 점유)";
        }
    }
    centre_->actions.clear();
    if (!message.empty()) log::info("CTC: {}", message);
    return message;
}

} // namespace ots
