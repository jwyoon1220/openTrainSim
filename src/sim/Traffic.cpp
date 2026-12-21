#include "sim/Traffic.hpp"
#include <map>

#include "phx/core/Log.hpp"
#include "sim/World.hpp"
#include "util/JSON.hpp"
#include "util/Paths.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <functional>
#include <cmath>
#include <cstdlib>
#include <format>

namespace ots {
namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kStopped = 0.05; // m/s

// Braking curves to targets ahead: the highest speed now from which the train can still
// slow to `vEnd` within `dist`, and the deceleration the tightest one needs right now.
class BrakingCurves {
public:
    BrakingCurves(double speed, double comfortable) : v_(speed), b_(comfortable) {}
    double operator()(double vEnd, double dist) {
        if (v_ > vEnd) needed_ = std::max(needed_, (v_ * v_ - vEnd * vEnd) / (2.0 * std::max(0.5, dist)));
        return std::sqrt(vEnd * vEnd + 2.0 * b_ * std::max(0.0, dist));
    }
    [[nodiscard]] double needed() const { return needed_; }
    [[nodiscard]] double horizon() const { return v_ * v_ / (2.0 * b_) + 400.0; } // nothing farther matters yet

private:
    double v_, b_, needed_ = 0.0;
};

double signalSpeed(const Route& route, int aspect) {
    return aspect >= 0 && std::size_t(aspect) < route.signalSpeeds.size() ? route.signalSpeeds[std::size_t(aspect)] : kInf;
}

} // namespace

TrafficTrain::TrafficTrain(const TrainDef& def, const Route& route, TrafficOptions options)
    : options_(std::move(options)), route_(route), train_(std::make_unique<TrainSim>(def, route)), progress_(route.stations.size()),
      dir_(options_.direction < 0 ? -1 : 1) {
    // (the world runtime's railway has no route stations: its driver keeps the timetable)
    if (options_.timetable.empty() || route.stations.empty()) return;
    // the timetable's stations on the running line (rail 0's stations: by name, address or shown name)
    timed_.resize(route.stations.size());
    for (const TimedStop& ts : options_.timetable) {
        std::optional<std::size_t> found;
        for (std::size_t i = 0; i < route.stations.size() && !found; ++i) {
            const Station& st = route.stations[i];
            if (st.line == 0 && (st.name == ts.station || st.address == ts.station || st.shownName() == ts.station)) found = i;
        }
        if (!found) {
            phx::log::warn("Traffic {}: no station '{}' on the line (runs through)", options_.name, ts.station);
            continue;
        }
        timed_[*found] = ts;
        // in travel order: the first and last stop
        if (!startStation_ || (dir_ > 0 ? *found < *startStation_ : *found > *startStation_)) startStation_ = found;
        if (!lastStop_ || (dir_ > 0 ? *found > *lastStop_ : *found < *lastStop_)) lastStop_ = found;
    }
}

bool TrafficTrain::stopsAt(std::size_t station) const {
    if (!timed_.empty()) return timed_[station].has_value();
    return options_.stops && route_.stations[station].stopsHere();
}

double TrafficTrain::stopPosition(std::size_t station) const {
    // where the leading end stops: running up, the station's stop point; running down, the
    // other end of the same stretch of platform (the train stands where an up train would)
    const double up = route_.stations[station].stopPosition(int(train_->cars.size()));
    return dir_ > 0 ? up : up - train_->length();
}

// How long before the start a timetabled train may have left and still be there (it is run
// forward from its departure to now: the game's start waits for it).
constexpr double kTimetableWarmUp = 90.0 * 60.0;

double TrafficTrain::schedule(double clock, std::optional<std::size_t> playerStation) {
    if (!timed_.empty()) { // a timetabled train: from its first stop at its departure
        if (!startStation_ || !lastStop_) {
            state_ = State::Done;
            return clock;
        }
        // a down train needs one down line from its first stop to its last (the line it runs: a
        // native route's down track; a compiled world's drive splits its down line where tracks
        // interleave in the big stations — world mode runs those, docs/traffic.md "운행시간표")
        if (dir_ < 0) {
            const double hi = stopPosition(*startStation_) + train_->length(), lo = stopPosition(*lastStop_) - 50.0;
            const bool covered = std::ranges::any_of(route_.signalLines, [&](const SignalLine& l) { return l.dir < 0 && l.s0 <= lo && hi <= l.s1; });
            if (!covered) {
                phx::log::warn("Traffic {}: no down line runs from {} to {} (left out; world mode runs it)", options_.name, route_.stations[*startStation_].shownName(),
                               route_.stations[*lastStop_].shownName());
                state_ = State::Done;
                return clock;
            }
        }
        const TimedStop& first = *timed_[*startStation_];
        const TimedStop& last = *timed_[*lastStop_];
        const double leaves = first.departure.value_or(first.arrival.value_or(clock));
        const double ends = last.arrival.value_or(last.departure.value_or(leaves));
        timeOffset_ = 0.0;
        // its run ended before the game starts, or it left longer ago than the warm-up runs (a
        // timetable is many trains: running them all for hours took minutes): not on the railway now
        if (ends < clock - 60.0 || leaves < clock - kTimetableWarmUp) {
            state_ = State::Done;
            return clock;
        }
        spawnTime_ = leaves - std::max(options_.dwell.value_or(60.0), 30.0);
        return spawnTime_;
    }
    if (!options_.timetable.empty()) { // a world train's timetable: not there at all once its run ended
        const TimedStop& last = options_.timetable.back();
        const auto leaves = options_.timetable.front().departure;
        if (const auto ends = last.arrival ? last.arrival : last.departure; (ends && *ends < clock - 60.0) || (leaves && *leaves < clock - kTimetableWarmUp)) {
            state_ = State::Done;
            return clock;
        }
    }
    startStation_ = options_.station && *options_.station < route_.stations.size() ? options_.station : playerStation;
    if (dir_ < 0 && !options_.station && !route_.stations.empty()) startStation_ = route_.stations.size() - 1; // down trains start at the far end
    if (options_.startAt) startStation_.reset(); // (a flying start: at a track position, not a station)
    const Station* st = startStation_ ? &route_.stations[*startStation_] : nullptr;
    const double dwell = options_.dwell.value_or(st ? st->stopDuration : 30.0);
    if (options_.departure) {
        timeOffset_ = st && st->departure && dir_ > 0 ? *st->departure - *options_.departure : 0.0;
        spawnTime_ = *options_.departure - std::max(dwell, 30.0);
    } else {
        timeOffset_ = options_.interval;
        spawnTime_ = clock - options_.interval;
    }
    spawnTime_ = std::max(spawnTime_, clock - 4.0 * 3600.0); // bounded warm-up
    return spawnTime_;
}

double TrafficTrain::spawnFront() const {
    // the high end (front) where it appears: up trains with their front at the stop, down trains
    // with their leading (low) end at theirs; without a station at the route's start or end
    const double len = train_->length();
    if (options_.startAt) return dir_ > 0 ? *options_.startAt : *options_.startAt + len;
    if (!startStation_) return dir_ > 0 ? len + 1.0 : route_.endPosition() - 61.0;
    return dir_ > 0 ? std::max(len + 1.0, stopPosition(*startStation_)) : std::min(route_.endPosition() - 61.0, stopPosition(*startStation_) + len);
}

void TrafficTrain::resumeWorld(double speed) {
    spawn(0.0);
    train_->speed = speed;
    if (speed > 0.1) train_->brakeNotch = 0;
}

void TrafficTrain::spawn(double clock) {
    if (worldFollower_) { // on the world's railway: its driver has put the follower's start
        train_->useFollower(worldFollower_);
        train_->placeAt(0.0);
        train_->heading = 1, train_->reverser = 1;
        hold();
        state_ = State::Running;
        return;
    }
    // a down train on a double track runs on its down line (where one covers its start)
    line_ = 0;
    const double front = spawnFront();
    if (dir_ < 0)
        for (std::size_t li = 1; li < route_.signalLines.size(); ++li) {
            const SignalLine& l = route_.signalLines[li];
            if (l.dir < 0 && l.s0 <= front - train_->length() && front <= l.s1 && l.s1 - l.s0 > 1000.0) {
                line_ = li;
                break;
            }
        }
    train_->placeAt(front, line_ ? route_.signalLines[line_].offsetAt(front) : 0.0);
    train_->heading = dir_; // a down train is driven from its low end
    train_->reverser = 1;
    hold();
    state_ = State::Running;
    section_.reset();
    if (options_.startAt && options_.startSpeed > 0.0) { // a flying start: running already
        train_->speed = options_.startSpeed * dir_;
        train_->powerNotch = 0, train_->brakeNotch = 0;
        target_ = options_.startSpeed;
    }
    if (!startStation_) return;
    const std::size_t start = *startStation_;
    for (std::size_t i = 0; i < route_.stations.size(); ++i)
        if (dir_ > 0 ? i < start : i > start) progress_[i].passed = true;
    progress_[start].arrived = true;
    progress_[start].arrivalTime = clock;
    const Station& s = route_.stations[start];
    double departAt = options_.departure.value_or(clock + options_.dwell.value_or(s.stopDuration));
    if (s.departure && !options_.departure && dir_ > 0) departAt = std::max(departAt, *s.departure - timeOffset_);
    if (!timed_.empty() && timed_[start]) departAt = timed_[start]->departure.value_or(clock + options_.dwell.value_or(30.0));
    stop_ = Stop{start, departAt};
}

void TrafficTrain::postpone(double clock) {
    state_ = State::Waiting;
    spawnTime_ = clock;
    stop_.reset();
    std::ranges::fill(progress_, StationProgress{});
}

void TrafficTrain::hold() {
    target_ = 0.0;
    train_->powerNotch = 0;
    train_->brakeNotch = train_->maxBrake();
}

double TrafficTrain::departureAt(std::size_t station, double arrival) const {
    const Station& s = route_.stations[station];
    if (!timed_.empty() && timed_[station]) { // not before the timetable's departure (late: the shortest stop)
        const TimedStop& t = *timed_[station];
        const double earliest = arrival + options_.dwell.value_or(std::min(s.stopDuration, 30.0));
        return t.departure ? std::max(earliest, *t.departure) : earliest;
    }
    const double earliest = arrival + options_.dwell.value_or(s.stopDuration);
    // the station times are the up timetable's: a down train keeps its stops only
    return s.departure && dir_ > 0 ? std::max(earliest, *s.departure - timeOffset_) : earliest;
}

void TrafficTrain::trackSignalSpeed(const Simulation& sim, std::optional<std::size_t> section) {
    if (section_ != section) {
        if (section_ && section && *section > *section_) signalSpeed_ = aheadSignalSpeed_; // passed the signal (sections run in travel order)
        section_ = section;
    }
    const auto [first, end] = route_.lineSections(line_, dir_);
    const std::size_t next = section ? *section + 1 : first;
    if (next < end) aheadSignalSpeed_ = signalSpeed(route_, sim.sections[next].currentAspect);
}

void TrafficTrain::serveStop(const Simulation& sim) {
    hold();
    const Station& s = route_.stations[stop_->station];
    StationProgress& p = progress_[stop_->station];
    constexpr double kDoorTime = 5.0; // doors close this long before departure
    if (!p.doorsOpened && options_.doors && sim.time < stop_->departAt - kDoorTime) {
        train_->leftDoorsTarget = s.doors <= 0;
        train_->rightDoorsTarget = s.doors >= 0;
        p.doorsOpened = true;
    }
    if (sim.time >= stop_->departAt - kDoorTime) train_->leftDoorsTarget = train_->rightDoorsTarget = false;
    if (sim.time < stop_->departAt || !train_->doorsClosed()) return;
    if (sim.lineOf(*train_) != line_ && !sim.mayLeaveSiding(*train_)) return; // on a side track: the main line must be clear first
    const bool terminal = !timed_.empty() ? stop_->station == lastStop_ : (dir_ > 0 ? s.terminal || stop_->station + 1 == route_.stations.size() : stop_->station == 0);
    if (terminal) {
        state_ = State::Done; // leaves the route at its terminal
        return;
    }
    p.departed = true;
    stop_.reset();
}

std::optional<std::size_t> TrafficTrain::nextStop(const Simulation&) {
    const std::size_t n = route_.stations.size();
    for (std::size_t k = 0; k < n; ++k) {
        const std::size_t i = dir_ > 0 ? k : n - 1 - k; // in travel order
        StationProgress& p = progress_[i];
        if (p.passed || p.departed) continue;
        const Station& s = route_.stations[i];
        const StopPoint* sp = s.stopFor(int(train_->cars.size()));
        const double d = (stopPosition(i) - train_->lead()) * dir_, forward = sp ? sp->forward : 5.0;
        const bool stopsHere = stopsAt(i);
        if (!stopsHere) {
            // runs through: a station's departure hold (its starting signal kept at danger until
            // the train coming may leave) is not for this train
            p.departed = true;
            continue;
        }
        if (d < -forward - (stopsHere ? 10.0 : 0.0)) {
            p.passed = true; // behind us (passed through, or overran and never stopped)
            continue;
        }
        if (stopsHere) return i;
    }
    return std::nullopt;
}

bool TrafficTrain::tryArrive(const Simulation& sim, std::size_t station) {
    const Station& s = route_.stations[station];
    const StopPoint* sp = s.stopFor(int(train_->cars.size()));
    const double d = (stopPosition(station) - train_->lead()) * dir_;
    const double backward = sp ? sp->backward : 5.0, forward = sp ? sp->forward : 5.0;
    // stopped short enough of the stop point; a small overrun still counts
    if (std::abs(train_->speed) >= kStopped || d > std::min(backward, 2.0) || d < -forward - 10.0) return false;
    StationProgress& p = progress_[station];
    p.arrived = true;
    p.arrivalTime = sim.time;
    p.stopError = -d;
    stop_ = Stop{station, departureAt(station, sim.time)};
    hold();
    return true;
}

std::string orderText(const TrainOrder& o) {
    std::string t;
    switch (o.kind) {
    case TrainOrder::Kind::Stop: t = "정지"; break;
    case TrainOrder::Kind::Hold: t = "출발 보류"; break;
    case TrainOrder::Kind::Proceed: t = "출발 허가"; break;
    case TrainOrder::Kind::None: break;
    }
    if (o.speedLimit) t += std::format("{}서행 {:.0f}", t.empty() ? "" : " · ", *o.speedLimit * 3.6);
    return t;
}

void TrafficTrain::drive(const Simulation& sim) {
    // the dispatcher's order first: stop at once, stay standing, or leave the stop now
    if (order.kind == TrainOrder::Kind::Stop || (order.kind == TrainOrder::Kind::Hold && std::abs(train_->speed) < 0.1)) {
        train_->reverser = 1, train_->emergency = false, train_->powerNotch = 0, train_->brakeNotch = train_->maxBrake();
        target_ = 0.0;
        return;
    }
    if (order.kind == TrainOrder::Kind::Proceed && !worldDriver_) {
        if (stop_) stop_->departAt = std::min(stop_->departAt, sim.time + 6.0); // doors close, then away
        order.kind = TrainOrder::Kind::None;
    }
    if (worldDriver_) return worldDriver_(*this, sim);
    TrainSim& tr = *train_;
    const int d = dir_;
    const double lead = tr.lead();
    auto ahead = [&](double s) { return (s - lead) * d; }; // distance ahead along its way
    const auto section = route_.sectionAt(lead, line_, d);
    trackSignalSpeed(sim, section);
    if (stop_) {
        serveStop(sim);
        return;
    }
    const auto next = nextStop(sim);
    if (next) {
        const double dist = ahead(stopPosition(*next));
        approach = Approach{route_.stations[*next].name, dist, dist < 1500.0 ? tr.trackPose(stopPosition(*next)).position : glm::dvec3(0.0)};
    } else {
        approach.reset();
    }
    if (next && tryArrive(sim, *next)) return;
    const double exitAt = line_ ? (d > 0 ? route_.signalLines[line_].s1 - 60.0 : route_.signalLines[line_].s0 + 60.0) // where it leaves the route
                                : (d > 0 ? route_.endPosition() - 60.0 : 60.0);
    if (ahead(exitAt) <= 0.0 && std::abs(tr.speed) < 0.1) {
        state_ = State::Done;
        return;
    }

    // target speed: limits where the train is, and braking curves to everything ahead
    const double comfortable = std::max(0.25, 0.55 * tr.def().spec.deceleration);
    BrakingCurves curve(std::abs(tr.speed), comfortable);
    double target = std::min({options_.maxSpeed, route_.speedLimitAt(tr.front), route_.speedLimitAt(tr.rear()), signalSpeed_});
    const double horizon = curve.horizon();
    for (const SpeedLimit& l : route_.limits) {
        const double a = ahead(l.trackPos);
        if (a <= 0.0 || a > horizon) continue;
        // the limit beyond that point in its direction: up, the new one; down, the one before it
        const double v = d > 0 ? l.speed : route_.speedLimitAt(l.trackPos - 1e-6);
        target = std::min(target, curve(v, a - 5.0));
    }
    const auto [first, end] = route_.lineSections(line_, d);
    for (std::size_t i = section ? *section + 1 : first; i < end; ++i) {
        const Section& sec = sim.sections[i];
        const double a = ahead(sec.trackPos);
        if (a > horizon) break;
        if (sec.aspects.empty() || a < 0.0) continue;
        if (sec.currentAspect == 0) {
            target = std::min(target, curve(0.0, a - 8.0)); // stop in front of a red signal
            break;
        }
        if (sec.currentAspect > 0) target = std::min(target, curve(signalSpeed(route_, sec.currentAspect), a));
    }
    target = std::min(target, tr.trackSpeedLimit());
    for (const auto& [dist, v] : sim.trackLimitsAhead(tr, horizon)) target = std::min(target, curve(v, dist - 5.0)); // turnouts as set
    if (next) target = std::min(target, curve(0.0, ahead(stopPosition(*next)) - 0.5));
    target = std::min(target, curve(0.0, ahead(exitAt)));
    // single track: not into the stretch to the next passing place while trains of the other
    // way hold it (Simulation::stretchHold); it waits at the stretch's end instead
    if (const auto hold = sim.stretchHold(*this)) target = std::min(target, curve(0.0, ahead(*hold)));
    const std::size_t line = sim.lineOf(tr);
    // standing on a side track (waiting there without a stop): out only once the main is clear
    if (line != line_ && std::abs(tr.speed) < 0.1 && !sim.mayLeaveSiding(tr)) target = 0.0;
    sim.forEachTrain([&](const TrainSim& other, auto&&, bool) { // never run into another train, signals or not
        if (&other == &tr) return;
        const auto [lo, hi] = other.routeExtent(); // rail 0's track positions (the player may have come round another line)
        const double gap = d > 0 ? lo - lead : lead - hi; // from our leading end to its near end
        const double far = d > 0 ? hi - lead : lead - lo; // … to its far end
        // behind us (all of it short of our leading end: one standing beside us on a side track,
        // its rear still over the turnout, held a train at 전의 for good), or too far to matter
        if (far <= 0.0 || gap < -tr.length() || gap > horizon) return;
        // one on another track (a train waiting on a side track, the main beside it) is no obstacle
        if (sim.occupiesLine(other, line, std::min(lo, hi), std::max(lo, hi))) target = std::min(target, curve(0.0, gap - 30.0));
    });

    static const bool trace = std::getenv("OTS_TRAFFIC_TRACE") != nullptr;
    if (trace && std::abs(tr.speed) < 0.1 && std::fmod(sim.time, 20.0) < 0.05)
        phx::log::info("traffic {} stopped at {:.0f} m: vt {:.1f} km/h, limit {:.0f}, sig {:.0f}, next stop {} ({:.0f} m)", name(), lead, target * 3.6,
                       route_.speedLimitAt(lead) * 3.6, signalSpeed_ * 3.6, next ? int(*next) : -1, next ? ahead(stopPosition(*next)) : 0.0);
    if (order.speedLimit) target = std::min(target, *order.speedLimit); // 서행
    setHandles(target, curve.needed(), comfortable);
    target_ = target < 0.3 && std::abs(tr.speed) < 0.5 ? 0.0 : target;
}

void TrafficTrain::setHandles(double target, double needed, double comfortable) {
    TrainSim& tr = *train_;
    tr.reverser = 1;
    tr.emergency = false;
    const double err = std::abs(tr.speed) - target;
    // brake on the speed error, and early enough for what is ahead (handles and the brake
    // cylinder lag behind): the notch that gives the needed deceleration, with margin
    int brake = err > 0.3 ? int(std::ceil(std::min(1.0, (err - 0.3) / 2.0) * tr.maxBrake())) : 0;
    if (needed > 0.8 * comfortable)
        brake = std::max(brake, int(std::ceil(std::min(1.0, 1.25 * needed / std::max(0.1, tr.def().spec.deceleration)) * tr.maxBrake())));
    if (target < 0.3 && tr.speed < 0.5) {
        hold();
    } else if (brake > 0) {
        tr.powerNotch = 0;
        tr.brakeNotch = std::clamp(brake, 1, tr.maxBrake());
    } else if (err < -1.0) {
        tr.brakeNotch = 0;
        tr.powerNotch = std::clamp(int(std::ceil(std::min(1.0, (-err - 1.0) / 3.0) * tr.maxPower())), 1, tr.maxPower());
    } else {
        tr.powerNotch = tr.brakeNotch = 0; // coast
    }
}

// ------------------------------------------------------------------ traffic.json
std::optional<double> parseClock(std::string_view s) {
    auto number = [](std::string_view t) -> std::optional<int> {
        int v = 0;
        const auto [end, ec] = std::from_chars(t.data(), t.data() + t.size(), v);
        return ec == std::errc() && end == t.data() + t.size() ? std::optional(v) : std::nullopt;
    };
    if (s.find(':') != std::string_view::npos) {
        std::array<int, 3> parts{};
        std::size_t n = 0;
        for (std::size_t start = 0; start <= s.size() && n < 3; ++n) {
            const std::size_t end = std::min(s.find(':', start), s.size());
            const auto v = number(s.substr(start, end - start));
            if (!v) return std::nullopt;
            parts[n] = *v;
            start = end + 1;
        }
        return n >= 2 ? std::optional(parts[0] * 3600.0 + parts[1] * 60.0 + parts[2]) : std::nullopt;
    }
    const std::size_t dot = s.find('.');
    if (dot == std::string_view::npos) return std::nullopt;
    std::string frac(s.substr(dot + 1));
    frac.resize(4, '0');
    const auto h = number(s.substr(0, dot)), m = number(std::string_view(frac).substr(0, 2)), sec = number(std::string_view(frac).substr(2, 2));
    if (!h || !m || !sec) return std::nullopt;
    return *h * 3600.0 + *m * 60.0 + *sec;
}

namespace {


Expected<TrafficEntry> parseEntry(const std::filesystem::path& file, const JSON& j, std::size_t index) {
    TrafficEntry e;
    if (const std::string folder = j.str("train"); !folder.empty()) {
        e.trainFolder = resolvePath(file.parent_path(), folder);
        if (e.trainFolder.empty()) return Unexpected("train folder not found: " + folder);
    }
    TrafficOptions& o = e.options;
    o.name = j.str("name", std::format("traffic {}", index + 1));
    o.interval = j.num("interval", 0.0);
    if (j["departure"].isString()) {
        o.departure = parseClock(j["departure"].string());
        if (!o.departure) return Unexpected(std::format("bad departure time '{}'", j["departure"].string()));
    }
    if (j["at"].isNumber()) o.startAt = j.num("at", 0.0), o.startSpeed = std::max(0.0, j.num("speed", 0.0)) / 3.6;
    if (!o.departure && o.interval == 0.0) return Unexpected("needs \"interval\" (s) or \"departure\" (HH:MM:SS)");
    if (j["station"].isNumber() && j["station"].number() >= 0) o.station = std::size_t(j["station"].number());
    if (j.has("maxSpeed")) o.maxSpeed = j.num("maxSpeed", 0.0) / 3.6;
    o.stops = j.flag("stops", true);
    o.direction = j.str("direction", "up") == "down" ? -1 : 1;
    o.from = j.str("from"), o.to = j.str("to");
    if (j["dwell"].isNumber() && j["dwell"].number() >= 0) o.dwell = j["dwell"].number();
    for (const JSON& s : j["sidings"].items())
        if (s.isString()) o.sidings.push_back(s.string());
    return e;
}

} // namespace

std::filesystem::path findTrafficFile(const std::filesystem::path& routeFile) {
    std::string base = routeFile.stem().string();
    if (base.ends_with(".route") || base.ends_with(".world")) base.resize(base.size() - 6); // "<name>.route.json", "<name>.world.json" → <name>.traffic.json
    return resolvePath(routeFile.parent_path(), base + ".traffic.json");
}

namespace {

// A vehicle type of the timetable: its train folder (the first of the candidates that exists;
// none: the player's train), top speed and least stop.
struct Vehicle {
    std::string name;                         // shown name ("전동차"; empty: its key)
    std::filesystem::path folder;
    // trains mixed in ("mix": the ones there): each run takes one of them by its name, so not
    // every run of a line is the same train (empty: `folder`)
    std::vector<std::filesystem::path> mix;
    double maxSpeed = std::numeric_limits<double>::infinity(); // m/s
    std::optional<double> dwell;
    bool doors = true;
    bool commuter = false; // 전철 (TrafficOptions::commuter)
};

Expected<Vehicle> parseVehicle(const std::filesystem::path& file, const JSON& j) {
    Vehicle v;
    std::vector<std::string> candidates;
    if (j["train"].isString()) candidates.push_back(j["train"].string());
    for (const JSON& c : j["train"].items())
        if (c.isString()) candidates.push_back(c.string());
    for (const std::string& c : candidates)
        if (const auto p = resolvePath(file.parent_path(), c); !p.empty()) {
            v.folder = p;
            break;
        }
    for (const JSON& c : j["mix"].items())
        if (c.isString())
            if (const auto p = resolvePath(file.parent_path(), c.string()); !p.empty()) v.mix.push_back(p);
    if (!candidates.empty() && v.folder.empty() && v.mix.empty()) return Unexpected("none of its train folders is there: " + candidates.front());
    v.name = j.str("name");
    if (j.has("maxSpeed")) v.maxSpeed = j.num("maxSpeed", 0.0) / 3.6;
    if (j["dwell"].isNumber()) v.dwell = j["dwell"].number();
    v.doors = j.flag("doors", true);
    v.commuter = j.flag("commuter", false);
    return v;
}

Expected<std::optional<double>> clockOrNull(const JSON& j, std::string_view what) {
    if (j.isNull() || (j.isString() && j.string().empty())) return std::optional<double>{};
    if (!j.isString()) return Unexpected(std::format("{}: a time \"HH:MM[:SS]\" or null", what));
    const auto t = parseClock(j.string());
    if (!t) return Unexpected(std::format("{}: bad time '{}'", what, j.string()));
    return std::optional<double>(*t);
}

// A kind of service (운행 종류, "types"): its name ("1호선 인천급행"), vehicle and direction
// (default up); its stopping pattern comes from the stations ("stations": each station lists the
// kinds that stop there), in its direction; the times at its stops are minutes after leaving the
// first (none: it keeps only its stops, no times between).
struct ServiceType {
    std::string name; // shown name ("1호선 급행"; empty: its key)
    std::string vehicle, approach;
    int direction = 1;
    struct Stop {
        std::string station;
        std::optional<double> arrival, departure; // seconds after leaving the first stop
        std::string platform, platformDown;       // world mode: the platform it stops at (its number), up / down
        bool siding = false;                      // takes the side track there (대피)
        bool pass = false;                        // runs through it (on `track`), not a stop
        std::string track, trackDown;             // world mode: the station track it runs through on, up / down
    };
    std::vector<Stop> stops;
    std::optional<double> maxSpeed, dwell;
};

// "+H:MM" / "H:MM" or a number (minutes) → seconds; null / absent → none
Expected<std::optional<double>> offsetOrNull(const JSON& j, std::string_view what) {
    if (j.isNull()) return std::optional<double>{};
    if (j.isNumber()) return std::optional<double>(j.number() * 60.0);
    if (j.isString()) {
        std::string t = j.string();
        if (t.starts_with('+')) t.erase(0, 1);
        if (const auto c = parseClock(t)) return std::optional<double>(*c);
    }
    return Unexpected(std::format("{}: minutes after leaving the first stop (a number, or \"+H:MM\")", what));
}

Expected<ServiceType> parseType(const JSON& j, const std::map<std::string, Vehicle>& vehicles) {
    ServiceType t;
    t.vehicle = j.str("vehicle");
    t.name = j.str("name");
    t.approach = j.str("approach");
    if (!t.vehicle.empty() && !vehicles.contains(t.vehicle)) return Unexpected(std::format("no vehicle '{}' in \"vehicles\"", t.vehicle));
    t.direction = j.str("direction", "up") == "down" ? -1 : 1;
    if (j.has("maxSpeed")) t.maxSpeed = j.num("maxSpeed", 0.0) / 3.6;
    if (j["dwell"].isNumber()) t.dwell = j["dwell"].number();
    if (j.has("stops")) return Unexpected("\"stops\" moved to the stations: list this kind under each station it stops at in \"stations\"");
    return t;
}

// A stop's platform: its number in the station (platforms.json "number"), an id ("p3"), or
// { "up": n, "down": m } (each way its own; one left out: the nearest that way)
Expected<void> platformOf(const JSON& j, const std::string& where, std::string& up, std::string& down) {
    auto one = [&](const JSON& v, std::string& out) -> Expected<void> {
        if (v.isNull()) return {};
        if (v.isNumber() && v.number() >= 1) out = std::to_string(int(v.number()));
        else if (v.isString()) out = v.string();
        else return Unexpected(where + ".platform: a platform number, an id or { \"up\", \"down\" }");
        return {};
    };
    if (j.isObject()) {
        if (auto ok = one(j["up"], up); !ok) return ok;
        return one(j["down"], down);
    }
    if (auto ok = one(j, up); !ok) return ok;
    down = up;
    return {};
}

// The stations (운행 정보는 역에, "stations"): in the up order of the line, each with the kinds of
// service that stop there and how — `true` / {} (a stop, no time), a number (its arrival, minutes
// after leaving the first stop), [도착, 출발], or { "arr", "dep", "platform", "siding" }. Fills
// each kind's stops in its own direction.
Expected<void> parseStations(const JSON& stations, std::map<std::string, ServiceType>& types) {
    for (const auto& [station, kinds] : stations.members()) {
        if (!kinds.isObject()) return Unexpected(std::format("stations.{}: an object of the kinds of service that stop there", station));
        for (const auto& [kind, x] : kinds.members()) {
            const std::string where = std::format("stations.{}.{}", station, kind);
            const auto it = types.find(kind);
            if (it == types.end()) return Unexpected(std::format("{}: no type '{}' in \"types\"", where, kind));
            ServiceType::Stop st;
            st.station = station;
            if (x.isBool()) {
                if (!x.boolean(false)) continue; // false: runs through
            } else if (x.isNumber()) {
                st.arrival = x.number() * 60.0;
            } else if (x.isArray()) {
                if (x.size() >= 1) {
                    auto a = offsetOrNull(x[0], where);
                    if (!a) return Unexpected(a.error());
                    st.arrival = *a;
                }
                if (x.size() >= 2) {
                    auto d = offsetOrNull(x[1], where);
                    if (!d) return Unexpected(d.error());
                    st.departure = *d;
                }
            } else if (x.isObject()) {
                auto a = offsetOrNull(x["arr"], where + ".arr"), d = offsetOrNull(x["dep"], where + ".dep");
                if (!a) return Unexpected(a.error());
                if (!d) return Unexpected(d.error());
                st.arrival = *a, st.departure = *d;
                auto ok = platformOf(x["platform"], where, st.platform, st.platformDown);
                if (!ok) return Unexpected(ok.error());
                st.siding = x.flag("siding", false);
                st.pass = x.flag("pass", false);
                if (auto tk = platformOf(x["track"], where, st.track, st.trackDown); !tk) return Unexpected(tk.error());
                if (st.pass) st.arrival.reset(), st.departure.reset();
            } else {
                return Unexpected(where + ": true, minutes, [arrival, departure] or { \"arr\", \"dep\", \"platform\", \"siding\" }");
            }
            it->second.stops.push_back(std::move(st));
        }
    }
    for (auto& [name, t] : types) {
        if (t.direction < 0) std::ranges::reverse(t.stops); // the stations are written in the up order
        if (std::ranges::count_if(t.stops, [](const ServiceType::Stop& x) { return !x.pass; }) < 2)
            return Unexpected(std::format("types.{}: stops at fewer than two stations (list it under them in \"stations\")", name));
        if (t.stops.front().pass || t.stops.back().pass) return Unexpected(std::format("types.{}: its first and last station are stops, not \"pass\"", name));
        t.stops.front().departure = 0.0, t.stops.front().arrival.reset();
    }
    return {};
}


// One service (운행시간표 한 줄): a run of one vehicle type through timed stops, perhaps repeated —
// its own stops, or a type's ("type") from its departure time.
// The platform announcements: their folder (this file's) and the announcement per key
// ("광운대행", "청량리행 급행").
struct Announcements {
    std::map<std::string, std::filesystem::path> approach;
};

Expected<std::vector<TrafficEntry>> parseService(const std::filesystem::path& file, const JSON& j, const std::map<std::string, Vehicle>& vehicles,
                                                 const std::map<std::string, ServiceType>& types, const Announcements& ann) {
    TrafficEntry base;
    TrafficOptions& o = base.options;
    const ServiceType* type = nullptr;
    const Vehicle* veh = nullptr;
    if (const std::string tn = j.str("type"); !tn.empty()) {
        const auto it = types.find(tn);
        if (it == types.end()) return Unexpected(std::format("no type '{}' in \"types\"", tn));
        type = &it->second;
    }
    const std::string vehicle = j.str("vehicle", type ? type->vehicle : std::string());
    if (!vehicle.empty()) {
        const auto it = vehicles.find(vehicle);
        if (it == vehicles.end()) return Unexpected(std::format("no vehicle '{}' in \"vehicles\"", vehicle));
        veh = &it->second;
        base.trainFolder = it->second.folder, o.maxSpeed = it->second.maxSpeed, o.dwell = it->second.dwell, o.doors = it->second.doors, o.commuter = it->second.commuter;
    }
    if (type && type->maxSpeed) o.maxSpeed = *type->maxSpeed;
    if (type && type->dwell) o.dwell = type->dwell;
    if (j.has("maxSpeed")) o.maxSpeed = j.num("maxSpeed", 0.0) / 3.6;
    if (j["dwell"].isNumber()) o.dwell = j["dwell"].number();
    o.direction = j.str("direction", type && type->direction < 0 ? "down" : "up") == "down" ? -1 : 1;
    if (j.has("doors")) o.doors = j.flag("doors", true);
    if (type) { // the type's stops from this service's departure: the other way, in reverse
        auto dep = clockOrNull(j["departure"], "departure");
        if (!dep) return Unexpected(dep.error());
        if (!*dep) return Unexpected("\"departure\": the time it leaves the first stop (HH:MM)");
        std::vector<ServiceType::Stop> st = type->stops;
        if (o.direction != type->direction) {
            std::ranges::reverse(st);
            // times the other way: a stop's arrival is the run's end less its departure the first way
            const auto& lastUp = type->stops.back();
            const std::optional<double> total = lastUp.arrival ? lastUp.arrival : lastUp.departure;
            for (ServiceType::Stop& x : st) {
                const auto a = x.arrival, d = x.departure;
                x.arrival = total && d ? std::optional(*total - *d) : std::nullopt;
                x.departure = total && a ? std::optional(*total - *a) : std::nullopt;
            }
            st.front().departure = 0.0, st.front().arrival.reset();
        }
        for (const ServiceType::Stop& x : st) {
            TimedStop t;
            t.station = x.station;
            t.platform = o.direction < 0 ? x.platformDown : x.platform;
            t.pass = x.pass, t.track = o.direction < 0 ? x.trackDown : x.track;
            if (x.siding) o.sidings.push_back(x.station);
            if (x.arrival) t.arrival = **dep + *x.arrival;
            if (x.departure) t.departure = **dep + *x.departure;
            o.timetable.push_back(std::move(t));
        }
    }
    if (j.has("sidings")) return Unexpected("\"sidings\" moved to the stations: \"siding\": true under the station in \"stations\"");
    // stops: "역", ["역", 시각] (the first: its departure, else its arrival), ["역", 도착, 출발], or
    // { "station", "arr", "dep" } (a type's service: the type's, above)
    const JSON& stops = type ? JSON() : j["stops"];
    for (std::size_t k = 0; k < stops.size(); ++k) {
        const JSON& x = stops[k];
        const std::string where = std::format("stops[{}]", k);
        TimedStop t;
        if (x.isString()) {
            t.station = x.string();
        } else if (x.isArray() && x.size() >= 1 && x[0].isString()) {
            t.station = x[0].string();
            if (x.size() == 2) {
                auto c = clockOrNull(x[1], where);
                if (!c) return Unexpected(c.error());
                (k == 0 ? t.departure : t.arrival) = *c;
            } else if (x.size() >= 3) {
                auto a = clockOrNull(x[1], where), d = clockOrNull(x[2], where);
                if (!a) return Unexpected(a.error());
                if (!d) return Unexpected(d.error());
                t.arrival = *a, t.departure = *d;
            }
        } else if (x.isObject()) {
            t.station = x.str("station");
            auto a = clockOrNull(x["arr"], where), d = clockOrNull(x["dep"], where);
            if (!a) return Unexpected(a.error());
            if (!d) return Unexpected(d.error());
            t.arrival = *a, t.departure = *d;
            std::string up, down;
            if (auto ok = platformOf(x["platform"], where, up, down); !ok) return Unexpected(ok.error());
            t.platform = j.str("direction", "up") == "down" ? down : up;
            if (x.flag("siding", false)) o.sidings.push_back(t.station);
        }
        if (t.station.empty()) return Unexpected(where + ": a station name");
        o.timetable.push_back(std::move(t));
    }
    if (o.timetable.size() < 2) return Unexpected("\"stops\": at least two stations");
    if (!o.timetable.front().departure) return Unexpected("the first stop needs its departure time");
    // its announcement by key (the service's, else its type's)
    if (const std::string key = j.str("approach", type ? type->approach : std::string()); !key.empty()) {
        o.boardName = key;
        const auto it = ann.approach.find(key);
        if (it == ann.approach.end()) return Unexpected(std::format("no approach announcement '{}' in \"announcements\"", key));
        o.approachSound = it->second;
    }
    // the train number: digits counted on per repeat (numberStep, default 2: one way's numbers are all odd or all even)
    const std::string number = j.str("number");
    // its shown name: the service's, else its type's or vehicle's shown name, else that key
    const std::string label = j.str("name", type ? (type->name.empty() ? j.str("type") : type->name)
                                            : veh && !veh->name.empty() ? veh->name : vehicle.empty() ? std::string("열차") : vehicle);
    // repeat: { "every": "00:30", "until": "22:00" } or { "every": ..., "count": n }
    int count = 1;
    double every = 0.0;
    if (const JSON& r = j["repeat"]; r.isObject()) {
        const auto e = parseClock(r.str("every"));
        if (!e || *e <= 0.0) return Unexpected("repeat.every: an interval \"HH:MM\"");
        every = *e;
        if (r["count"].isNumber()) count = std::max(1, int(r["count"].number()));
        else if (const auto u = parseClock(r.str("until"))) count = 1 + int(std::floor((*u - *o.timetable.front().departure) / every + 1e-6));
        else return Unexpected("repeat: \"until\" (HH:MM) or \"count\"");
    }
    const int step = j["repeat"].isObject() ? int(j["repeat"].num("numberStep", 2.0)) : 0;
    std::vector<TrafficEntry> out;
    for (int n = 0; n < count; ++n) {
        TrafficEntry e = base;
        for (TimedStop& t : e.options.timetable) {
            if (t.arrival) *t.arrival += n * every;
            if (t.departure) *t.departure += n * every;
        }
        std::string num = number;
        if (!number.empty() && n > 0)
            if (long v = 0; std::from_chars(number.data(), number.data() + number.size(), v).ec == std::errc()) num = std::to_string(v + long(n) * step);
        e.options.name = num.empty() ? std::format("{} {}", label, n + 1) : std::format("{} {}", label, num);
        e.options.departure = e.options.timetable.front().departure;
        if (veh && !veh->mix.empty()) // one of the mixed trains, the same one for the same run
            e.trainFolder = veh->mix[std::hash<std::string>{}(e.options.name) % veh->mix.size()];
        out.push_back(std::move(e));
    }
    return out;
}

} // namespace

Expected<TrafficConfig> loadTrafficConfig(const std::filesystem::path& file) {
    const auto root = JSON::parseFile(file);
    if (!root) return Unexpected(root.error());
    TrafficConfig out;
    out.routeIntervals = root->flag("routeIntervals", true);
    const JSON& list = (*root)["trains"];
    for (std::size_t i = 0; i < list.size(); ++i) {
        auto e = parseEntry(file, list[i], i);
        if (!e) return Unexpected(std::format("trains[{}]: {}", i, e.error()));
        out.trains.push_back(std::move(*e));
    }
    // the timetable: vehicle types, then the services that run them
    std::map<std::string, Vehicle> vehicles;
    for (const auto& [name, v] : (*root)["vehicles"].members()) {
        auto parsed = parseVehicle(file, v);
        if (!parsed) return Unexpected(std::format("vehicles.{}: {}", name, parsed.error()));
        vehicles[name] = std::move(*parsed);
    }
    std::map<std::string, ServiceType> types; // kinds of service: name, vehicle, stopping pattern
    for (const auto& [name, t] : (*root)["types"].members()) {
        auto parsed = parseType(t, vehicles);
        if (!parsed) return Unexpected(std::format("types.{}: {}", name, parsed.error()));
        types[name] = std::move(*parsed);
    }
    if (!types.empty())
        if (auto ok = parseStations((*root)["stations"], types); !ok) return Unexpected(ok.error());
    // the platform announcements (sound files beside each other; missing ones: no sound, logged)
    Announcements ann;
    if (const JSON& a = (*root)["announcements"]; a.isObject()) {
        const std::filesystem::path folder = resolvePath(file.parent_path(), a.str("folder", "."));
        auto sound = [&](const std::string& name) -> std::filesystem::path {
            if (name.empty()) return {};
            if (folder.empty()) return {};
            const auto p = resolvePath(folder, name);
            if (p.empty()) phx::log::warn("{}: announcement '{}' not found in {}", pathString(file), name, pathString(folder));
            return p;
        };
        if (folder.empty()) phx::log::warn("{}: announcements folder '{}' not found (no announcements)", pathString(file), a.str("folder"));
        for (const auto& [key, v] : a["approach"].members())
            if (v.isString()) ann.approach[key] = sound(v.string());
    }
    const JSON& services = (*root)["services"];
    for (std::size_t i = 0; i < services.size(); ++i) {
        auto runs = parseService(file, services[i], vehicles, types, ann);
        if (!runs) return Unexpected(std::format("services[{}]: {}", i, runs.error()));
        for (TrafficEntry& e : *runs) out.trains.push_back(std::move(e));
    }
    return out;
}

} // namespace ots
