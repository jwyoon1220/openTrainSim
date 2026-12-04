#include "world/WorldFollower.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ots::world {

using rail::Direction;
using rail::EdgeHandle;

namespace {
Direction reversed(Direction d) { return d == Direction::Forward ? Direction::Backward : Direction::Forward; }
} // namespace

void WorldFollower::place(double front, double len) {
    chain_.clear();
    if (!start_) return;
    const EdgeHandle e = start_->at.edge;
    const double l = length(e), o = std::clamp(start_->at.offset, 0.0, l);
    chain_.push_back({e, start_->dir, start_->dir == Direction::Forward ? front - o : front - (l - o)});
    (void)follow(front, len);
}

TrackFollower::Moved WorldFollower::follow(double front, double len) {
    Moved m{front, false};
    if (chain_.empty()) return m;
    const rail::Topology& topo = track_.snapshot.topology;
    // ahead: onto the next edges as the switches are set; stop at a buffer
    for (int guard = 0; m.front > chain_.back().x0 + length(chain_.back().edge) && guard < 256; ++guard) {
        const Link& b = chain_.back();
        const auto n = topo.next(b.edge, b.dir, track_.switches);
        if (n.status != rail::Topology::NextStatus::Ok) {
            m.front = b.x0 + length(b.edge) - 0.01, m.buffer = true;
            break;
        }
        chain_.push_back({n.step.edge, n.step.dir, b.x0 + length(b.edge)});
    }
    while (chain_.size() > 1 && chain_.back().x0 > m.front) chain_.pop_back();
    // behind: the edges the rear is on (running back from the first link's start)
    for (int guard = 0; m.front - len < chain_.front().x0 && guard < 256; ++guard) {
        const Link& f = chain_.front();
        const auto p = topo.next(f.edge, reversed(f.dir), track_.switches);
        if (p.status != rail::Topology::NextStatus::Ok) {
            m.front = f.x0 + len + 0.01, m.buffer = true;
            break;
        }
        chain_.push_front({p.step.edge, reversed(p.step.dir), f.x0 - length(p.step.edge)});
    }
    while (chain_.size() > 1 && chain_.front().x0 + length(chain_.front().edge) < m.front - len) chain_.pop_front();
    return m;
}

const WorldFollower::Link& WorldFollower::linkAt(double x) const {
    for (const Link& l : chain_)
        if (x >= l.x0 - 1e-9 && x <= l.x0 + length(l.edge) + 1e-9) return l;
    return x < chain_.front().x0 ? chain_.front() : chain_.back();
}

rail::DirectedTrackPosition WorldFollower::at(double x) const {
    if (chain_.empty()) return start_.value_or(rail::DirectedTrackPosition{});
    const Link& l = linkAt(x);
    const double len = length(l.edge), t = std::clamp(x - l.x0, 0.0, len);
    return {{l.edge, l.dir == Direction::Forward ? t : len - t}, l.dir};
}

TrackPose WorldFollower::pose(double x) const {
    TrackPose p;
    if (chain_.empty()) return p;
    const rail::DirectedTrackPosition here = at(x);
    const glm::dvec3 enu = track_.anchor.fromECEF(track_.snapshot.ecef(here.at));
    p.position = rail::enuToEngine(enu);
    const glm::dvec3 a = track_.engineAt(at(x - 0.5).at), b = track_.engineAt(at(x + 0.5).at);
    p.direction = glm::length(b - a) > 1e-9 ? glm::normalize(b - a) : glm::dvec3(0, 0, 1);
    p.up = glm::normalize(rail::enuToEngine(track_.anchor.upAt(enu)));
    p.side = glm::normalize(glm::cross(p.up, p.direction));
    const rail::AlignmentPoint q = track_.snapshot.alignment(here.at.edge).at(here.at.offset);
    const double sign = here.dir == Direction::Forward ? 1.0 : -1.0;
    p.curveRadius = std::abs(q.curvature) > 1e-12 ? sign / q.curvature : 0.0;
    p.pitch = sign * q.grade;
    p.cant = sign * q.cant;
    return p;
}

double WorldFollower::speedLimit(double rear, double front) const {
    double v = std::numeric_limits<double>::infinity();
    for (const Link& l : chain_)
        if (l.x0 < front && l.x0 + length(l.edge) > rear)
            if (const double m = track_.snapshot.attributes[l.edge.index()].maxSpeed; m > 0.0) v = std::min(v, m);
    return v;
}

bool WorldFollower::powered(double rear, double front) const {
    for (const Link& l : chain_) {
        const double len = length(l.edge);
        if (l.x0 >= front || l.x0 + len <= rear) continue;
        for (const u32 n : track_.neutralsOn[l.edge.index()]) {
            const rail::NeutralSectionDef& d = track_.snapshot.neutralSections[n];
            const double a = l.dir == rail::Direction::Forward ? l.x0 + d.from : l.x0 + len - d.to;
            if (a < front && a + (d.to - d.from) > rear) return false;
        }
    }
    return true;
}

double WorldFollower::gauge() const {
    if (chain_.empty()) return 1.435;
    const u16 g = track_.snapshot.attributes[chain_.back().edge.index()].gauges[0];
    return g ? g / 1000.0 : 1.435;
}

} // namespace ots::world
