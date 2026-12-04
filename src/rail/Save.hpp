#pragma once
// Saved railway state across package updates (docs/railway-world-architecture-spec.md §13).
//
// A save holds the world settings (packages with versions, selections, scenarios), the
// infraHash it was made with, and every position and dynamic state by persistent key (an
// address), never by handle:
//
//   { "format": "ots-save", "formatVersion": 1, "infraHash": "…16 hex…",
//     "world": { "packages": [ { "id", "version" } ], "select": { … }, "scenarios": [ … ] },
//     "trains": [ { "name", "edge": "<edge address>", "offset": m, "dir": "forward" } ],
//     "switches": { "<switch address>": state }, "routes": [ "<route address>" ],
//     "time": s, "finished": [ "<AI train name>" ] }   (the last two: the game's, optional;
//   a train may also carry "speed" m/s along its dir and "heading" ±1, the cab it is driven from)
//
// Loading: the same infraHash resolves directly. Otherwise each key is looked up in the new
// world through the packages' migrations.json; any key left unresolved, or an offset off its
// edge, refuses the whole load with the list (nothing is moved silently).
//
// migrations.json: { "migrations": [
//     { "from": "<old edge>", "to": "<new edge>", "shift": m },             renamed / moved
//     { "from": "<old edge>", "split": [ { "to": "<edge>", "at": m }, … ] },  split at old offsets
//     { "from": "<old switch|route>", "to": "<new>" } ] }
#include "content/PackageSet.hpp"
#include "rail/RailSnapshot.hpp"

#include <map>
#include <string>
#include <vector>

namespace ots::rail {

struct SavedTrain {
    std::string name;
    Address edge;
    double offset = 0.0;
    Direction dir = Direction::Forward;
    double speed = 0.0; // m/s along `dir` (optional in the file)
    int heading = 1;    // the cab driven from: 1 the end facing `dir`, −1 the other (optional)
};

struct SaveData {
    std::vector<std::pair<Address, content::Version>> packages;
    std::map<Address, Address> select;
    std::vector<Address> scenarios;
    u64 infraHash = 0;
    std::vector<SavedTrain> trains;
    std::map<Address, u8> switches;
    std::vector<Address> routes;
    // the game's (optional): the clock (seconds since midnight) and the AI trains that have
    // finished their runs
    std::optional<double> time;
    std::vector<std::string> finished;
};

[[nodiscard]] std::string writeSave(const SaveData& s);
[[nodiscard]] Expected<SaveData> readSave(std::string_view text);

struct Migrations {
    struct Piece {
        Address to;
        double at = 0.0; // the old offset where it starts
    };
    struct Rule {
        Address from;
        std::optional<Address> to;
        double shift = 0.0;
        std::vector<Piece> split;
    };
    std::vector<Rule> rules; // filled through add(): one per key
    // A later rule for one key replaces an earlier.
    void add(Rule r);
    [[nodiscard]] const Rule* find(const Address& a) const;

private:
    std::map<Address, std::size_t> byFrom_;
};
// Every package's migrations.json, in load order (a later rule for one key replaces an earlier).
[[nodiscard]] Migrations loadMigrations(const content::PackageSet& set, std::vector<std::string>& problems);

// A save resolved against a compiled world: handles, ready to apply.
struct ResolvedSave {
    struct Train {
        std::string name;
        DirectedTrackPosition at;
    };
    std::vector<Train> trains;
    std::vector<std::pair<SwitchHandle, u8>> switches;
    std::vector<u32> routes;
    bool migrated = false; // the infraHash differed
};
// Fails with every key that does not resolve.
[[nodiscard]] Expected<ResolvedSave> resolveSave(const SaveData& save, const RailSnapshot& world, const Migrations& migrations);

// Persistent keys (edges, switches, routes, signals, ports) of `before` that `after` lacks and no
// migration maps: what a package update should not do silently (a compiler warning).
[[nodiscard]] std::vector<std::string> unmigratedKeys(const RailSnapshot& before, const RailSnapshot& after, const Migrations& migrations);

} // namespace ots::rail
