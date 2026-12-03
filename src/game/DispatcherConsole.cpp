#include "game/DispatcherConsole.hpp"

#include "net/Session.hpp"
#include "phx/core/Log.hpp"
#include "voice/NLP.hpp"

#include <algorithm>
#include <format>

namespace ots {

namespace ui = phx::ui;

DispatcherConsole::DispatcherConsole(ui::UI& gui, Simulation& sim, net::SessionClient& session)
    : sim_(sim), session_(session), window_(gui.addWindow("관제 콘솔")) {
    window_.setClosable(true);
    window_.setVisible(false);
    window_.content().setLayout(std::make_unique<ui::BorderLayout>(6, 6));
    diagram_ = &window_.content().add(std::make_unique<ui::Label>(""), ui::Constraint{ui::BorderRegion::North});
    rows_ = &window_.content().add(std::make_unique<ui::Container>(), ui::Constraint{ui::BorderRegion::Center});
    rows_->setLayout(std::make_unique<ui::GridLayout>(0, 1, 4, 4));
}

void DispatcherConsole::show() {
    window_.pack();
    window_.setVisible(true);
}

void DispatcherConsole::update(double dt) {
    const Route& route = sim_.route;
    // rows: one per driver, rebuilt when the roster changes
    std::vector<u32> ids;
    for (const net::PlayerInfo& p : session_.roster)
        if (p.role == net::Role::Driver) ids.push_back(p.id);
    if (ids != roster_) {
        roster_ = ids;
        log::info("Console: {} trains", ids.size());
        while (!rows_->children().empty()) rows_->remove(*rows_->children().back());
        status_.clear();
        for (u32 id : ids) {
            auto& row = rows_->add<ui::Container>();
            row.setLayout(std::make_unique<ui::FlowLayout>(ui::Alignment::Left, 4, 2));
            const auto info = std::ranges::find(session_.roster, id, &net::PlayerInfo::id);
            row.add<ui::Label>(info->name);
            status_[id] = &row.add<ui::Label>("—");
            auto order = [this, id](DispatchOrder o, std::optional<double> lim, int sectionAhead) {
                const PlayerTrain* pt = sim_.player(id);
                const auto s = pt ? sim_.route.sectionAt(pt->train->routePosition(pt->train->front)) : std::nullopt;
                if (s) session_.sendDispatch(u32(std::min<std::size_t>(*s + std::size_t(sectionAhead), sim_.sections.size() - 1)), o, lim);
            };
            row.add<ui::Button>("출발 허가").addActionListener([order] { order(DispatchOrder::Proceed, std::nullopt, 1); });
            row.add<ui::Button>("보류").addActionListener([order] { order(DispatchOrder::Hold, std::nullopt, 1); });
            row.add<ui::Button>("정지").addActionListener([order] { order(DispatchOrder::Stop, std::nullopt, 0); });
            row.add<ui::Button>("서행 30").addActionListener([order] { order(DispatchOrder::None, 30.0 / 3.6, 0); });
            row.add<ui::Button>("해제").addActionListener([order] { order(DispatchOrder::None, std::nullopt, 0); });
        }
        window_.pack();
    }
    // diagram: the route as a bar, stations '┃', trains by initial, held / stopped sections '●'
    if ((refresh_ -= dt) > 0.0) return;
    refresh_ = 0.5;
    const double end = route.stations.empty() ? 1.0 : std::max(1.0, route.stations.back().trackPos + 2000.0);
    constexpr int kW = 72;
    auto col = [&](double s) { return std::size_t(std::clamp(int(s / end * kW), 0, kW - 1)); };
    std::u32string bar(kW, U'─');
    for (const Station& st : route.stations) bar[col(st.trackPos)] = U'┃';
    for (std::size_t i = 0; i < sim_.sections.size(); ++i)
        if (sim_.dispatchState[i].order == DispatchOrder::Hold || sim_.dispatchState[i].order == DispatchOrder::Stop) bar[col(sim_.sections[i].trackPos)] = U'●';
    for (const net::PlayerInfo& p : session_.roster) {
        const PlayerTrain* pt = sim_.player(p.id);
        if (!pt || !pt->present) continue;
        const std::u32string name = voice::toUtf32(p.name);
        bar[col(pt->train->routePosition(pt->train->front))] = name.empty() ? U'▶' : name[0];
        const auto sec = route.sectionAt(pt->train->routePosition(pt->train->front));
        const bool known = sec && *sec < sim_.dispatchState.size();
        std::string state = known && sim_.dispatchState[*sec].order == DispatchOrder::Stop ? " 정지 지시" : "";
        if (known && sim_.dispatchState[*sec].speedLimit) state += std::format(" 서행 {:.0f}", *sim_.dispatchState[*sec].speedLimit * 3.6);
        if (const auto it = status_.find(p.id); it != status_.end())
            it->second->setText(std::format("{:6.2f} km {:4.0f} km/h 구간 {}{}", pt->train->routePosition(pt->train->front) / 1000.0, std::abs(pt->train->speed) * 3.6,
                                            sec ? std::to_string(*sec) : "-", state));
    }
    diagram_->setText(voice::toUtf8(bar) + "   ┃ 역  ● 보류·정지");
}

} // namespace ots
