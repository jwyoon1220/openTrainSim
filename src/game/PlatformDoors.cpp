#include "game/PlatformDoors.hpp"

#include "audio/SoundManager.hpp"
#include "route/ExternalAssets.hpp"
#include "util/Paths.hpp"
#include "sim/World.hpp"
#include "world/WorldFollower.hpp"
#include "world/WorldRun.hpp"

#include <algorithm>

namespace ots {

namespace {
// The screen-door platforms a train stands beside on the world's railway: their openings (from
// its doors) into `opening`, and which of its sides has screen doors (left, right).
std::array<bool, 2> besideWorld(const TrainSim& t, const world::WorldFollower& f, const rail::RailSnapshot& s, std::vector<double>& opening) {
    std::array<bool, 2> psd{};
    if (t.length() <= 0.0) return psd;
    // the train's points (every 5 m, rear to front) on the edges they lie on
    std::vector<rail::DirectedTrackPosition> pts;
    for (double x = t.rear(); x <= t.front + 1e-6; x += std::max(1.0, std::min(5.0, t.length() / 4.0))) pts.push_back(f.at(x));
    for (std::size_t i = 0; i < s.platforms.size(); ++i) {
        const rail::PlatformDef& pf = s.platforms[i];
        if (!pf.screenDoors) continue;
        int along = 0, facing = 0; // points alongside; their side towards the platform (+ right)
        for (const rail::DirectedTrackPosition& p : pts)
            if (p.at.edge == pf.edge && p.at.offset >= pf.from && p.at.offset <= pf.to) ++along, facing = p.dir == rail::Direction::Forward ? 1 : -1;
        if (along == 0) continue;
        const double left = t.leftDoors, right = t.rightDoors;
        if (pf.side == 0) {
            opening[i] = std::max({opening[i], left, right}), psd = {true, true};
        } else {
            const int side = pf.side * facing; // the train's side the platform is on
            opening[i] = std::max(opening[i], side > 0 ? right : left);
            psd[side > 0 ? 1 : 0] = true;
        }
    }
    return psd;
}
} // namespace

void PlatformDoors::update(const Simulation& sim, const world::WorldRun* world, SoundManager& sound, bool playerCommuter) {
    const TrainSim& t = *sim.train;
    // the doors' sounds: the world's operator's recordings (world.json "operator.screenDoors"),
    // else the game's own (a door motor, a two-tone chime)
    auto pick = [](const std::filesystem::path& given, std::string_view fallback) {
        return !given.empty() && fileExists(given) ? given : assets::sound(fallback);
    };
    const content::OperatorRules none;
    const content::OperatorRules& r = world ? world->config.rules : none;
    const std::filesystem::path openFile = pick(r.screenDoorOpen, "psd-open"), closeFile = pick(r.screenDoorClose, "psd-close"),
                                chimeFile = pick(r.screenDoorChime, "psd-chime");
    // 전철 출입문 닫힘 안내 (the operator's recording only; none: no announcement)
    const std::filesystem::path doorChime = !r.doorChime.empty() && fileExists(r.doorChime) ? r.doorChime : std::filesystem::path();
    // a train told to close a side's doors (left or right was open, now is not)
    auto closing = [](const std::array<bool, 2>& now, const std::array<bool, 2>& last) { return (last[0] && !now[0]) || (last[1] && !now[1]); };
    std::array<bool, 2> psd{}; // screen doors beside the player's train: left, right
    if (world) {
        const rail::RailSnapshot& s = *world->snapshot;
        opening_.assign(s.platforms.size(), 0.0);
        if (world->player && sim.playerOnTrack()) psd = besideWorld(t, *world->player, s, opening_);
        // the AI trains' doors open the screen doors too, with their sounds at the train's cars
        aiDoors_.resize(sim.traffic.size());
        for (std::size_t k = 0; k < sim.traffic.size(); ++k) {
            const TrafficTrain& tt = sim.traffic[k];
            const auto* f = tt.active() && tt.train().follower() ? dynamic_cast<const world::WorldFollower*>(tt.train().follower()) : nullptr;
            if (!f) {
                aiDoors_[k] = {};
                continue;
            }
            const TrainSim& at = tt.train();
            const std::array<bool, 2> side = besideWorld(at, *f, s, opening_);
            const std::array<bool, 2> target{at.leftDoorsTarget, at.rightDoorsTarget};
            const bool announce = tt.options().commuter && !doorChime.empty() && !at.cars.empty() && closing(target, aiDoors_[k]);
            if (announce) // inside its cars, heard on the platform through the open doors
                for (const CarPose& car : at.cars) sound.playAt(doorChime, car.position + car.Y * 2.0, 1.0, 25.0);
            for (int j = 0; j < 2; ++j) {
                if (target[std::size_t(j)] == aiDoors_[k][std::size_t(j)] || !side[std::size_t(j)] || at.cars.empty()) continue;
                const std::size_t n = at.cars.size();
                for (const std::size_t c : {std::size_t(0), n / 2, n - 1}) {
                    const CarPose& car = at.cars[c];
                    const glm::dvec3 p = car.position + car.X * (j == 0 ? -2.2 : 2.2);
                    if (target[std::size_t(j)]) {
                        sound.playAt(openFile, p + car.Y * 1.3, 0.8, 6.0);
                    } else {
                        if (!announce) sound.playAt(chimeFile, p + car.Y * 2.3, 0.5, 8.0);
                        sound.playAt(closeFile, p + car.Y * 1.3, 0.8, 6.0);
                    }
                }
            }
            aiDoors_[k] = target;
        }
    } else {
        const double front = t.routePosition(t.front);
        for (const Station& st : sim.route.stations)
            if (st.screenDoors && front >= st.platformFrom && front <= st.platformTo + 5.0) {
                if (st.doors <= 0) psd[0] = true;
                if (st.doors >= 0) psd[1] = true;
            }
    }
    // the sounds: when the train's doors on a side with screen doors are told to open or close,
    // at a few cars along the train (its ends and middle), on the platform side
    const std::array<bool, 2> target{t.leftDoorsTarget, t.rightDoorsTarget};
    const bool announce = world && playerCommuter && !doorChime.empty() && closing(target, target_);
    if (announce) // the train's own announcement, in every car
        for (int c = 0; c < int(t.cars.size()); ++c) sound.playOnCar(doorChime, c, {0.0, 2.0, 0.0}, 1.0, 0.8, 10.0);
    for (int k = 0; k < 2; ++k) {
        if (target[std::size_t(k)] == target_[std::size_t(k)] || !psd[std::size_t(k)]) continue;
        const bool opening = target[std::size_t(k)];
        const double x = k == 0 ? -2.2 : 2.2;
        const int cars = int(t.cars.size());
        std::vector<int> at{0};
        if (cars > 2) at.push_back(cars / 2);
        if (cars > 1) at.push_back(cars - 1);
        for (const int car : at) {
            if (opening) {
                sound.playOnCar(openFile, car, {x, 1.3, 0.0}, 1.0, 0.8, 6.0);
            } else {
                if (!announce) sound.playOnCar(chimeFile, car, {x, 2.3, 0.0}, 1.0, 0.5, 8.0);
                sound.playOnCar(closeFile, car, {x, 1.3, 0.0}, 1.0, 0.8, 6.0);
            }
        }
    }
    target_ = target;
}

} // namespace ots
