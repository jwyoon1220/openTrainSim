#include "sim/Train.hpp"
#include "phx/profile/Profiler.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ots {
namespace {
constexpr double kG = 9.80665;
constexpr double kAirDensity = 1.225;

double delayFor(const std::vector<double>& d, int notch) {
    if (d.empty()) return 0.0;
    return d[std::size_t(std::clamp(notch, 0, int(d.size()) - 1))];
}
} // namespace

TrainSim::TrainSim(const TrainDef& def, const Route& route) : def_(def), route_(route) {
    double offset = 0.0;
    carOffsets_.resize(def.cars.size());
    for (std::size_t i = 0; i < def.cars.size(); ++i) {
        carOffsets_[i] = offset + 0.5 * def.cars[i].length;
        offset += def.cars[i].length + (i + 1 < def.cars.size() ? def.cars[i].couplerGap : 0.0);
    }
    length_ = offset;
    cars.resize(def.cars.size());
    mainReservoir = def.spec.mainReservoirMax;
    brakePipe = def.spec.brakePipeNormal;
    // openBVE starts with the brake applied (full service) and the reverser in neutral.
    brakeNotch = brakeActual = maxBrake();
    brakeCylinder = def.spec.bcServiceMax;
}

void TrainSim::placeAt(double frontTrackPosition, double track) {
    front = frontTrackPosition;
    speed = 0.0;
    startTrack_ = track;
    chain_.clear();
    if (follower_) follower_->place(front, length_);
    followTrack();
    updateCars();
}

void TrainSim::setFront(double f) {
    front = f;
    followTrack();
    updateCars();
}

void TrainSim::moveFront(double f) {
    front = f;
    followTrack();
}

void TrainSim::placeOnLink(double x, const TrainLink& link) {
    const bool known = std::ranges::any_of(chain_, [&](const TrainLink& l) { return l.edge == link.edge && l.dir == link.dir && std::abs(l.k - link.k) < 1e-6; });
    if (!known) chain_.assign(1, link);
    front = x;
    followTrack();
    updateCars();
}

// ---- track graph

namespace {
double lowX(const TrackEdge& e, const TrainLink& l) { return l.dir > 0 ? e.s0 - l.k : l.k - e.s1; }
double highX(const TrackEdge& e, const TrainLink& l) { return l.dir > 0 ? e.s1 - l.k : l.k - e.s0; }
} // namespace

void TrainSim::followTrack() {
    if (follower_) {
        const auto m = follower_->follow(front, length_);
        atBufferStop = m.buffer;
        if (m.buffer) speed = m.front < front ? std::min(speed, 0.0) : std::max(speed, 0.0);
        front = m.front;
        return;
    }
    const TrackNetwork& net = route_.network;
    atBufferStop = false;
    if (net.empty()) return;
    if (chain_.empty()) {
        auto e = net.edgeAt(front, startTrack_);
        if (!e) e = net.edgeAt(front, 0.0);
        if (!e) return;
        chain_.push_back({*e, 1, 0.0});
    }
    const auto& E = net.edges;
    // the link that continues a link past its end at train coordinate x
    auto onto = [&](const TrainLink& l, int way) -> std::optional<TrainLink> {
        const auto n = net.next(l.edge, l.dir * way, switches_);
        if (!n) return std::nullopt;
        const TrackEdge &from = E[l.edge], &to = E[n->edge];
        const double xj = way > 0 ? highX(from, l) : lowX(from, l); // the joint
        // the joint's s on the next edge: its start when run upwards, its end when run downwards
        const double sj = n->dir > 0 ? to.s0 : to.s1;
        const int d = n->dir * way;                              // its s per train coordinate
        return TrainLink{n->edge, d, sj - double(d) * xj};
    };
    // front: run onto the next edges as the switches are set; stop at a buffer
    for (int guard = 0; front > highX(E[chain_.back().edge], chain_.back()) && guard < 256; ++guard) {
        const auto n = onto(chain_.back(), 1);
        if (!n) {
            front = highX(E[chain_.back().edge], chain_.back()) - 0.01;
            speed = std::min(speed, 0.0);
            atBufferStop = true;
            break;
        }
        chain_.push_back(*n);
    }
    while (chain_.size() > 1 && lowX(E[chain_.back().edge], chain_.back()) > front) chain_.pop_back();
    // rear
    for (int guard = 0; front - length_ < lowX(E[chain_.front().edge], chain_.front()) && guard < 256; ++guard) {
        const auto p = onto(chain_.front(), -1);
        if (!p) {
            front = lowX(E[chain_.front().edge], chain_.front()) + length_ + 0.01;
            speed = std::max(speed, 0.0);
            atBufferStop = true;
            break;
        }
        chain_.insert(chain_.begin(), *p);
    }
    while (chain_.size() > 1 && highX(E[chain_.front().edge], chain_.front()) < front - length_) chain_.erase(chain_.begin());
    chainEdges_.clear();
    for (const TrainLink& l : chain_) chainEdges_.push_back(l.edge);
}

std::optional<TrainLink> TrainSim::linkAt(double x) const {
    if (chain_.empty()) return std::nullopt;
    const auto& E = route_.network.edges;
    for (const TrainLink& l : chain_)
        if (x >= lowX(E[l.edge], l) - 1e-6 && x <= highX(E[l.edge], l) + 1e-6) return l;
    return x < lowX(E[chain_.front().edge], chain_.front()) ? chain_.front() : chain_.back();
}

rail::DirectedTrackPosition TrainSim::positionAt(double x, int facing) const {
    const auto l = linkAt(x);
    if (!l) // no network: rail 0 is edge 0, its track positions the train coordinate
        return {{rail::EdgeHandle(0), std::clamp(x, 0.0, route_.endPosition())}, facing >= 0 ? rail::Direction::Forward : rail::Direction::Backward};
    const TrackEdge& e = route_.network.edges[l->edge];
    const double offset = std::clamp(l->s(x) - e.s0, 0.0, e.s1 - e.s0);
    return {{rail::EdgeHandle(l->edge), offset}, l->dir * (facing >= 0 ? 1 : -1) > 0 ? rail::Direction::Forward : rail::Direction::Backward};
}

std::optional<double> TrainSim::mainPosition(double x) const {
    const auto l = linkAt(x);
    if (!l) return x; // no network: the train coordinate is rail 0's track position
    if (route_.network.edges[l->edge].line != 0) return std::nullopt;
    return l->s(x); // exactly x while the coordinate is rail 0's (dir +1, k 0)
}

int TrainSim::routeDir() const {
    const auto l = linkAt(lead());
    return l && route_.network.edges[l->edge].line == 0 ? l->dir : 1;
}

std::pair<double, double> TrainSim::routeExtent() const {
    const double a = routePosition(rear()), b = routePosition(front);
    return {std::min(a, b), std::max(a, b)};
}

void TrainSim::placeRouteEnd(bool high, double s) {
    // the train coordinate still rail 0's track position (no other line passed): set it directly
    // (exact); else shift it by the distance in rail 0's track positions, along or against it.
    // Meant for a train wholly on rail 0's line, where every link runs the same way.
    const auto l = linkAt(lead());
    if (!l || (l->dir > 0 && l->k == 0.0 && route_.network.edges[l->edge].line == 0)) {
        setFront(high ? s : s + length_);
        return;
    }
    const auto [lo, hi] = routeExtent();
    setFront(front + (s - (high ? hi : lo)) * double(routeDir()));
}

std::optional<u32> TrainSim::edgeAt(double x) const {
    const auto l = linkAt(x);
    return l ? std::optional<u32>(l->edge) : std::nullopt;
}

std::optional<std::pair<double, double>> TrainSim::span(u32 edge) const {
    const auto& E = route_.network.edges;
    // an edge may be in the chain twice (a train long enough to span both ends of a loop): the
    // track positions covered by any of its links
    std::optional<std::pair<double, double>> out;
    for (const TrainLink& l : chain_) {
        if (l.edge != edge) continue;
        const double lo = std::max(lowX(E[l.edge], l), rear()), hi = std::min(highX(E[l.edge], l), front);
        if (hi < lo) continue;
        const double a = l.s(lo), b = l.s(hi);
        out = out ? std::pair{std::min({out->first, a, b}), std::max({out->second, a, b})} : std::pair{std::min(a, b), std::max(a, b)};
    }
    return out;
}


u32 TrainSim::leadLine() const {
    const auto l = linkAt(lead());
    return l ? route_.network.edges[l->edge].line : 0;
}

bool TrainSim::onBranch() const {
    return std::ranges::any_of(chain_, [&](const TrainLink& l) { return route_.network.edges[l.edge].line != 0; });
}

TrackPose TrainSim::trackPose(double x) const {
    if (follower_) return follower_->pose(x);
    const auto l = linkAt(x);
    if (!l) return route_.poseAt(x);
    TrackPose p = route_.network.pose(route_, l->edge, l->s(x));
    if (l->dir < 0) { // run against the line's s: forward is the other way
        p.direction = -p.direction, p.side = -p.side;
        p.curveRadius = -p.curveRadius, p.pitch = -p.pitch, p.cant = -p.cant;
    }
    return p;
}

bool TrainSim::occupiesMain(double a, double b) const {
    const double lo = std::max(a, rear()), hi = std::min(b, front);
    if (chain_.empty()) return lo < hi;
    for (const TrainLink& l : chain_) {
        const TrackEdge& x = route_.network.edges[l.edge];
        if (!x.main()) continue;
        if (const auto sp = span(l.edge); sp && std::max(a, sp->first) < std::min(b, sp->second)) return true;
    }
    return false;
}

bool TrainSim::occupiesEdge(u32 edge, double lo, double hi) const {
    const auto sp = span(edge);
    return sp && std::max(lo, sp->first) < std::min(hi, sp->second);
}

bool TrainSim::foulsMain(double a, double b) const {
    if (chain_.empty()) return false;
    const TrackNetwork& net = route_.network;
    if (net.sideFoulings.size() == net.edges.size()) { // only the foulings of the edges under the train
        for (const u32 e : chainEdges_)
            for (const u32 k : net.sideFoulings[e]) {
                const TrackFouling& f = net.foulings[k];
                if (occupiesEdge(e, std::max(a, f.lo), std::min(b, f.hi))) return true;
            }
        return false;
    }
    for (const TrackFouling& f : route_.network.foulings) {
        const TrackEdge &ea = route_.network.edges[f.a], &eb = route_.network.edges[f.b];
        if (ea.main() == eb.main()) continue;
        if (occupiesEdge(ea.main() ? f.b : f.a, std::max(a, f.lo), std::min(b, f.hi))) return true;
    }
    return false;
}

bool TrainSim::frontOnMain() const {
    const auto e = edgeAt(front);
    return !e || route_.network.edges[*e].main();
}

bool TrainSim::sharesTrack(const TrainSim& o) const {
    if (chain_.empty() || o.chain_.empty()) return true;
    for (const u32 a : chainEdges_)
        if (std::ranges::find(o.chainEdges_, a) != o.chainEdges_.end()) return true;
    return false;
}

double TrainSim::trackSpeedLimit() const {
    if (follower_) return follower_->speedLimit(rear(), front);
    double v = std::numeric_limits<double>::infinity();
    for (const TrainLink& l : chain_) {
        const TrackEdge& e = route_.network.edges[l.edge];
        if (e.path) v = std::min(v, e.path->speed);
        if (e.line != 0 && e.line <= route_.branches.size()) v = std::min(v, route_.branches[e.line - 1].speedLimit);
    }
    return v;
}

void TrainSim::command(Command c) {
    const bool oneHandle = def_.spec.handleType == HandleType::OneHandle;
    auto toPower = [&] { // single handle towards power
        if (emergency) {
            emergency = false;
            brakeNotch = maxBrake();
        } else if (brakeNotch > 0) --brakeNotch;
        else if (powerNotch < maxPower()) ++powerNotch;
    };
    auto toBrake = [&] {
        if (powerNotch > 0) --powerNotch;
        else if (brakeNotch < maxBrake()) ++brakeNotch;
        else emergency = true;
    };
    // openBVE: POWER_* / BRAKE_* drive separate handles, SINGLE_* a one-handle (combined)
    // controller. The default bindings share keys (Z = POWER_INCREASE and SINGLE_POWER), so
    // each family only acts on its own handle type, or one key press would move two notches.
    const bool singleCmd = c == Command::SinglePower || c == Command::SingleNeutral || c == Command::SingleBrake;
    const bool separateCmd = c == Command::PowerIncrease || c == Command::PowerDecrease || c == Command::BrakeIncrease ||
                             c == Command::BrakeDecrease || c == Command::PowerFull || c == Command::BrakeFull ||
                             c == Command::PowerNeutral || c == Command::BrakeNeutral;
    if ((singleCmd && !oneHandle) || (separateCmd && oneHandle)) return;
    switch (c) {
    case Command::PowerIncrease:
        if (powerNotch < maxPower()) ++powerNotch;
        break;
    case Command::PowerDecrease:
        if (powerNotch > 0) --powerNotch;
        break;
    case Command::PowerFull: powerNotch = maxPower(); break;
    case Command::PowerNeutral: powerNotch = 0; break;
    case Command::BrakeIncrease:
        if (brakeNotch < maxBrake()) ++brakeNotch;
        else emergency = true;
        break;
    case Command::BrakeDecrease:
        if (emergency) {
            emergency = false;
            brakeNotch = maxBrake();
        } else if (brakeNotch > 0) --brakeNotch;
        break;
    case Command::BrakeFull:
        brakeNotch = maxBrake();
        if (oneHandle) powerNotch = 0;
        break;
    case Command::BrakeNeutral:
        brakeNotch = 0;
        emergency = false;
        break;
    case Command::BrakeEmergency:
    case Command::SingleEmergency:
        emergency = true;
        if (oneHandle || c == Command::SingleEmergency) powerNotch = 0;
        break;
    case Command::SinglePower: toPower(); break;
    case Command::SingleBrake: toBrake(); break;
    case Command::SingleNeutral:
        powerNotch = brakeNotch = 0;
        emergency = false;
        break;
    case Command::ReverserForward: reverser = std::min(1, reverser + 1); break;
    case Command::ReverserBackward: reverser = std::max(-1, reverser - 1); break;
    case Command::HoldBrake: holdBrake = !holdBrake; break;
    case Command::ConstSpeed: constSpeed = !constSpeed && def_.spec.constSpeed; break;
    case Command::DoorsLeft: // the driver's left: the other side of the train after changing ends
        if (std::abs(speed) < 0.1) (heading > 0 ? leftDoorsTarget : rightDoorsTarget) = !(heading > 0 ? leftDoorsTarget : rightDoorsTarget);
        break;
    case Command::DoorsRight:
        if (std::abs(speed) < 0.1) (heading > 0 ? rightDoorsTarget : leftDoorsTarget) = !(heading > 0 ? rightDoorsTarget : leftDoorsTarget);
        break;
    case Command::Headlights: headlights = !headlights; break;
    default: break;
    }
}

void TrainSim::stepHandles(double dt) {
    const TrainSpec& s = def_.spec;
    // power notch follows the (driver or safety system) handle with per-notch delays
    const int powerTarget = std::clamp(effectivePower(), 0, maxPower());
    if (powerTarget != powerActual) {
        powerTimer_ += dt;
        const bool up = powerTarget > powerActual;
        const double d = up ? delayFor(s.delayPowerUp, powerActual) : delayFor(s.delayPowerDown, powerActual - 1);
        if (powerTimer_ >= d) {
            powerActual += up ? 1 : -1;
            powerTimer_ = 0.0;
        }
    } else {
        powerTimer_ = 0.0;
    }
    const int brakeTarget = std::clamp(effectiveBrake(), 0, maxBrake() + 1);
    const bool eb = effectiveEmergency();
    if (brakeTarget != brakeActual) {
        brakeTimer_ += dt;
        const bool up = brakeTarget > brakeActual;
        const double d = up ? delayFor(s.delayBrakeUp, brakeActual) : delayFor(s.delayBrakeDown, brakeActual - 1);
        if (brakeTimer_ >= d || eb) {
            brakeActual = up ? (eb ? brakeTarget : brakeActual + 1) : brakeActual - 1;
            brakeTimer_ = 0.0;
        }
    } else {
        brakeTimer_ = 0.0;
    }
}

void TrainSim::update(double dt) {
    const TrainSpec& s = def_.spec;
    stepHandles(dt);

    // brake cylinder
    double bcTarget = 0.0;
    const bool eb = effectiveEmergency();
    const bool hold = holdBrake || (safetyActive && safetyHoldBrake);
    if (brakeActual > maxBrake() || eb) bcTarget = s.bcEmergencyMax;
    else if (maxBrake() > 0) bcTarget = s.bcServiceMax * double(brakeActual) / double(maxBrake());
    if (hold && brakeActual == 0 && powerActual == 0 && std::abs(speed) < 1.0) bcTarget = std::max(bcTarget, 0.2 * s.bcServiceMax);
    if (brakeCylinder < bcTarget) brakeCylinder = std::min(bcTarget, brakeCylinder + s.brakeCylinderUp * dt);
    else brakeCylinder = std::max(bcTarget, brakeCylinder - s.brakeCylinderDown * dt);
    brakePipe = s.brakePipeNormal - (s.brakePipeNormal * 0.3) * (bcTarget / std::max(1.0, s.bcEmergencyMax));
    straightAirPipe = bcTarget;
    // simple compressor model
    if (mainReservoir <= s.mainReservoirMin) compressor = true;
    else if (mainReservoir >= s.mainReservoirMax) compressor = false;
    mainReservoir = std::clamp(mainReservoir + (compressor ? 20.0 : -1.0) * dt, s.mainReservoirMin, s.mainReservoirMax);

    // motor: target from the power curve, limited by jerk
    const int rev = effectiveReverser();
    lineDead = follower_ && !follower_->powered(rear(), front); // 절연구간: no traction power
    const bool powerAllowed = rev != 0 && powerActual > 0 && brakeActual == 0 && !eb && !hold && !lineDead;
    motorTarget_ = 0.0;
    if (powerAllowed && powerActual <= int(s.power.size())) motorTarget_ = s.power[std::size_t(powerActual - 1)].at(std::abs(speed));
    const double jerkUp = s.jerkPowerUp * 0.01 / 3.6, jerkDown = s.jerkPowerDown * 0.01 / 3.6;
    if (motorAcceleration < motorTarget_) motorAcceleration = std::min(motorTarget_, motorAcceleration + jerkUp * dt);
    else motorAcceleration = std::max(motorTarget_, motorAcceleration - jerkDown * dt);

    // forces (as accelerations of the whole train). openBVE scales each motor car's curve by
    // (1 + trailer mass / motor mass), so the train as a whole accelerates as train.dat says.
    double a = double(heading * rev) * motorAcceleration; // forward is the driven end's way
    const TrackPose mid = trackPose(front - 0.5 * length_);
    // gradient: along the local vertical (on a follower's track, engine y is the anchor's up,
    // which tilts away from the local one far from the anchor)
    a -= (follower_ ? glm::dot(mid.direction, mid.up) : mid.direction.y) * kG;
    const double massKg = std::max(1.0, def_.totalMass());
    const double area = s.exposedArea + s.unexposedArea * std::max(0, int(def_.cars.size()) - 1);
    const double resist = s.rollingResistance * kG + s.aerodynamicDrag * area * kAirDensity * speed * speed / (2.0 * massKg);
    const double brake = s.deceleration * brakeCylinder / std::max(1.0, s.bcServiceMax);
    const double friction = resist + brake; // always opposes motion

    // integrate (friction cannot reverse the direction of motion)
    const double v0 = speed;
    if (std::abs(a) < friction && v0 == 0.0) {
        speed = 0.0;
    } else {
        double v = v0 + a * dt;
        const double f = friction * dt;
        if (v > 0) v = std::max(0.0, v - f);
        else if (v < 0) v = std::min(0.0, v + f);
        speed = v;
    }
    acceleration = dt > 0 ? (speed - v0) / dt : 0.0;
    const double ds = 0.5 * (v0 + speed) * dt;
    // along a turnout path the track is a little longer than rail 0's track position
    double stretch = 1.0;
    if (const auto l = linkAt(front); l && route_.network.edges[l->edge].path) {
        const auto& p = route_.network.edges[l->edge].path;
        const double s = l->s(front), slope = p->offsetAt(s + 0.5) - p->offsetAt(s - 0.5);
        stretch = std::sqrt(1.0 + slope * slope);
    }
    front += ds / stretch;
    odometer += std::abs(ds);
    if (route_.network.empty() && !follower_) // a track graph ends in buffer stops; a route shorter than the train keeps it at the start
        front = std::clamp(front, length_ + 1.0, std::max(length_ + 1.0, route_.endPosition() - 1.0));
    followTrack();

    // doors open / close over ~3 s; opening is only possible while stopped
    auto door = [&](double& st, bool target) {
        const double rate = dt / 3.0;
        st = target ? std::min(1.0, st + rate) : std::max(0.0, st - rate);
    };
    if (std::abs(speed) > 0.1) leftDoorsTarget = rightDoorsTarget = false;
    door(leftDoors, leftDoorsTarget);
    door(rightDoors, rightDoorsTarget);
    updateCars();
}

void TrainSim::showAt(double frontTrackPosition) {
    const double f = front;
    front = frontTrackPosition;
    updateCars();
    front = f;
}

void TrainSim::updateCars() {
    for (std::size_t i = 0; i < cars.size(); ++i) {
        const CarDef& d = def_.cars[i];
        const double centre = front - carOffsets_[i];
        CarPose& c = cars[i];
        c.frontAxle = centre + d.frontAxle;
        c.rearAxle = centre + d.rearAxle;
        const TrackPose pf = trackPose(c.frontAxle), pr = trackPose(c.rearAxle);
        const double span = d.frontAxle - d.rearAxle;
        glm::dvec3 z = pf.position - pr.position;
        const double len = glm::length(z);
        z = len > 1e-6 ? z / len : pf.direction;
        // car centre: between the axles, shifted for asymmetric axles
        const double t = span > 1e-6 ? (0.0 - d.rearAxle) / span : 0.5;
        c.position = pr.position + (pf.position - pr.position) * t;
        glm::dvec3 up = glm::normalize(pf.up + pr.up);
        // cant: roll around the direction of travel
        const double cant = 0.5 * (pf.cant + pr.cant);
        const double gauge = follower_ ? follower_->gauge() : route_.gauge;
        if (cant != 0.0 && gauge > 0) {
            const double roll = std::asin(std::clamp(cant / gauge, -0.5, 0.5));
            const glm::dvec3 side = glm::normalize(glm::cross(up, z));
            up = glm::normalize(up * std::cos(roll) + side * std::sin(roll));
        }
        c.X = glm::normalize(glm::cross(up, z));
        c.Y = glm::cross(z, c.X);
        c.Z = z;
    }
}

int TrainSim::driverCarIndex() const {
    const int n = int(cars.size()), dc = std::clamp(def_.spec.driverCar, 0, n - 1);
    return heading > 0 ? dc : n - 1 - dc; // the same place at the other end
}

CarPose TrainSim::driverFrame() const {
    CarPose c = cars[std::size_t(driverCarIndex())];
    if (heading < 0) c.X = -c.X, c.Z = -c.Z; // facing the other way
    return c;
}

bool TrainSim::changeEnds() {
    if (std::abs(speed) > 0.01 || reverser != 0) return false;
    heading = -heading;
    return true;
}

TrainSim::DriverView TrainSim::driverPose() const {
    const CarPose c = driverFrame();
    const glm::dvec3 d = def_.cars[std::size_t(std::clamp(def_.spec.driverCar, 0, int(cars.size()) - 1))].driver;
    return {c.position + c.X * d.x + c.Y * d.y + c.Z * d.z, c.X, c.Y, c.Z};
}

} // namespace ots
