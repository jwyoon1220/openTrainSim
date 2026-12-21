#include "world/WorldService.hpp"

#include "content/Address.hpp"
#include "phx/core/Log.hpp"
#include "phx/ui/UI.hpp"
#include "sim/World.hpp"

#include <cmath>
#include <cstdlib>
#include <format>

namespace ots::world {
namespace {

std::string clockText(std::optional<double> time) {
    if (!time) return "--:--:--";
    const int s = int(std::fmod(*time + 86400.0, 86400.0));
    return std::format("{:02}:{:02}:{:02}", s / 3600, (s / 60) % 60, s % 60);
}

std::string distanceText(double m) { return std::abs(m) >= 1000.0 ? std::format("{:.2f} km", m / 1000.0) : std::format("{:.0f} m", m); }

} // namespace

std::string delayText(double seconds) {
    if (std::abs(seconds) < 30.0) return "정시";
    const int s = int(std::lround(std::abs(seconds)));
    return std::format("{}{}:{:02}", seconds > 0 ? "+" : "-", s / 60, s % 60);
}

WorldService::WorldService(const WorldDriver& way, double start, const TrafficOptions& options, const i18n::Catalog& catalog) : name_(options.name), commuter_(options.commuter) {
    auto shown = [&](const std::string& station) {
        const auto a = content::parseAddress(station);
        return a ? catalog.name(a->primary()) : station;
    };
    // its first stop: where the train stands at the start (the way's start)
    if (!options.timetable.empty()) {
        Stop first;
        first.name = shown(options.timetable.front().station);
        first.at = start;
        first.departure = options.timetable.front().departure;
        stops_.push_back(std::move(first));
    }
    for (const WorldDriver::Stop& s : way.stops()) stops_.push_back({shown(s.name), s.at, s.arrival, s.departure});
}

void WorldService::event(std::string text) {
    phx::log::info("Service {}: {}", name_, text);
    events_.push_back(std::move(text));
}

void WorldService::update(const Simulation& sim) {
    if (finished()) return;
    const TrainSim& t = *sim.train;
    const double front = t.front;
    const bool standing = std::abs(t.speed) < 0.05;
    Stop& s = stops_[next_];
    if (next_ == 0) { // the first stop: standing there until it leaves
        if (!s.departed && std::abs(t.speed) > 0.3) {
            s.departed = sim.time;
            std::string text = std::format("{} 출발 {}", s.name, clockText(sim.time));
            if (s.departure) text += std::format(" ({})", delayText(sim.time - *s.departure));
            if (s.departure && sim.time < *s.departure - 30.0) text += " — 조발";
            event(std::move(text));
            ++next_;
        }
        return;
    }
    const double d = front - s.at; // > 0: past the stopping point
    if (static const bool trace = std::getenv("OTS_SERVICE_TRACE") != nullptr; trace) {
        static double last = 0.0;
        if (sim.time - last >= 5.0) last = sim.time, phx::log::info("service trace: stop {} {} d {:.2f} v {:.3f} arrived {}", next_, s.name, d, t.speed, s.arrived.has_value());
    }
    if (!s.arrived) {
        if (standing && std::abs(d) <= kStopWindow) {
            s.arrived = sim.time, s.stopError = d;
            std::string text = std::format("{} 도착 {}  정지 위치 {:+.1f} m", s.name, clockText(sim.time), d);
            if (s.arrival) text += std::format("  ({})", delayText(sim.time - *s.arrival));
            if (next_ + 1 == stops_.size()) {
                // its destination: the run is over
                int late = 0, missed = 0;
                double worst = 0.0;
                for (const Stop& x : stops_) {
                    if (x.missed) ++missed;
                    if (x.arrived && x.arrival) worst = std::max(worst, *x.arrived - *x.arrival), late += *x.arrived - *x.arrival >= 30.0;
                }
                text += std::format(" — 운행 종료 (지연 도착 {}곳, 최대 {}, 통과해 버린 역 {}곳)", late, delayText(worst), missed);
                event(std::move(text));
                ++next_;
                return;
            }
            event(std::move(text));
        } else if (d > kStopWindow + 5.0) { // ran through it
            s.missed = true;
            event(std::format("{} 정차하지 않고 지나침 ({} 지나침)", s.name, distanceText(d)));
            ++next_;
        }
        return;
    }
    // standing at it: leaving once moving on past its window
    if (d > kStopWindow + 5.0 || (!standing && d > kStopWindow)) {
        s.departed = sim.time;
        std::string text = std::format("{} 출발 {}", s.name, clockText(sim.time));
        if (s.departure) text += std::format(" ({})", delayText(sim.time - *s.departure));
        if (s.departure && sim.time < *s.departure - 30.0) text += " — 조발";
        event(std::move(text));
        ++next_;
    }
}

std::vector<std::pair<std::string, u32>> WorldService::hudLines(const Simulation& sim) const {
    using phx::ui::rgba;
    const u32 head = rgba(140, 200, 255), white = rgba(240, 242, 245), ok = rgba(120, 230, 140), late = rgba(255, 210, 90), warn = rgba(255, 90, 70);
    std::vector<std::pair<std::string, u32>> out;
    std::string title = std::format("운행 {}", name_);
    // how late it runs: the last time it left or came to a stop
    std::optional<double> delay;
    for (const Stop& s : stops_) {
        if (s.arrived && s.arrival) delay = *s.arrived - *s.arrival;
        if (s.departed && s.departure) delay = *s.departed - *s.departure;
    }
    if (delay) title += std::format("   {}", delayText(*delay));
    out.push_back({title, !delay || std::abs(*delay) < 30.0 ? head : *delay > 0 ? late : warn});
    if (!signalNote_.empty()) out.push_back({signalNote_, late});
    if (finished()) {
        out.push_back({"운행 종료", ok});
        return out;
    }
    const Stop& s = stops_[next_];
    if (next_ == 0) {
        std::string l = std::format("{} 출발 {}", s.name, clockText(s.departure));
        if (s.departure) l += *s.departure > sim.time ? std::format("   남은 {}", delayText(*s.departure - sim.time).substr(1)) : "   출발 시각";
        out.push_back({l, s.departure && sim.time >= *s.departure ? ok : white});
    } else {
        const double d = s.at - sim.train->front;
        std::string l = std::format("다음 {}  {}   도착 {}  출발 {}", s.name, distanceText(d), clockText(s.arrival), next_ + 1 == stops_.size() ? std::string("종착") : clockText(s.departure));
        u32 col = white;
        if (s.arrived) {
            l += std::format("   정차 {:+.1f} m", s.stopError);
            if (s.departure) l += *s.departure > sim.time ? std::format("   출발까지 {}", delayText(*s.departure - sim.time).substr(1)) : "   출발";
            col = ok;
        } else if (std::abs(d) <= kStopWindow) col = ok;
        out.push_back({l, col});
        // the stops after it
        std::string rest;
        for (std::size_t i = next_ + 1; i < stops_.size() && i < next_ + 4; ++i) rest += std::format("{}{} {}", rest.empty() ? "" : "  ·  ", stops_[i].name, clockText(stops_[i].arrival).substr(0, 5));
        if (!rest.empty()) out.push_back({"  " + rest, rgba(170, 178, 190)});
    }
    return out;
}

} // namespace ots::world
