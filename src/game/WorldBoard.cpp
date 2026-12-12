#include "game/WorldBoard.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <unordered_map>

namespace ots {

namespace ui = phx::ui;
using rail::EdgeHandle;

namespace {

constexpr u32 kTrack = ui::rgba(150, 156, 168), kOccupied = ui::rgba(230, 60, 50), kRouted = ui::rgba(70, 200, 90);
constexpr u32 kPlatform = ui::rgba(90, 120, 190), kTrain = ui::rgba(250, 210, 70), kBack = ui::rgba(14, 16, 22);

u32 aspectColour(int a) {
    switch (a) {
    case 0: return ui::rgba(230, 50, 45);
    case 1:
    case 2: return ui::rgba(240, 190, 40);
    case 3: return ui::rgba(170, 220, 60);
    default: return ui::rgba(60, 210, 90);
    }
}

// The schematic in a component: draws the latest model over the fixed layout, takes clicks.
// (Runs where the UI runs: reads only the model and what never changes.)
class BoardView final : public ui::Component {
public:
    // `press`: a click on signal / switch i (kind 0 / 1), done on the game thread
    BoardView(const world::WorldRun& run, std::function<void(int kind, u32 index)> press) : run_(run), press_(std::move(press)) {
        setPreferredSize({1100, 420});
        const rail::Schematic& L = run_.control->layout();
        from_ = L.minX, to_ = std::max(L.minX + 1.0, L.maxX);
        const rail::RailSnapshot& s = *run_.snapshot;
        entry_.assign(s.signals.size(), 0); // entry signals (with routes): once, not per paint
        for (const auto& r : s.routes)
            if (r.entry < entry_.size()) entry_[r.entry] = 1;
        for (std::size_t i = 0; i < L.edges.size(); ++i) edgeIndex_.emplace(L.edges[i].edge.index(), i);
        span_.resize(L.edges.size()); // each edge's schematic x range (what is off the view is not drawn)
        for (std::size_t i = 0; i < L.edges.size(); ++i) {
            double lo = 1e300, hi = -1e300;
            for (const glm::dvec2& q : L.edges[i].polyline) lo = std::min(lo, q.x), hi = std::max(hi, q.x);
            span_[i] = {lo, hi};
        }
    }

    void setModel(std::shared_ptr<const BoardModel> m) {
        model_ = std::move(m);
        if (!framed_ && model_ && model_->focus) { // the first view: 1.5 km around the player's train
            framed_ = true;
            const auto [x, perMetre] = *model_->focus;
            if (to_ - from_ > 1500.0 * perMetre) from_ = x - 600.0 * perMetre, to_ = x + 900.0 * perMetre;
        }
        repaint();
    }

    void onMouseMove(f32 x, f32 y) override { mouseX_ = x, (void)y; }
    void onMouseWheel(f32 amount) override { // zoom about the mouse
        const ui::Rect r = bounds();
        const double k = std::pow(0.8, double(amount));
        const double at = from_ + (to_ - from_) * std::clamp(double((mouseX_ - r.x - kMargin) / std::max(1.0f, r.w - 2.0f * kMargin)), 0.0, 1.0);
        const double w = std::clamp((to_ - from_) * k, 1e-3 * fullWidth(), 4.0 * fullWidth());
        from_ = at - (at - from_) / (to_ - from_) * w, to_ = from_ + w;
        repaint();
    }
    void onMouseDrag(f32 x, f32 y) override { // pan
        (void)y;
        if (!dragging_) return;
        const double perPixel = (to_ - from_) / std::max(1.0f, bounds().w - 2.0f * kMargin);
        from_ -= double(x - dragX_) * perPixel, to_ -= double(x - dragX_) * perPixel;
        dragX_ = x;
        repaint();
    }
    void onMouseRelease(ui::MouseButton, f32, f32) override { dragging_ = false; }

    void onMousePress(ui::MouseButton b, f32 x, f32 y) override {
        if (b != ui::MouseButton::Left) return;
        const rail::RailSnapshot& s = *run_.snapshot;
        // the nearest signal or switch within 14 px
        f32 best = 14.0f;
        int kind = -1;
        u32 index = 0;
        for (u32 i = 0; i < s.signals.size(); ++i)
            if (const auto p = at(s.signals[i].at.edge, s.signals[i].at.offset, signalSide(i))) {
                if (const f32 d = std::hypot(p->x - x, p->y - y); d < best) best = d, kind = 0, index = i;
            }
        for (u32 i = 0; i < s.switches.size(); ++i)
            if (const auto p = switchPoint(rail::SwitchHandle(i))) {
                if (const f32 d = std::hypot(p->x - x, p->y - y); d < best) best = d, kind = 1, index = i;
            }
        if (kind >= 0) press_(kind, index); // (the game thread presses it; the next model shows it)
        else dragging_ = true, dragX_ = x; // on nothing: pan the board
    }

protected:
    void paint(ui::Painter& p) override {
        const ui::Rect r = bounds();
        p.fillRect(r, kBack);
        if (!model_) return;
        const BoardModel& m = *model_;
        p.pushClip(r);
        const rail::RailSnapshot& s = *run_.snapshot;
        const rail::Schematic& L = run_.control->layout();
        // the edges in view (with a margin): only they and what stands on them are drawn (the whole
        // railway was hundreds of thousands of vertices, more than the UI's buffer holds)
        const double margin = (to_ - from_) * 0.05;
        shown_.assign(L.edges.size(), 0);
        for (std::size_t k = 0; k < L.edges.size(); ++k) shown_[k] = span_[k].second >= from_ - margin && span_[k].first <= to_ + margin;
        // platforms under the track
        for (const rail::PlatformDef& pf : s.platforms) {
            const auto a = at(pf.edge, pf.from), b = at(pf.edge, pf.to);
            if (!a || !b) continue;
            const f32 y = a->y + 9.0f;
            p.fillRect({std::min(a->x, b->x), y, std::abs(b->x - a->x), 5.0f}, kPlatform);
            if (pf.from == std::ranges::find(s.platforms, pf.part, &rail::PlatformDef::part)->from && pf.edge == std::ranges::find(s.platforms, pf.part, &rail::PlatformDef::part)->edge)
                p.drawText(std::min(a->x, b->x), y + 8.0f, partName(pf.part), ui::rgba(170, 185, 220));
        }
        // track
        for (std::size_t k = 0; k < L.edges.size(); ++k) {
            if (!shown_[k]) continue;
            const rail::SchematicEdge& e = L.edges[k];
            std::vector<ui::Point> pts;
            for (const glm::dvec2& q : e.polyline) pts.push_back(screen(q));
            const u8 st = k < m.edges.size() ? m.edges[k] : 0;
            const u32 col = st == 1 ? kOccupied : st == 2 ? kRouted : kTrack;
            p.strokePolyline(pts, 4.0f, col);
        }
        // switches: a ring, filled when reverse; amber when locked by a route
        for (u32 i = 0; i < s.switches.size(); ++i)
            if (const auto q = switchPoint(rail::SwitchHandle(i))) {
                const u8 st = i < m.switches.size() ? m.switches[i] : 0;
                const bool reverse = st & 1, locked = st & 2;
                const u32 col = locked ? ui::rgba(240, 170, 40) : ui::rgba(220, 225, 235);
                if (reverse) p.fillCircle(*q, 5.0f, col);
                else p.strokeCircle(*q, 5.0f, 1.5f, col);
            }
        // signals: a lamp beside the track on the side trains see it from
        for (u32 i = 0; i < s.signals.size(); ++i)
            if (const auto q = at(s.signals[i].at.edge, s.signals[i].at.offset, signalSide(i))) {
                p.fillCircle(*q, 5.5f, aspectColour(i < m.aspects.size() ? m.aspects[i] : 0));
                if (entry_[i]) p.strokeCircle(*q, 7.5f, 1.2f, ui::rgba(220, 225, 235)); // an entry signal: clickable
            }
        // trains: a marker at the front, the name above (raised a line while it would cover another's)
        std::vector<ui::Rect> labels;
        for (const BoardModel::Train& t : m.trains) {
            const auto q = at(t.edge, t.offset);
            if (!q) continue;
            p.fillRoundedRect({q->x - 6.0f, q->y - 6.0f, 12.0f, 12.0f}, 3.0f, kTrain);
            const std::string& text = t.label;
            ui::Rect box{q->x - 6.0f, q->y - 12.0f - p.lineHeight(), p.textWidth(text), p.lineHeight()};
            auto overlaps = [&](const ui::Rect& o) { return box.x < o.x + o.w && o.x < box.x + box.w && box.y < o.y + o.h && o.y < box.y + box.h; };
            while (std::ranges::any_of(labels, overlaps)) box.y -= p.lineHeight();
            labels.push_back(box);
            p.drawText(box.x, box.y, text, kTrain);
        }
        p.drawText(r.x + 8.0f, r.y + r.h - p.lineHeight() - 4.0f, "클릭: 진입 신호(테두리) = 다음 진로 설정·해정, 전철기 = 전환   ● 반위 ○ 정위 주황 = 쇄정   휠: 확대  끌기: 이동",
                   ui::rgba(150, 156, 168));
        p.popClip();
    }

private:
    [[nodiscard]] ui::Point screen(glm::dvec2 q) const {
        const ui::Rect r = bounds();
        const rail::Schematic& L = run_.control->layout();
        const f32 m = kMargin;
        const double w = std::max(1.0, to_ - from_);
        const int lanes = std::max(1, L.maxLane - L.minLane);
        const f32 laneH = std::min(70.0f, (r.h - 2.0f * m - 20.0f) / f32(lanes));
        const f32 mid = r.y + r.h * 0.5f + f32(L.maxLane + L.minLane) * 0.5f * laneH;
        return {r.x + m + f32((q.x - from_) / w) * (r.w - 2.0f * m), mid - f32(q.y) * laneH};
    }
    // a point along an edge's polyline at an offset (by length along the polyline), shifted
    // `side` lanes' worth of pixels up (+) or down
    [[nodiscard]] std::optional<ui::Point> at(EdgeHandle e, double offset, f32 side = 0.0f) const {
        const rail::Schematic& L = run_.control->layout();
        const auto found = edgeIndex_.find(e.index()); // (an index: not every edge searched for every point)
        if (found == edgeIndex_.end()) return std::nullopt;
        if (!shown_.empty() && !shown_[found->second]) return std::nullopt; // (off the view)
        const auto it = L.edges.begin() + std::ptrdiff_t(found->second);
        if (it->polyline.empty()) return std::nullopt;
        std::vector<ui::Point> pts;
        for (const glm::dvec2& q : it->polyline) pts.push_back(screen(q));
        f32 total = 0.0f;
        for (std::size_t i = 1; i < pts.size(); ++i) total += std::hypot(pts[i].x - pts[i - 1].x, pts[i].y - pts[i - 1].y);
        const double len = std::max(1e-6, run_.snapshot->topology.edge(e).length);
        f32 want = f32(std::clamp(offset / len, 0.0, 1.0)) * total;
        ui::Point q = pts.front();
        for (std::size_t i = 1; i < pts.size(); ++i) {
            const f32 d = std::hypot(pts[i].x - pts[i - 1].x, pts[i].y - pts[i - 1].y);
            if (want <= d || i + 1 == pts.size()) {
                const f32 k = d > 0.0f ? std::min(1.0f, want / d) : 0.0f;
                q = {pts[i - 1].x + (pts[i].x - pts[i - 1].x) * k, pts[i - 1].y + (pts[i].y - pts[i - 1].y) * k};
                break;
            }
            want -= d;
        }
        q.y -= side;
        return q;
    }
    [[nodiscard]] f32 signalSide(u32 i) const { return run_.snapshot->signals[i].facing == rail::Direction::Forward ? 11.0f : -11.0f; }
    [[nodiscard]] std::optional<ui::Point> switchPoint(rail::SwitchHandle sw) const {
        const rail::PortHandle p = run_.control->switchPort(sw);
        if (!p.valid()) return std::nullopt;
        const EdgeHandle e(p.index() / 2);
        return at(e, p.index() % 2 ? run_.snapshot->topology.edge(e).length : 0.0);
    }
    [[nodiscard]] std::string partName(u32 part) const { return run_.catalog.name(run_.snapshot->parts[part].id); }

    [[nodiscard]] double fullWidth() const {
        const rail::Schematic& L = run_.control->layout();
        return std::max(1.0, L.maxX - L.minX);
    }
    static constexpr f32 kMargin = 40.0f;
    double from_ = 0.0, to_ = 1.0; // the stretch of the board shown (schematic x)
    f32 mouseX_ = 0.0f, dragX_ = 0.0f;
    bool dragging_ = false, framed_ = false;
    const world::WorldRun& run_;
    std::function<void(int, u32)> press_;
    std::shared_ptr<const BoardModel> model_;
    std::vector<u8> entry_;                              // per signal: an entry signal (routes start at it)
    std::unordered_map<u32, std::size_t> edgeIndex_;     // edge → its schematic edge
    std::vector<std::pair<double, double>> span_;        // per schematic edge: its x range
    std::vector<char> shown_;                            // per schematic edge: in view (this paint)
};

} // namespace

WorldBoard::WorldBoard(phx::UIHost& host, const Simulation& sim, world::WorldRun& run, std::function<void(std::string)> say)
    : host_(host), sim_(sim), run_(run), say_(std::move(say)), window_(host.ui().addWindow("세계 관제반")) {
    window_.setClosable(true);
    window_.setVisible(false);
    window_.addCloseListener([this] { host_.toSupervisor([this] { visible_ = false; }); });
    window_.content().setLayout(std::make_unique<ui::BorderLayout>(6, 6));
    // a click: pressed on the game thread (the world's control is the game's), the message shown here
    auto press = [this](int kind, u32 index) {
        host_.toSupervisor([this, kind, index] {
            world::WorldControl& c = *run_.control;
            std::string m = kind == 0 ? c.pressSignal(index) : c.throwSwitch(rail::SwitchHandle(index));
            say_(m);
            refresh_ = 0.0; // the board again at once
            host_.run([this, m = std::move(m)](ui::UI&) {
                if (status_) status_->setText(m);
            });
        });
    };
    view_ = &window_.content().add(std::make_unique<BoardView>(run, press), ui::Constraint{ui::BorderRegion::Center});
    status_ = &window_.content().add(std::make_unique<ui::Label>(std::format("{} 선로, 신호 {}, 진로 {}", run.snapshot->edges.size(), run.snapshot->signals.size(), run.snapshot->routes.size())),
                                     ui::Constraint{ui::BorderRegion::South});
}

void WorldBoard::toggle() {
    const bool show = !visible_;
    visible_ = show;
    refresh_ = 0.0;
    host_.run([this, show](ui::UI&) {
        if (show) window_.pack();
        window_.setVisible(show);
    });
}

// (game thread) what changes on the board
std::shared_ptr<const BoardModel> WorldBoard::model() const {
    auto m = std::make_shared<BoardModel>();
    const world::WorldControl& c = *run_.control;
    const rail::RailSnapshot& s = *run_.snapshot;
    const rail::Schematic& L = c.layout();
    m->edges.resize(L.edges.size());
    for (std::size_t k = 0; k < L.edges.size(); ++k) m->edges[k] = c.edgeOccupied(L.edges[k].edge) ? 1 : c.edgeInSetRoute(L.edges[k].edge) ? 2 : 0;
    m->switches.resize(s.switches.size());
    for (u32 i = 0; i < s.switches.size(); ++i)
        m->switches[i] = u8((c.track().switches[i] != 0 ? 1 : 0) | (c.interlocking().locked(rail::SwitchHandle(i)) ? 2 : 0));
    m->aspects.resize(s.signals.size());
    for (u32 i = 0; i < s.signals.size(); ++i) m->aspects[i] = c.aspect(i);
    auto train = [&](const TrainSim& t, std::string_view name) {
        const auto* f = dynamic_cast<const world::WorldFollower*>(t.follower());
        if (!f || f->chain().empty()) return;
        const auto a = f->at(t.front);
        m->trains.push_back({a.at.edge, a.at.offset, std::format("{} {:.0f}", name, std::abs(t.speed) * 3.6)});
    };
    if (sim_.playerOnTrack()) train(*sim_.train, sim_.playerName);
    for (const PlayerTrain& pl : sim_.players)
        if (pl.present) train(*pl.train, pl.name);
    for (const TrafficTrain& t : sim_.traffic)
        if (t.active()) train(t.train(), t.name());
    // the player's train in schematic x (x may be in a reference's unit: scaled by the edge it is on)
    if (const auto* f = dynamic_cast<const world::WorldFollower*>(sim_.train->follower()); f && !f->chain().empty()) {
        const rail::TrackPosition a = f->at(sim_.train->front).at;
        const auto it = std::ranges::find(L.edges, a.edge, &rail::SchematicEdge::edge);
        const double len = std::max(1e-6, s.topology.edge(a.edge).length);
        if (it != L.edges.end() && it->x1 > it->x0) {
            const double perMetre = (it->x1 - it->x0) / len;
            m->focus = std::pair{it->x0 + (it->x1 - it->x0) * std::clamp(a.offset / len, 0.0, 1.0), perMetre};
        }
    }
    return m;
}

void WorldBoard::update(double dt) {
    if (!visible_ || (refresh_ -= dt) > 0.0) return;
    refresh_ = 0.5;
    host_.run([view = static_cast<BoardView*>(view_), m = model()](ui::UI&) { view->setModel(m); });
}

} // namespace ots
