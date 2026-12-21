#pragma once
// A Simulation running on a compiled world (the world runtime): the player's train on its
// follower, the AI trains of the world's traffic.json ("from", "to") on world drivers, the
// signalling fed with every train after each step, the next signal for the HUD and the train
// protection. Used by the game and by ots_check.
#include "world/WorldDispatcher.hpp"
#include "world/WorldDriver.hpp"
#include "world/WorldRun.hpp"
#include "world/WorldService.hpp"

#include "safety/Safety.hpp"

#include <map>
#include <set>
#include <memory>
#include <vector>

namespace ots {
class Simulation;
}

namespace ots::world {

// The route a Simulation needs beside the world: empty (one block, so per-block lookups stay in
// range), on the map where the world starts.
[[nodiscard]] Route emptyRoute(const WorldRun& run, const std::filesystem::path& file);
// The kilometre post at a track position ("<line> <origin> 기점 12k345"): the first line reference
// covering it, preferring `lastRef` (updated) while it still does. None: no reference covers it.
[[nodiscard]] std::optional<std::string> kilometrePostAt(const WorldRun& run, rail::TrackPosition at, u32& lastRef);

class WorldSession {
public:
    explicit WorldSession(WorldRun& run) : run_(run), dispatch_(run.snapshot->edges.size()) {}
    // Before Simulation::start(): the player's follower, a driver for each AI train (those
    // without a way are left out, with a warning), the signal hook.
    void attach(Simulation& sim);
    // 운행 모드 (docs/traffic.md "운행 모드"): before attach(), the service of the traffic the player
    // drives — its number ("1172") or its whole name ("무궁화호 1172"). attach() takes it out of
    // the AI traffic, plans its way from the player's start and puts the player's train down at its
    // first stop; the traffic control then sets the routes along that way for the player.
    void driveService(std::string service) { serviceName_ = std::move(service); }
    // The player's service (null: free running); its error when it could not be set up.
    [[nodiscard]] WorldService* service() const { return service_.get(); }
    [[nodiscard]] const std::string& serviceError() const { return serviceError_; }
    // (Also places the other players' trains from their world positions: Simulation::remoteWorldHook.)
    // After each simulation step: the signalling sees every train where it is.
    void afterStep(const Simulation& sim);
    // The dispatcher's route for the player's train at the entry signal ahead (afterStep).
    void routeForPlayer(const Simulation& sim);
    double nextPlayerRoute_ = 0.0;
    [[nodiscard]] const std::vector<std::unique_ptr<WorldDriver>>& drivers() const { return drivers_; }
    // The driver of Simulation::traffic[i] (null: it has none, left out).
    [[nodiscard]] WorldDriver* driverOf(std::size_t traffic) const {
        for (std::size_t k = 0; k < drivers_.size(); ++k)
            if (driverTraffic_[k] == traffic) return drivers_[k].get();
        return nullptr;
    }

    // A platform's train information board: the AI trains stopping there next, nearest first
    // (stations away, then distance), at most `rows`. dest: the destination's display name.
    struct BoardRow {
        std::string dest;
        int kind = 0;  // 1 행 (all stations), 2 급행
        int where = 0; // stations away + 1 (1 당역, 2 전역, 3 전전역, …)
        int state = 0; // 1 도착, 2 출발, 3 접근
        std::string place; // the display name of the station `where` counts to
        std::string next;  // the display name of its next stop after the platform
    };
    [[nodiscard]] std::vector<BoardRow> board(u32 platform, const Simulation& sim, std::size_t rows = 3) const;
    // The board's whole-board message (BoardContent::mode): a train about to run through (3, 700 m
    // out), else the next train standing at the platform (4), coming in (2), a train that has just
    // left (5, 300 m), or the next train having left the station before (1); 0 none.
    struct BoardMessage {
        int mode = 0;
        std::string dest;
        int kind = 0;     // 1 행, 2 급행
        std::string next; // the display name of its next stop after this platform
    };
    [[nodiscard]] BoardMessage boardMessage(u32 platform, const Simulation& sim, const std::vector<BoardRow>& rows) const;
    // The AI trains about to run through a station (600 m out), once each: the platform and
    // which way (1 상행, -1 하행), for the passing announcement (당역통과 안내방송).
    struct Passing {
        u32 platform;
        int direction;
    };
    [[nodiscard]] std::vector<Passing> passings(const Simulation& sim);

private:
    // The traffic's service the player drives (attach): its way, its score.
    void attachService(Simulation& sim, const rail::VehicleProfile& vehicle);
    std::string serviceName_, serviceError_;
    std::unique_ptr<WorldDriver> serviceWay_;
    std::unique_ptr<WorldService> service_;
    // a timetable's stations as the world's facility addresses (false: its first is not in the world)
    bool resolveStations(TrafficOptions& options) const;
    // The player's receivers' view, rebuilt each step (tracksideHook).
    void buildTrackside(const Simulation& sim);
    WorldRun& run_;
    WorldDispatch dispatch_;
    std::unique_ptr<WorldDispatcher> dispatcher_; // the AI trains' routes, switches and permissions (관제)
    std::vector<Section> sections_;
    std::vector<safety::PathSection> path_;
    safety::TravelProfile travel_;
    // other players' trains (multiplayer): a follower each, anchored at a received state
    struct Remote {
        std::unique_ptr<WorldFollower> follower;
        u64 tick = ~u64(0);
    };
    std::map<u32, Remote> remotes_;
    mutable std::map<const TrainSim*, u32> lastRef_; // per train: the line reference its km post came from
    std::vector<std::unique_ptr<WorldDriver>> drivers_;
    EdgeOccupancy startOccupancy_; // the edges under the trains, for the trains waiting to start
    std::vector<std::size_t> driverTraffic_; // per driver: its index in Simulation::traffic
    std::set<std::pair<std::size_t, u32>> announced_; // (driver, platform) passings announced
};

} // namespace ots::world
