#include "game/DispatcherConsole.hpp"

#include "net/Session.hpp"
#include "phx/core/Log.hpp"
#include "voice/NLP.hpp"

#include <algorithm>
#include <format>

namespace ots {

namespace ui = phx::ui;

DispatcherConsole::DispatcherConsole(phx::UIHost& host, Simulation& sim, net::SessionClient& session)
    : host_(host), sim_(sim), session_(session), window_(host.ui().addWindow("관제 콘솔")) {
    window_.setClosable(true);
    window_.setVisible(false);
    window_.content().setLayout(std::make_unique<ui::BorderLayout>(6, 6));
    diagram_ = &window_.content().add(std::make_unique<ui::Label>(""), ui::Constraint{ui::BorderRegion::North});
    rows_ = &window_.content().add(std::make_unique<ui::Container>(), ui::Constraint{ui::BorderRegion::Center});
    rows_->setLayout(std::make_unique<ui::GridLayout>(0, 1, 4, 4));
}

void DispatcherConsole::show() {
    host_.run([this](ui::UI&) {
        window_.pack();
        window_.setVisible(true);
    });
}

void DispatcherConsole::toggle() {
    host_.run([this](ui::UI&) { window_.setVisible(!window_.visible()); });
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
        std::vector<std::pair<u32, std::string>> rows; // (id, name), read here
        for (u32 id : ids) rows.emplace_back(id, std::ranges::find(session_.roster, id, &net::PlayerInfo::id)->name);
        host_.run([this, rows = std::move(rows)](ui::UI&) {
        while (!rows_->children().empty()) rows_->remove(*rows_->children().back());
        status_.clear();
        for (const auto& [id, name] : rows) {
            auto& row = rows_->add<ui::Container>();
            row.setLayout(std::make_unique<ui::FlowLayout>(ui::Alignment::Left, 4, 2));
            row.add<ui::Label>(name);
            status_[id] = &row.add<ui::Label>("—");
            // the order is worked out and sent on the game thread (the simulation and the session are its)
            auto order = [this, id](DispatchOrder o, std::optional<double> lim, int sectionAhead) {
                host_.toSupervisor([this, id, o, lim, sectionAhead] {
                    const PlayerTrain* pt = sim_.player(id);
                    const auto s = pt ? sim_.route.sectionAt(pt->train->routePosition(pt->train->front)) : std::nullopt;
                    if (s) session_.sendDispatch(u32(std::min<std::size_t>(*s + std::size_t(sectionAhead), sim_.sections.size() - 1)), o, lim);
                });
            };
            row.add<ui::Button>("출발 허가").addActionListener([order] { order(DispatchOrder::Proceed, std::nullopt, 1); });
            row.add<ui::Button>("보류").addActionListener([order] { order(DispatchOrder::Hold, std::nullopt, 1); });
            row.add<ui::Button>("정지").addActionListener([order] { order(DispatchOrder::Stop, std::nullopt, 0); });
            row.add<ui::Button>("서행 30").addActionListener([order] { order(DispatchOrder::None, 30.0 / 3.6, 0); });
            row.add<ui::Button>("해제").addActionListener([order] { order(DispatchOrder::None, std::nullopt, 0); });
        }
        window_.pack();
        });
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
    std::vector<std::pair<u32, std::string>> statuses;
    for (const net::PlayerInfo& p : session_.roster) {
        const PlayerTrain* pt = sim_.player(p.id);
        if (!pt || !pt->present) continue;
        const std::u32string name = voice::toUtf32(p.name);
        bar[col(pt->train->routePosition(pt->train->front))] = name.empty() ? U'▶' : name[0];
        const auto sec = route.sectionAt(pt->train->routePosition(pt->train->front));
        const bool known = sec && *sec < sim_.dispatchState.size();
        std::string state = known && sim_.dispatchState[*sec].order == DispatchOrder::Stop ? " 정지 지시" : "";
        if (known && sim_.dispatchState[*sec].speedLimit) state += std::format(" 서행 {:.0f}", *sim_.dispatchState[*sec].speedLimit * 3.6);
        statuses.emplace_back(p.id, std::format("{:6.2f} km {:4.0f} km/h 구간 {}{}", pt->train->routePosition(pt->train->front) / 1000.0, std::abs(pt->train->speed) * 3.6,
                                                sec ? std::to_string(*sec) : "-", state));
    }
    host_.run([this, statuses = std::move(statuses), diagram = voice::toUtf8(bar) + "   ┃ 역  ● 보류·정지"](ui::UI&) {
        for (const auto& [id, text] : statuses)
            if (const auto it = status_.find(id); it != status_.end()) it->second->setText(text);
        diagram_->setText(diagram);
    });
}

} // namespace ots
