#include "safety/Safety.hpp"

#include "safety/ATS.hpp"
#include "safety/ATP.hpp"
#include "safety/TVM430.hpp"
#include "sim/Train.hpp"
#include "util/Text.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <limits>

namespace ots::safety {
namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr int kFullService = 1000; // Command::brake: clamped to the train's last service notch

double kmh(const JSON& v, double def) { return v.isNumber() ? v.number() / 3.6 : def; }

} // namespace

std::optional<System> parseSystem(std::string_view key) {
    for (std::size_t i = 0; i < kSystemKeys.size(); ++i)
        if (iequals(key, kSystemKeys[i])) return System(i);
    return std::nullopt;
}

// ---------------------------------------------------------------- Trackside

std::pair<std::size_t, std::size_t> Trackside::signalsBetween(double from, double to) const {
    // sections in travel order: their signals' positions grow in this coordinate
    auto above = [&](double pos) {
        std::size_t lo = 0, hi = sectionCount();
        while (lo < hi) {
            const std::size_t mid = lo + (hi - lo) / 2;
            if (pos < signalPosition(mid)) hi = mid;
            else lo = mid + 1;
        }
        return lo;
    };
    return {above(from), above(to)};
}

std::optional<std::size_t> Trackside::nextStop(double pos) const {
    for (std::size_t i = signalsBetween(pos, pos).second; i < sectionCount(); ++i)
        if (isStop(i)) return i;
    return std::nullopt;
}

int Trackside::freeBlocksAfter(std::size_t section, int cap) const {
    int n = 0;
    for (std::size_t i = section + 1; i < sectionCount() && n < cap && !isStop(i); ++i) ++n;
    if (section + 1 + std::size_t(n) >= sectionCount()) n = cap; // runs off the end: clear
    return n;
}

std::vector<std::pair<double, double>> Trackside::limitsAhead(double from, double to) const {
    std::vector<std::pair<double, double>> out;
    if (travel_) {
        for (const auto& [at, speed] : travel_->limits)
            if (at > from && at <= to && std::isfinite(speed)) out.emplace_back(at, speed);
        return out;
    }
    const auto& L = route_.limits;
    for (std::size_t k = 0; k < L.size(); ++k) {
        // running towards smaller positions, passing a change point enters the limit before it
        const double at = dir_ * L[k].trackPos;
        const double speed = dir_ > 0 ? L[k].speed : (k > 0 ? L[k - 1].speed : std::numeric_limits<double>::infinity());
        if (at > from && at <= to && std::isfinite(speed)) out.emplace_back(at, speed);
    }
    return out;
}

double Trackside::lineSpeed(double pos) const {
    if (!travel_) return route_.speedLimitAt(dir_ * pos);
    const auto& L = travel_->limits;
    const auto it = std::ranges::upper_bound(L, pos, {}, &std::pair<double, double>::first);
    return it == L.begin() ? std::numeric_limits<double>::infinity() : std::prev(it)->second;
}

std::optional<System> Trackside::zoneAt(double pos) const {
    if (travel_) {
        const auto& Z = travel_->zones;
        const auto it = std::ranges::upper_bound(Z, pos, {}, &std::pair<double, System>::first);
        if (it == Z.begin()) return std::nullopt;
        return std::prev(it)->second;
    }
    pos *= dir_;
    const auto& zones = route_.safetyZones;
    const auto it = std::ranges::upper_bound(zones, pos, {}, &SafetyZone::trackPos);
    if (it == zones.begin()) return std::nullopt;
    return parseSystem(std::prev(it)->system);
}

// ---------------------------------------------------------------- configuration

std::size_t ATSConfig::codeFor(int aspect) const {
    for (const auto& [a, code] : aspectCodes)
        if (a == aspect) return code;
    return clearCode;
}

SafetyConfig defaultConfig() {
    SafetyConfig c;
    c.systems = {System::ATS};
    // KORAIL conventional-line ATS codes and the usual 5-aspect numbering of routes
    // (0 R, 1 YY, 2 Y, 3 YG, 4 G). Speeds are the commonly cited supervision values.
    c.ats.codes = {{"R0", 0.0, true}, {"YY", 25 / 3.6, false}, {"Y", 45 / 3.6, false}, {"YG", 65 / 3.6, false}, {"G", kInf, false}};
    c.ats.aspectCodes = {{0, 0}, {1, 1}, {2, 2}, {3, 3}, {4, 4}};
    c.ats.clearCode = 4;
    // TVM430 steps of the Korean high-speed lines (KTX)
    for (const double v : {300.0, 270.0, 230.0, 170.0, 80.0, 0.0}) c.tvm.steps.push_back(v / 3.6);
    return c;
}

Expected<SafetyConfig> loadConfig(const std::filesystem::path& file) {
    auto parsed = JSON::parseFile(file);
    if (!parsed) return Unexpected(parsed.error());
    const JSON& j = *parsed;
    SafetyConfig c = defaultConfig();
    if (const JSON& list = j["systems"]; list.isArray()) {
        c.systems.clear();
        for (const JSON& s : list.items()) {
            const auto sys = parseSystem(s.string());
            if (!sys) return Unexpected(std::format("unknown system '{}' (ats, tvm430, atp)", s.string()));
            c.systems.push_back(*sys);
        }
    }
    if (j.has("default")) {
        const auto sys = parseSystem(j.str("default"));
        if (!sys) return Unexpected(std::format("unknown default system '{}'", j.str("default")));
        c.defaultSystem = *sys;
    } else if (!c.systems.empty()) {
        c.defaultSystem = c.systems.front();
    }
    c.transitionAckSeconds = j.num("transitionAckSeconds", c.transitionAckSeconds);

    if (const JSON& a = j["ats"]; a.isObject()) {
        ATSConfig& ats = c.ats;
        ats.ackSeconds = a.num("ackSeconds", ats.ackSeconds);
        ats.tolerance = kmh(a["toleranceKmh"], ats.tolerance);
        ats.minBrake = int(a.num("minBrake", ats.minBrake));
        ats.afterStop = kmh(a["afterStopKmh"], ats.afterStop);
        if (const JSON& codes = a["codes"]; codes.isArray()) {
            ats.codes.clear();
            for (const JSON& k : codes.items())
                ats.codes.push_back({k.str("name"), kmh(k["kmh"], kInf), k.flag("stop", false)});
            if (ats.codes.empty()) return Unexpected("ats.codes is empty");
            ats.aspectCodes.clear();
            ats.clearCode = ats.codes.size() - 1;
        }
        auto codeIndex = [&](const std::string& name) -> std::optional<std::size_t> {
            for (std::size_t i = 0; i < ats.codes.size(); ++i)
                if (iequals(ats.codes[i].name, name)) return i;
            return std::nullopt;
        };
        if (const JSON& map = a["aspects"]; map.isObject()) {
            ats.aspectCodes.clear();
            for (const auto& [key, value] : map.members()) {
                int aspect = 0;
                const auto [end, ec] = std::from_chars(key.data(), key.data() + key.size(), aspect);
                const auto code = codeIndex(value.string());
                if (ec != std::errc() || end != key.data() + key.size()) return Unexpected(std::format("ats.aspects: '{}' is not an aspect number", key));
                if (!code) return Unexpected(std::format("ats.aspects: unknown code '{}'", value.string()));
                ats.aspectCodes.emplace_back(aspect, *code);
            }
        }
        if (a.has("clear")) {
            const auto code = codeIndex(a.str("clear"));
            if (!code) return Unexpected(std::format("ats.clear: unknown code '{}'", a.str("clear")));
            ats.clearCode = *code;
        }
    }
    if (const JSON& t = j["tvm430"]; t.isObject()) {
        TVMConfig& tvm = c.tvm;
        if (const JSON& steps = t["steps"]; steps.isArray()) {
            tvm.steps.clear();
            for (const JSON& v : steps.items()) tvm.steps.push_back(v.number() / 3.6);
            if (tvm.steps.size() < 2 || tvm.steps.back() != 0.0) return Unexpected("tvm430.steps: at least two, the last 0 (000)");
        }
        tvm.warningMargin = kmh(t["warningMarginKmh"], tvm.warningMargin);
        tvm.emergencyMargin = kmh(t["emergencyMarginKmh"], tvm.emergencyMargin);
        tvm.finalDecel = t.num("finalDecel", tvm.finalDecel);
    }
    if (const JSON& p = j["atp"]; p.isObject()) {
        ATPConfig& atp = c.atp;
        atp.serviceDecel = p.num("serviceDecel", atp.serviceDecel);
        atp.emergencyDecel = p.num("emergencyDecel", atp.emergencyDecel);
        atp.brakeDelay = p.num("brakeDelay", atp.brakeDelay);
        atp.indicationTime = p.num("indicationTime", atp.indicationTime);
        atp.releaseSpeed = kmh(p["releaseSpeedKmh"], atp.releaseSpeed);
        atp.ceilingWarning = kmh(p["ceilingWarningKmh"], atp.ceilingWarning);
        atp.ceilingService = kmh(p["ceilingServiceKmh"], atp.ceilingService);
        atp.ceilingEmergency = kmh(p["ceilingEmergencyKmh"], atp.ceilingEmergency);
        atp.staffResponsible = kmh(p["staffResponsibleKmh"], atp.staffResponsible);
        atp.lookahead = p.num("lookahead", atp.lookahead);
    }
    return c;
}

// ---------------------------------------------------------------- Onboard

Onboard::Onboard(const SafetyConfig& config) : config_(config) {
    for (System s : config_.systems) {
        switch (s) {
        case System::ATS: devices_.push_back(std::make_unique<ATS>(config_.ats)); break;
        case System::TVM430: devices_.push_back(std::make_unique<TVM430>(config_.tvm)); break;
        case System::ATP: devices_.push_back(std::make_unique<ATP>(config_.atp)); break;
        }
    }
}

Onboard::~Onboard() = default;

Device* Onboard::find(System s) {
    for (auto& d : devices_)
        if (d->system == s) return d.get();
    return nullptr;
}

const Device* Onboard::device(System s) const {
    for (const auto& d : devices_)
        if (d->system == s) return d.get();
    return nullptr;
}

std::size_t Onboard::atsCode() const {
    const Device* d = device(System::ATS);
    return d ? static_cast<const ATS*>(d)->code() : 0;
}

std::optional<System> Onboard::active() const { return active_ ? std::optional(active_->system) : std::nullopt; }

void Onboard::acknowledge(bool down) {
    if (down && !ackHeld_ && transition_) transition_.reset();
    ackHeld_ = down;
    if (active_) active_->acknowledge(down);
}

void Onboard::update(const Trackside& track, TrainSim& t, double dt) {
    // rail 0's track position of the leading end; off rail 0's line the train coordinate, so
    // leaving or rejoining it starts afresh (no signals "passed" over the jump)
    const auto onMain = t.mainPosition(t.lead()).has_value();
    if (onMain != previousOnMain_) previousFront_.reset();
    previousOnMain_ = onMain;
    const double front = track.along(t.routePosition(t.lead()));
    // after changing ends the coordinate turns around: no signals "passed" in between
    const double previous = previousFront_ && previousDir_ == track.dir() ? *previousFront_ : front;
    previousFront_ = front, previousDir_ = track.dir();
    const Context ctx{track, t, dt, previous, front};

    // the device for the zone the train is in
    const System want = track.zoneAt(front).value_or(config_.defaultSystem);
    Device* wanted = find(want);
    if (!active_) {
        active_ = wanted ? wanted : devices_.empty() ? nullptr : devices_.front().get();
        if (active_) active_->activate(ctx);
    } else if (wanted && wanted != active_) {
        active_ = wanted; // the new system supervises at once; the driver confirms the change
        active_->activate(ctx);
        transition_ = Transition{want};
    }

    Command cmd;
    if (active_) {
        active_->update(ctx);
        cmd = active_->command;
        display_ = active_->display;
    } else {
        display_ = {};
    }
    if (!wanted) display_.message = std::format("{} 미장착 구간", label(want));
    if (transition_) {
        transition_->elapsed += dt;
        display_.ackRequired = true;
        display_.message = std::format("{} 구간 진입: 확인", label(transition_->to));
        if (transition_->elapsed > config_.transitionAckSeconds) {
            cmd.merge({.brake = kFullService});
            display_.braking = true;
        } else {
            display_.warning = true;
        }
    }

    // override the driver's handles with the strongest demand
    const bool braking = cmd.brake > 0 || cmd.emergency;
    if (cmd.any()) {
        const int driverBrake = t.emergency ? t.maxBrake() + 1 : t.brakeNotch;
        t.safetyActive = true;
        t.safetyReverser = t.reverser;
        t.safetyPower = cmd.powerCut || braking ? 0 : t.powerNotch;
        t.safetyBrake = cmd.emergency ? t.maxBrake() + 1 : std::max(driverBrake, std::min(cmd.brake, t.maxBrake()));
        t.safetyHoldBrake = t.holdBrake;
    } else {
        t.safetyActive = false;
    }
    if (braking && !wasBraking_) ++interventions;
    display_.emergency = display_.emergency || cmd.emergency;
    if (cmd.emergency && !wasEmergency_) ++emergencies;
    wasBraking_ = braking;
    wasEmergency_ = cmd.emergency;
}

} // namespace ots::safety
