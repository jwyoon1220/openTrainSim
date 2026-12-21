#pragma once
// The traffic control of the AI trains (관제): what a dispatcher does for the trains of a run on
// the compiled world, so that the drivers only drive by what the signals show.
//
//  * Routes: for every train, the interlocking routes of its way whose entry signal comes within
//    1.5 km are requested of the interlocking (WorldControl::setRoute), again every 2 s while it
//    refuses (a conflicting route set, the track taken, a switch locked the other way). Setting a
//    route throws and locks its switches and clears its entry signal.
//  * Release: the routes set for a train it has not run into when it takes another way or is done
//    are released again (the others release themselves as the train leaves them: WorldControl::update).
//  * Switches no route sets (sidings, unsignalled lines) are thrown 800 m ahead of the train that
//    runs over them, unless another train holds them or a set route locks them; the train holds
//    them until its rear is past.
//  * 운전 허가: a train standing at an entry signal none of whose routes leads its way for the
//    operator's wait is let pass it (world.json "operator.permit"): it then runs on slowly for a
//    stretch, and the dispatcher throws the switches there as it comes to them.
//
// A driver does none of this: it stops at a red signal, takes the aspect's speed, and stops short
// of a switch that does not lie its way (a safeguard: the signals should have held it).
#include "world/WorldDriver.hpp"

#include <span>
#include <unordered_map>
#include <vector>

namespace ots {
class TrainSim;
}

namespace ots::world {

class WorldDispatcher {
public:
    WorldDispatcher(WorldTrack& track, WorldSignals& signals, WorldControl& control);
    // An AI train on the railway: its driver and the train it drives.
    struct Train {
        WorldDriver* driver;
        const TrainSim* train;
    };
    // After each simulation step, once the signalling saw the trains.
    void update(double time, std::span<const Train> trains);
    // The driver took another way, or is done: what was set for it and not run into is released.
    void release(const WorldDriver& driver);

private:
    struct Case {
        std::vector<u32> asked;   // the routes set for the train
        double nextAsk = 0.0;     // a refused request is made again from this time
        u64 epoch = 0;            // the driver's plan this case is for
        std::optional<u32> waitingAt;
        double waitingSince = 0.0;
        std::vector<u32> held;    // the switches it holds (thrown for it, not yet passed)
    };
    void routes(Case& c, WorldDriver& d, const TrainSim& t, double time);
    void switches(Case& c, WorldDriver& d, const TrainSim& t);
    void permission(Case& c, WorldDriver& d, const TrainSim& t, double time);
    void letGo(Case& c, const WorldDriver& d);
    WorldTrack& track_;
    WorldSignals& signals_;
    WorldControl& control_;
    std::unordered_map<const WorldDriver*, Case> cases_;
    std::vector<const WorldDriver*> holder_; // per switch: the driver holding it
};

} // namespace ots::world
