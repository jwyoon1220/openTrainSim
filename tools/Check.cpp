// Headless checker (no window, no GPU):
//   ots_check <route.csv> [--objects]         parse a route (and every object), short test drive
//   ots_check --dump <object>...              print objects
//   ots_check --sounds <train folder>         resolve and decode a train's sounds
//   ots_check --vvvf <preset.json> <out.wav> [top km/h]   render a VVVF preset to a WAV file
//   ots_check --selftest                      function script compiler tests
//   ots_check --traffic <route.csv> <train folder> <traffic.json> [minutes] [stay|drive|absent]
//   ots_check --terrain <route.csv> <terrain.json> [sample tiles]
//   ots_check --georef <route> <terrain.json> [packages...]  a route on the map against the macro network
//   ots_check --geometry-selftest          coordinate frames (WGS84, ECEF, ENU, engine) and alignments
//   ots_check --pack <package dir> <out.otspkg>   a package directory as a ZIP package
//   ots_check --macro <package dir|.otspkg>... [--lang ko_kr] [--geojson out.json]   macroscopic network check (and GeoJSON)
//   ots_check --content-selftest           resource addresses, package sources, manifests, load order
//   ots_check --world-route <world.json> [out.route.json]   a world's drive as a native route
//   ots_check --world-traffic <world.json> <train> <traffic.json> [min]   AI trains on a world run directly
//   ots_check --rail-selftest [route...]   track topology tests, legacy adapter vs TrackNetwork
//   ots_check --graph <route> <train folder> [minutes] [out.txt]   track graph regression record
//   ots_check --safety <route> <train folder> <obey|ack|ignore|redpass> [traffic.json|none] [minutes] [safety.json]
#include "audio/RailNoise.hpp"
#include "audio/TrackSound.hpp"
#include "audio/Ambience.hpp"
#include "util/Image.hpp"
#include "util/Platform.hpp"
#include "audio/SoundCFG.hpp"
#include "audio/VVVF.hpp"
#include "CheckWorld.hpp"
#include "bve/LegacyRouteAdapter.hpp"
#include "content/Address.hpp"
#include "content/Macro.hpp"
#include "content/Package.hpp"
#include "content/Source.hpp"
#include "content/Zip.hpp"
#include "i18n/Catalog.hpp"
#include "rail/Alignment.hpp"
#include "rail/Frame.hpp"
#include "bve/ObjectLibrary.hpp"
#include "bve/Route.hpp"
#include "bve/Train.hpp"
#include "phx/core/Log.hpp"
#include "phx/core/WAV.hpp"
#include "route/NativeRoute.hpp"
#include "sim/Traffic.hpp"
#include "sim/World.hpp"
#include "net/Protocol.hpp"
#include "net/QUIC.hpp"
#include "net/Session.hpp"
#include "net/Voice.hpp"
#include "radio/Radio.hpp"
#include "voice/NLP.hpp"
#include "voice/TTS.hpp"
#include "voice/STT.hpp"

#include <cstring>
#include <set>

#include <thread>
#include <sstream>
#include <unistd.h>
#include <numeric>
#include "terrain/Geo.hpp"
#include "terrain/Terrain.hpp"
#include "util/Paths.hpp"
#include "util/Text.hpp"
#include "util/ThreadPool.hpp"

#include <algorithm>
#include <bit>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <format>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <map>
#include <cstring>
#include <set>
#include <span>
#include <thread>

using namespace ots;

namespace {

using Args = std::span<const std::string_view>; // the mode's own arguments (after the mode flag)

template <class... T>
void print(std::format_string<T...> fmt, T&&... args) {
    std::cout << std::format(fmt, std::forward<T>(args)...);
}

std::filesystem::path pathOf(std::string_view s) { return std::filesystem::path(s); }

double seconds(std::chrono::steady_clock::time_point since) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count(); }

// FNV-1a over quantised values: a regression fingerprint, stable across runs.
struct Fingerprint {
    u64 h = 1469598103934665603ull;
    void bytes(std::span<const std::byte> data) {
        for (std::byte c : data) h = (h ^ u64(c)) * 1099511628211ull;
    }
    template <class T>
    void raw(const T& v) { bytes(std::as_bytes(std::span(&v, 1))); }
    void add(double v) { raw(i64(std::llround(v * 1000.0))); }
    void add(float v) { add(double(v)); }
    void add(std::optional<double> v) { add(v.value_or(-1.0)); }
    void add(u32 v) { raw(v); }
    void add(i32 v) { raw(v); }
    void add(std::size_t v) { raw(u64(v)); }
    void add(std::string_view s) { bytes(std::as_bytes(std::span(s))); add(s.size()); }
    void add(const glm::vec3& v) { add(v.x), add(v.y), add(v.z); }
    void add(const glm::vec4& v) { add(v.x), add(v.y), add(v.z), add(v.w); }
    void add(const glm::dvec3& v) { add(v.x), add(v.y), add(v.z); }
};

// ------------------------------------------------------------------ modes

int vvvf(Args a) {
    auto preset = VVVFPreset::load(pathOf(a[0]));
    if (!preset) return phx::log::error("{}: {}", a[0], preset.error()), 1;
    const double top = (a.size() > 2 ? parseDouble(a[2]).value_or(100.0) : 100.0) / 3.6;
    constexpr int kRate = 44100, kBlock = 441; // 10 ms control steps, like a game frame
    VVVFSynth synth(std::move(*preset), kRate);
    std::vector<std::int16_t> pcm, block(kBlock);
    double v = 0.0;
    std::string lastStage;
    const auto run = [&](int dir, double accel, double duration) {
        for (int i = 0; i < int(duration * 100); ++i) {
            v = std::clamp(v + accel * 0.01, 0.0, top);
            synth.set(v, dir, 1.0);
            synth.render(block);
            pcm.insert(pcm.end(), block.begin(), block.end());
            if (std::string st = dir ? synth.stageName() : "off"; st.substr(0, 5) != lastStage.substr(0, 5) || (st[0] != 'a' && st != lastStage)) {
                phx::log::info("{:6.1f} s {:5.1f} km/h {:6.1f} Hz  {}", double(pcm.size()) / kRate, v * 3.6, synth.fundamentalHz(), st);
                lastStage = st;
            }
        }
    };
    run(1, 0.9, top / 0.9);   // power from standstill to top speed
    run(0, 0.0, 1.5);         // coast
    run(-1, -1.0, top / 1.0); // brake to a stop
    const bool ok = phx::writeWav(pathOf(a[1]), pcm, int(kRate));
    phx::log::info("{}: {:.1f} s written", a[1], double(pcm.size()) / kRate);
    return ok ? 0 : 1;
}

// Builds the terrain, then times a fixed sample of tile / tunnel meshes and prints a checksum.
int terrainCheck(Args a) {
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(a[0]), lib);
    if (!loaded) return phx::log::error("{}", loaded.error()), 1;
    Route& route = loaded->route;
    const auto t0 = std::chrono::steady_clock::now();
    const auto settings = loadTerrainSettings(pathOf(a[1]), route);
    if (!settings) return phx::log::error("{}", settings.error()), 1;
    const auto terrainStats = buildTerrain(route, lib, *settings, pathOf(a[1]).parent_path());
    if (!terrainStats) return phx::log::error("{}", terrainStats.error()), 1;
    const TerrainStats& st = *terrainStats;
    print("setup {:.2f} s: {} tiles, {} tunnels ({:.1f} km), route tunnels {:.1f} km, {} bridges, DEM {} tiles\n", seconds(t0), st.tiles, st.tunnels,
          st.tunnelLength / 1000.0, st.routeTunnelLength / 1000.0, st.bridges, st.demTiles);
    std::vector<std::pair<std::string, ObjectId>> procedural;
    for (ObjectId id = 0; id < lib.size(); ++id)
        if (lib[id].build) procedural.emplace_back(lib[id].path.generic_string(), id);
    std::ranges::sort(procedural);
    const std::size_t want = a.size() > 2 ? std::size_t(std::max(1, parseIntVb6(a[2]).value_or(400))) : 400;
    const std::size_t step = std::max<std::size_t>(1, procedural.size() / want);
    double sum = 0.0;
    std::size_t verts = 0, tris = 0, built = 0;
    const auto t1 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < procedural.size(); i += step) {
        const ObjectId id = procedural[i].second;
        if (!lib.load(id) || !lib[id].mesh) continue;
        for (const SubMesh& p : lib[id].mesh->parts) {
            verts += p.vertices.size(), tris += p.indices.size() / 3;
            for (const MeshVertex& v : p.vertices) sum += v.pos.x + 2.0 * v.pos.y + 3.0 * v.pos.z + v.normal.y;
        }
        lib.releaseMesh(id, true);
        ++built;
    }
    const double ms = seconds(t1) * 1000.0;
    print("built {} meshes in {:.0f} ms ({:.2f} ms each): {} vertices, {} triangles, checksum {:.6e}\n", built, ms, ms / double(built), verts, tris, sum);
    return 0;
}

// Runs AI traffic headless and prints every train once a minute.
int traffic(Args a) {
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(a[0]), lib);
    if (!loaded) return phx::log::error("{}", loaded.error()), 1;
    const Route& route = loaded->route;
    const auto def = loadTrain(pathOf(a[1]), lib);
    if (!def) return phx::log::error("{}", def.error()), 1;
    const auto tc = loadTrafficConfig(pathOf(a[2]));
    if (!tc) return phx::log::error("{}: {}", a[2], tc.error()), 1;
    Simulation sim(route, *def);
    std::deque<TrainDef> defs; // stable addresses
    for (const TrafficEntry& e : tc->trains) {
        const TrainDef* d = &*def;
        if (!e.trainFolder.empty()) {
            auto other = loadTrain(e.trainFolder, lib);
            if (!other) return phx::log::error("{}", other.error()), 1;
            d = &defs.emplace_back(std::move(*other));
        }
        sim.addTraffic(*d, e.options);
    }
    sim.start();
    const double minutes = a.size() > 3 ? parseDouble(a[3]).value_or(30.0) : 30.0;
    const bool drive = a.size() > 4 && a[4] == "drive";
    if (a.size() > 4 && a[4] == "absent") sim.setPlayerPresent(false); // AI traffic alone
    auto report = [&] {
        const int h = int(sim.time / 3600), m = int(std::fmod(sim.time, 3600) / 60), sec = int(std::fmod(sim.time, 60));
        print("{:02}:{:02}:{:02} player {:8.0f} m {:5.1f} km/h", h, m, sec, sim.train->front, sim.train->speed * 3.6);
        if (const auto sig = sim.signalAhead()) print(" (signal {} in {:.0f} m)", sig->aspect, sig->distance);
        print("\n");
        for (const TrafficTrain& t : sim.traffic) {
            using S = TrafficTrain::State;
            const std::string_view state = t.state() == S::Waiting ? "waiting" : t.state() == S::Done ? "done" : "running";
            const TrainSim& tr = t.train();
            const auto at = t.stoppedAt();
            const std::size_t line = t.active() ? sim.lineOf(tr) : 0; // a side track (only shown off rail 0's line)
            print("         {:<10} {:<8} {:8.0f} m {:5.1f} km/h P{} B{}{}{}\n", t.name(), state, tr.front, tr.speed * 3.6, tr.powerNotch, tr.brakeNotch,
                  at ? " at " + route.stations[*at].name : std::string(), line ? " on " + route.signalLines[line].name : std::string());
        }
    };
    report();
    constexpr double dt = 1.0 / 30.0;
    double next = 60.0;
    for (double elapsed = 0; elapsed < minutes * 60.0; elapsed += dt) {
        TrainSim& p = *sim.train;
        if (drive) { // crude driver: obey the limit (signals included), depart on time
            p.reverser = 1;
            const StationProgress* sp = sim.nextStation ? &sim.stations[*sim.nextStation] : nullptr;
            const double lim = sim.speedLimit();
            const auto sig = sim.signalAhead();
            const bool red = sig && sig->aspect == 0 && sig->distance < std::max(150.0, p.speed * p.speed / 1.0);
            const bool waiting = sp && sp->arrived && !sp->departed;
            const bool fast = std::abs(p.speed) > lim - 2.0 / 3.6;
            p.powerNotch = waiting || red || fast ? 0 : p.maxPower();
            p.brakeNotch = waiting || red ? p.maxBrake() : (std::abs(p.speed) > lim ? 3 : 0);
            if (waiting && sim.time >= route.stations[*sim.nextStation].departure.value_or(-1.0)) p.brakeNotch = 0;
        }
        sim.update(dt);
        if (elapsed >= next) next += 60.0, report();
    }
    return 0;
}

// Drives the player train under the built-in train protection with a scripted driver and
// logs every protection event; ends with intervention counts (a regression record).
//   obey     keeps to the line speed, the code speed and the signals: expect no intervention
//   ack      ignores signal speeds but acknowledges alarms and brakes to the code speed
//   ignore   ignores signal speeds and never acknowledges: alarm → emergency
//   redpass  obeys speeds but does not stop at red signals: emergency at the signal
int safetyRun(Args a) {
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(a[0]), lib);
    if (!loaded) return phx::log::error("{}", loaded.error()), 1;
    const Route& route = loaded->route;
    const auto def = loadTrain(pathOf(a[1]), lib);
    if (!def) return phx::log::error("{}", def.error()), 1;
    const std::string_view scenario = a[2];
    if (scenario != "obey" && scenario != "ack" && scenario != "ignore" && scenario != "redpass")
        return phx::log::error("scenario: obey | ack | ignore | redpass"), 1;
    const std::filesystem::path configFile = a.size() > 5 ? pathOf(a[5]) : resolvePath(pathOf(a[1]), "safety.json");
    auto config = configFile.empty() ? Expected<safety::SafetyConfig>(safety::defaultConfig()) : safety::loadConfig(configFile);
    if (!config) return phx::log::error("safety.json: {}", config.error()), 1;
    Simulation sim(route, *def);
    std::deque<TrainDef> defs;
    if (a.size() > 3 && a[3] != "none") {
        const auto tc = loadTrafficConfig(pathOf(a[3]));
        if (!tc) return phx::log::error("{}: {}", a[3], tc.error()), 1;
        for (const TrafficEntry& e : tc->trains) {
            const TrainDef* d = &*def;
            if (!e.trainFolder.empty()) {
                auto other = loadTrain(e.trainFolder, lib);
                if (!other) return phx::log::error("{}", other.error()), 1;
                d = &defs.emplace_back(std::move(*other));
            }
            sim.addTraffic(*d, e.options);
        }
    }
    sim.start();
    sim.onboard = std::make_unique<safety::Onboard>(*config);
    const double minutes = a.size() > 4 ? parseDouble(a[4]).value_or(20.0) : 20.0;
    auto clock = [&] {
        const int s = int(sim.time);
        return std::format("{:02}:{:02}:{:02}", s / 3600, (s / 60) % 60, s % 60);
    };
    constexpr double dt = 1.0 / 30.0, comfort = 0.7; // m/s²
    std::string lastMessage, lastCode;
    bool ackHeld = false;
    for (double elapsed = 0; elapsed < minutes * 60.0; elapsed += dt) {
        TrainSim& p = *sim.train;
        const safety::Display& d = sim.onboard->display();
        const double v = std::abs(p.speed);
        p.reverser = 1;
        // target speed: line speed, then (unless ignored) the code / signal speeds with braking curves
        double target = route.speedLimitAt(p.front) - 3.0 / 3.6;
        double stopAt = std::numeric_limits<double>::infinity(); // distance to the next place to stand
        auto curve = [&](double speedThere, double distance) { return std::sqrt(speedThere * speedThere + 2.0 * comfort * std::max(0.0, distance)); };
        if (scenario == "obey" || scenario == "redpass") {
            if (d.permitted) target = std::min(target, *d.permitted - 6.0 / 3.6);
            // announced lower speed ahead (TVM next block, ATP target). A stop target whose signal
            // has cleared since (ATP point transmission) is approached at the release speed instead.
            const auto ahead = sim.signalAhead();
            const bool stopStillShown = !ahead || ahead->aspect == 0;
            if (d.target && d.targetDistance && *d.target > 6.0 / 3.6)
                target = std::min(target, curve(*d.target - 6.0 / 3.6, *d.targetDistance - 80.0));
            else if (d.target && d.targetDistance && stopStillShown)
                target = std::min(target, curve(0.0, *d.targetDistance - 30.0));
            if (const auto sig = sim.signalAhead()) {
                const double sp = sig->aspect >= 0 && std::size_t(sig->aspect) < route.signalSpeeds.size() ? route.signalSpeeds[std::size_t(sig->aspect)] : 1e9;
                if (sig->aspect == 0 && scenario == "obey") stopAt = std::min(stopAt, sig->distance - 20.0);
                else if (std::isfinite(sp)) target = std::min(target, curve(sp - 5.0 / 3.6, sig->distance - 60.0));
            }
        }
        // stations: stop, open the doors, leave on time
        bool hold = false;
        if (const auto next = sim.nextStation) {
            const Station& st = route.stations[*next];
            StationProgress& sp = sim.stations[*next];
            if (st.stopsHere() && !sp.arrived && sim.distanceToStop(*next) > -4.0) stopAt = std::min(stopAt, sim.distanceToStop(*next)); // overran: go on
            if (sp.arrived && !sp.departed) {
                hold = true;
                if (!sp.doorsOpened) (st.doors < 0 ? p.leftDoorsTarget : p.rightDoorsTarget) = true;
                else if (st.departure && sim.time >= *st.departure - 5.0) p.leftDoorsTarget = p.rightDoorsTarget = false;
            }
        }
        // acknowledge: alarms (ack scenario), zone changes and resets at a standstill (all)
        const bool wantAck = d.ackRequired && (scenario != "ignore" || (d.emergency && v < 0.01) || !d.warning);
        if (wantAck != ackHeld) sim.pluginKey(0, wantAck), ackHeld = wantAck;
        if (scenario == "ack" && d.permitted && v > *d.permitted) target = std::min(target, *d.permitted - 5.0 / 3.6);
        // controls: a stop within reach → brake for exactly that distance; else hold the target speed
        const double notchDecel = std::max(0.05, p.def().spec.deceleration / p.maxBrake());
        if (hold) {
            p.powerNotch = 0, p.brakeNotch = p.maxBrake();
        } else if (v * v / (2.0 * 0.45) >= stopAt - 10.0 || stopAt < 3.0) { // brake build-up lags: start gently, early
            const double need = v * v / (2.0 * std::max(stopAt, 0.3));
            p.powerNotch = 0;
            p.brakeNotch = stopAt < 3.0 && v < 0.3 ? p.maxBrake() : std::clamp(int(std::ceil(need / notchDecel)), v < 0.01 ? p.maxBrake() : 1, p.maxBrake());
            if (stopAt > 3.0 && v < 2.0) p.brakeNotch = 0, p.powerNotch = 1; // creep up to the stop
        } else {
            const double excess = v - target;
            p.powerNotch = v < target - 2.0 / 3.6 ? p.maxPower() : 0;
            p.brakeNotch = excess > 0 ? std::clamp(int(std::ceil(excess / (1.0 / 3.6) * p.maxBrake() / 4.0)), 1, p.maxBrake()) : 0;
        }
        if (scenario == "ack" && d.permitted && v > *d.permitted) p.brakeNotch = std::max(p.brakeNotch, 3); // keeps braking once alarmed
        sim.update(dt);
        if (d.message != lastMessage || d.code != lastCode) {
            print("{} {:8.1f} m {:5.1f} km/h {:<6} {:<4} {}{}\n", clock(), p.front, v * 3.6, sim.onboard->active() ? safety::label(*sim.onboard->active()) : "-",
                  d.code, d.message, d.braking ? (d.emergency ? " [EB]" : " [B]") : "");
            lastMessage = d.message, lastCode = d.code;
        }
        if (p.front > route.endPosition() - 200.0) break;
    }
    if (std::getenv("OTS_SAFETY_DEBUG")) {
        const auto sig = sim.signalAhead();
        const auto n = sim.nextStation;
        print("debug: signal {} aspect {} in {:.0f} m; next station {} arrived {} doors {} departed {}; doors L{} R{}\n", sig ? int(sig->section) : -1,
              sig ? sig->aspect : -1, sig ? sig->distance : 0.0, n ? int(*n) : -1, n && sim.stations[*n].arrived, n && sim.stations[*n].doorsOpened,
              n && sim.stations[*n].departed, sim.train->leftDoors, sim.train->rightDoors);
    }
    print("end {} at {:.0f} m, {:.1f} km/h: {} interventions, {} emergency\n", clock(), sim.train->front, sim.train->speed * 3.6,
          sim.onboard->interventions, sim.onboard->emergencies);
    return 0;
}

int sounds(Args a) {
    TrainSoundFiles sounds;
    const bool loaded = loadTrainSounds(pathOf(a[0]), sounds);
    std::set<std::filesystem::path> files;
    const auto indexed = [&](std::string_view section, const auto& entries) {
        phx::log::info("[{}] {} sounds", section, entries.size());
        for (const auto& entry : entries) files.insert(entry.second);
    };
    const auto named = [&](std::string_view section, std::initializer_list<const std::filesystem::path*> entries) {
        unsigned count = 0;
        for (const auto* path : entries)
            if (!path->empty()) ++count, files.insert(*path);
        phx::log::info("[{}] {} sounds", section, count);
    };
    indexed("Run", sounds.run);
    indexed("Flange", sounds.flange);
    indexed("Motor", sounds.motor);
    indexed("Switch", sounds.pointSwitch);
    indexed("Ats", sounds.ats);
    named("Brake", {&sounds.bcReleaseHigh, &sounds.bcRelease, &sounds.bcReleaseFull, &sounds.emergency, &sounds.emergencyRelease, &sounds.bpDecomp});
    named("Compressor", {&sounds.compressorAttack, &sounds.compressorLoop, &sounds.compressorRelease});
    named("Suspension", {&sounds.springLeft, &sounds.springRight});
    named("Horn", {&sounds.hornPrimary, &sounds.hornPrimaryStart, &sounds.hornPrimaryLoop, &sounds.hornPrimaryEnd, &sounds.hornSecondary,
                   &sounds.hornSecondaryStart, &sounds.hornSecondaryLoop, &sounds.hornSecondaryEnd, &sounds.hornMusic, &sounds.hornMusicStart,
                   &sounds.hornMusicLoop, &sounds.hornMusicEnd});
    named("Door", {&sounds.doorOpenLeft, &sounds.doorOpenRight, &sounds.doorCloseLeft, &sounds.doorCloseRight});
    named("Buzzer", {&sounds.buzzerCorrect});
    named("Pilot Lamp", {&sounds.pilotLampOn, &sounds.pilotLampOff});
    named("Brake Handle", {&sounds.brakeApply, &sounds.brakeApplyFast, &sounds.brakeRelease, &sounds.brakeReleaseFast, &sounds.brakeMin, &sounds.brakeMax});
    named("Master Controller", {&sounds.powerUp, &sounds.powerUpFast, &sounds.powerDown, &sounds.powerDownFast, &sounds.powerMin, &sounds.powerMax});
    named("Reverser", {&sounds.reverserOn, &sounds.reverserOff});
    named("Breaker", {&sounds.breakerOn, &sounds.breakerOff});
    named("Others", {&sounds.noise, &sounds.shoe, &sounds.halt});
    for (const auto& warning : sounds.warnings) phx::log::warn("{}", warning);
    if (!loaded) phx::log::error("{}: no sound.cfg or BVE2 sound files found", a[0]);
    bool ok = loaded;
    for (const auto& file : files) {
        phx::PCMMono16 pcm;
        std::string error;
        if (phx::loadWav(file, pcm, error)) {
            phx::log::info("{}: {} Hz, {:.3f} s, ok", file.string(), pcm.sampleRate, pcm.duration());
        } else {
            phx::log::error("{}: 0 Hz, 0.000 s, error: {}", file.string(), error);
            ok = false;
        }
    }
    return ok ? 0 : 1;
}

// Fixed-step determinism: the same route, train and inputs run twice must give the same state
// hash at every tick; also exercises remote players and dispatcher orders.
int determinism(Args a) {
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(a[0]), lib);
    if (!loaded) return phx::log::error("{}", loaded.error()), 1;
    const Route& route = loaded->route;
    const auto def = loadTrain(pathOf(a[1]), lib);
    if (!def) return phx::log::error("{}", def.error()), 1;
    constexpr int kTicks = 60 * 120;
    bool holdWrong = false;
    auto run = [&](std::vector<u64>& hashes) {
        Simulation sim(route, *def);
        sim.start();
        PlayerTrain& remote = sim.addPlayer(7, "remote", *def);
        double remoteFront = sim.train->front + 3000.0;
        for (int i = 0; i < kTicks; ++i) {
            TrainSim& p = *sim.train;
            p.reverser = 1;
            p.powerNotch = i < 60 * 40 ? p.maxPower() : 0;
            p.brakeNotch = i >= 60 * 90 ? p.maxBrake() : 0;
            if (i == 60 * 10 && !sim.sections.empty()) sim.dispatch(sim.sections.size() / 2, DispatchOrder::Hold, 40.0 / 3.6);
            if (i % 2 == 0) { // 30 Hz remote states
                remoteFront += 20.0 / 30.0;
                sim.pushRemoteState(remote.id, {sim.tick, remoteFront, 20.0});
            }
            sim.step();
            if (i == 60 * 10 && !sim.sections.empty()) {
                const Section& held = sim.sections[sim.sections.size() / 2];
                if (!held.aspects.empty() && held.currentAspect != held.aspects.front()) phx::log::error("determinism: dispatcher hold not at danger"), holdWrong = true;
            }
            hashes.push_back(sim.stateHash());
        }
        return std::pair{sim.train->front, sim.player(7)->train->front};
    };
    std::vector<u64> h1, h2;
    const auto [f1, r1] = run(h1);
    const auto [f2, r2] = run(h2);
    const auto diff = std::ranges::mismatch(h1, h2);
    if (diff.in1 != h1.end()) return phx::log::error("determinism: diverged at tick {}", diff.in1 - h1.begin() + 1), 1;
    if (holdWrong) return 1; // (logged above)
    phx::log::info("determinism: {} ticks identical, player {:.1f} m, remote {:.1f} m (hash {:016x})", kTicks, f1, r1, h1.back());
    return 0;
}

// Track graph regression record (docs/railway-world-architecture-spec.md, A0): the graph as
// built and, for a few fixed drives, the train's position, edge chain and coordinate epoch.
// Numbers are written as their IEEE bit patterns (hex) next to a readable value, so two records
// of the same binary on the same input are byte-identical; records of different builds or
// platforms are not expected to be.
std::string graphRecord(const Route& route, const TrainDef& def, double minutes) {
    std::string out;
    auto line = [&](std::string s) { out += s, out += '\n'; };
    auto num = [](double v) { return std::format("{:016x}({:.3f})", std::bit_cast<u64>(v), v); };
    const TrackNetwork& net = route.network;
    line("# ots-graph 3"); // 2: main= (rail 0 track position of the leading end, edge based), rh= (routeHeading); 3: no epoch (no re-basing)
    line(std::format("graph edges={} nodes={} switches={} foulings={} sections={} stations={} lines={} loosejoins={} looseends={}", net.edges.size(),
                     net.nodes.size(), net.switches.size(), net.foulings.size(), route.sections.size(), route.stations.size(), route.branches.size() + 1,
                     net.looseJoins.size(), net.looseEnds.size()));
    for (std::size_t i = 0; i < net.edges.size(); ++i) {
        const TrackEdge& e = net.edges[i];
        line(std::format("edge {} line={} s0={} s1={} n0={} n1={} {} offset={}", i, e.line, num(e.s0), num(e.s1), e.node0, e.node1,
                         e.connecting() ? "lead" : e.path ? "surveyed" : "parallel", num(e.offsetAt(e.s0))));
    }
    for (std::size_t i = 0; i < net.nodes.size(); ++i) {
        const TrackNode& n = net.nodes[i];
        std::string m, p;
        for (const u32 e : n.minus) m += std::format(" {}", e);
        for (const u32 e : n.plus) p += std::format(" {}", e);
        line(std::format("node {} line={} s={} offset={} minus=[{} ] plus=[{} ]", i, n.line, num(n.s), num(n.offset), m, p));
    }
    for (std::size_t i = 0; i < net.switches.size(); ++i) {
        const TrackSwitch& sw = net.switches[i];
        std::string o;
        for (const u32 e : sw.options) o += std::format(" {}", e);
        line(std::format("switch {} node={} dir={:+d} options=[{} ] initial={} clearance={}", i, sw.node, sw.dir, o, sw.initial, num(sw.clearance)));
    }
    // next() for every edge end with every position of the switch met there
    for (u32 e = 0; e < net.edges.size(); ++e)
        for (const int dir : {1, -1}) {
            const auto sw = net.switchAhead(e, dir);
            const std::size_t positions = sw ? net.switches[*sw].options.size() : 1;
            for (std::size_t p = 0; p < positions; ++p) {
                std::vector<u8> pos(net.switches.size(), 0);
                if (sw) pos[*sw] = u8(p);
                const auto st = net.next(e, dir, &pos);
                line(std::format("next {} {:+d} pos={} -> {}", e, dir, p, st ? std::format("{} {:+d}", st->edge, st->dir) : std::string("end")));
            }
        }
    for (std::size_t i = 0; i < route.sections.size(); ++i) {
        const Section& s = route.sections[i];
        line(std::format("section {} line={} dir={:+d} reverse={} at={}", i, s.line, int(s.dir), s.reverse, num(s.trackPos)));
    }

    // drives: the switches set as a scenario says, a simple driver (as fast as allowed up to
    // 45 km/h), at a buffer stop the driver changes ends and runs back
    struct Scenario {
        std::string name;
        std::function<bool(const TrackSwitch&, const TrackNode&)> reverse; // switches thrown at the start
    };
    auto onLine = [&](const TrackSwitch& sw, u32 line) {
        return std::ranges::any_of(sw.options, [&](u32 e) { return net.edges[e].line == line; });
    };
    const std::vector<Scenario> scenarios{
        {"through", [](const TrackSwitch&, const TrackNode&) { return false; }},
        // over the crossovers to the other track and back (facing switches running towards larger s)
        {"crossover", [&](const TrackSwitch& sw, const TrackNode& n) { return n.line == 0 && sw.dir > 0 && !onLine(sw, 1) && !onLine(sw, 2); }},
        // onto the first other line, to its buffer stop and back the same way
        {"branch", [&](const TrackSwitch& sw, const TrackNode& n) { return n.line == 0 && onLine(sw, 1); }},
        // onto the first other line, back from its buffer stop over the second (a wye): onto
        // rail 0's line again elsewhere, so the train coordinate is re-based
        {"wye", [&](const TrackSwitch& sw, const TrackNode&) { return onLine(sw, 1) && (sw.dir > 0 || onLine(sw, 2)); }},
        // over the first crossover to the other track, round the third line (a balloon loop) and
        // back along that track the other way without changing ends (the train coordinate then
        // runs against rail 0's), over the crossover again onto the first track
        {"loop", [&](const TrackSwitch& sw, const TrackNode& n) {
             const bool firstCrossover = n.line == 0 && !onLine(sw, 1) && !onLine(sw, 2) && !onLine(sw, 3) && n.s < 1100.0;
             return firstCrossover || (n.line == 0 && sw.dir > 0 && onLine(sw, 3) && n.s > 2350.0); // the loop's start, not its end
         }},
    };
    const int ticks = int(minutes * 60.0 / Simulation::kStep);
    for (const Scenario& sc : scenarios) {
        Simulation sim(route, def);
        sim.start();
        for (std::size_t i = 0; i < net.switches.size(); ++i)
            if (sc.reverse(net.switches[i], net.nodes[net.switches[i].node])) {
                const bool ok = sim.setSwitch(i, true);
                line(std::format("{} throw {} {}", sc.name, i, ok ? "ok" : "refused"));
            }
        TrainSim& t = *sim.train;
        std::string lastChain, lastStations;
        bool turned = false, reversedChecked = false;
        for (int k = 0; k <= ticks; ++k) {
            const double limit = std::min({sim.speedLimit(), t.trackSpeedLimit(), 45.0 / 3.6});
            const double v = std::abs(t.speed);
            if (t.atBufferStop && v < 1e-3 && !turned) {
                t.reverser = 0, t.powerNotch = 0, t.brakeNotch = t.maxBrake();
                const bool ok = t.changeEnds();
                line(std::format("{} t={} change-ends {}", sc.name, k, ok ? "ok" : "refused"));
                turned = ok;
            } else {
                t.reverser = 1;
                t.powerNotch = v < limit - 1.5 ? t.maxPower() : 0;
                t.brakeNotch = v > limit + 0.5 ? std::max(1, t.maxBrake() / 2) : 0;
            }
            std::string chain;
            for (const TrainLink& l : t.links()) chain += std::format(" {}{:+d}", l.edge, l.dir);
            std::string st;
            for (const StationProgress& p : sim.stations) st += std::format("{}{}{}", int(p.arrived), int(p.departed), int(p.passed));
            if (!sim.branchStations.empty()) { // stations on other lines (none: the record is as before)
                st += std::format("|{}", sim.nextBranchStation ? std::format("next{}", *sim.nextBranchStation) : std::string("-"));
                for (const StationProgress& p : sim.branchStations) st += std::format(" {}{}{}", int(p.arrived), int(p.departed), int(p.passed));
            }
            const bool changed = chain != lastChain || st != lastStations;
            if (changed || k % 60 == 0)
                line(std::format("{} t={}{} front={} v={} heading={:+d} lead={} main={} rh={:+d} buffer={} chain=[{} ] stations={}", sc.name, k, changed ? "*" : "",
                                 num(t.front), num(t.speed), t.heading, t.leadLine(), t.mainPosition(t.lead()) ? num(*t.mainPosition(t.lead())) : std::string("-"),
                                 t.routeHeading(), int(t.atBufferStop), chain, st));
            lastChain = std::move(chain), lastStations = std::move(st);
            // the first time the train coordinate, wholly on rail 0's line, is no longer rail 0's
            // track position (against it after a loop, offset after a wye): moving a copy of the
            // train by its ends in rail 0's track positions lands them there
            const auto leadLink = t.linkAt(t.lead());
            if (leadLink && (leadLink->dir < 0 || leadLink->k != 0.0) && !reversedChecked && !t.onBranch() && t.mainPosition(t.front) && t.mainPosition(t.rear())) {
                reversedChecked = true;
                TrainSim copy = t;
                const auto [lo, hi] = copy.routeExtent();
                copy.placeRouteEnd(true, hi - 2.0);
                const double hi2 = copy.routeExtent().second;
                copy.placeRouteEnd(false, lo - 3.0);
                const double lo2 = copy.routeExtent().first;
                const bool ok = std::abs(hi2 - (hi - 2.0)) < 1e-6 && std::abs(lo2 - (lo - 3.0)) < 1e-6;
                line(std::format("{} t={} coordinate dir {:+d} k {}: placeRouteEnd {}", sc.name, k, leadLink->dir, num(leadLink->k), ok ? "ok" : "FAIL"));
            }
            sim.step();
        }
        line(std::format("{} end hash={:016x}", sc.name, sim.stateHash()));
    }
    return out;
}

int graph(Args a) {
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(a[0]), lib);
    if (!loaded) return phx::log::error("{}", loaded.error()), 1;
    const auto def = loadTrain(pathOf(a[1]), lib);
    if (!def) return phx::log::error("{}", def.error()), 1;
    double minutes = 6.0;
    if (a.size() > 2) {
        const std::string m(a[2]);
        try {
            minutes = std::stod(m);
        } catch (...) {
            return phx::log::error("graph: minutes '{}' is not a number", m), 1;
        }
    }
    const std::string first = graphRecord(loaded->route, *def, minutes);
    const std::string second = graphRecord(loaded->route, *def, minutes);
    if (first != second) return phx::log::error("graph: two runs of the same input differ"), 1;
    if (first.find(" FAIL") != std::string::npos) return phx::log::error("graph: a check in the record failed (FAIL)"), 1;
    if (a.size() > 3) {
        std::ofstream f{std::filesystem::path(a[3]), std::ios::binary};
        f << first;
        if (!f) return phx::log::error("graph: cannot write {}", a[3]), 1;
        phx::log::info("graph: {} lines written to {}", std::ranges::count(first, '\n'), a[3]);
    } else {
        std::cout << first;
    }
    return 0;
}

// Content foundations (docs/railway-world-architecture-spec.md B1): resource addresses and
// selectors, the address table, package paths and directory sources, manifests, load order.
int contentSelftest(Args) {
    using namespace content;
    int fails = 0;
    auto expect = [&](bool ok, std::string_view what) {
        if (!ok) ++fails;
        (ok ? phx::log::info("content: ok   {}", what) : phx::log::error("content: FAIL {}", what));
    };
    // addresses
    for (const std::string_view good : {"kr.national.station.guro", "kr.national.station.guro:edge.e001", "kr.national.station.guro:platform.01",
                                        "kr.national.station.guro:edge.e001@125.5", "kp.national.station.pyongyang", "zz.fiction.line.a_1"}) {
        const auto a = parseAddress(good);
        expect(a && a->str() == good, std::format("valid, canonical: {}", good));
    }
    for (const std::string_view badText : {"kr.national.station", "kr.national.station.guro.x", "KR.national.station.guro", "kr.national.station.Guro",
                                           "kr.national.station.gu ro", "kr.national.station._guro", "kr.national.station.guro:edge", "kr.national.station.guro:wagon.e1",
                                           "kr.national.station.guro@12", "kr.national.station.guro:signal.s1@12", "kr.national.station.guro:edge.e1@1.2345",
                                           "kr.national.station.guro:edge.e1@1000000000", "kor.national.station.guro", "kr.national.station.guro:edge.-1",
                                           " kr.national.station.guro", "kr..station.guro"})
        expect(!parseAddress(badText), std::format("refused: '{}'", badText));
    {
        const auto a = parseAddress("kr.national.station.guro:edge.e001@125.500"), b = parseAddress("kr.national.station.guro:edge.e001@10.000");
        expect(a && a->str() == "kr.national.station.guro:edge.e001@125.5" && a->offsetMm == 125500, "offset 125.500 → 125.5 (125500 mm)");
        expect(b && b->str() == "kr.national.station.guro:edge.e001@10", "offset 10.000 → 10");
        expect(parseAddress(std::string(256, 'a')).hasValue() == false, "longer than 255 refused");
    }
    // selectors and the table
    AddressTable table;
    const std::vector<std::string> names{"kr.national.station.seoul", "kr.national.station.guro", "kr.national.yard.daejeon", "kr.national.line.gyeongbu",
                                         "kp.national.station.pyongyang", "jp.national.station.tokyo", "kr.national.station.guro:signal.s001",
                                         "kr.national.station.guro:signal.s002", "kr.national.station.guro:edge.e001", "kr.hanrail.station.guro"};
    for (u32 i = 0; i < names.size(); ++i) table.add(*parseAddress(names[i]), i);
    expect(table.seal().hasValue(), "table seals");
    auto selected = [&](std::string_view sel) {
        std::vector<std::string> out;
        if (const auto s = parseSelector(sel))
            for (const u32 v : table.select(*s)) out.push_back(names[v]);
        std::ranges::sort(out);
        return out;
    };
    expect(selected("kr.national.station.*") == std::vector<std::string>{"kr.national.station.guro", "kr.national.station.seoul"}, "kr.national.station.*");
    expect(selected("*.*.station.guro") == std::vector<std::string>{"kr.hanrail.station.guro", "kr.national.station.guro"}, "*.*.station.guro (namespaces apart)");
    expect(selected("*.*.yard.*") == std::vector<std::string>{"kr.national.yard.daejeon"}, "*.*.yard.*");
    expect(selected("kr.national.station.guro:signal.*") == std::vector<std::string>{"kr.national.station.guro:signal.s001", "kr.national.station.guro:signal.s002"},
           "kr.national.station.guro:signal.*");
    expect(selected("kr.*.*.*").size() == 5, "kr.*.*.* (primary addresses only)");
    expect(!parseSelector("kr.national.station.guro:edge.e1@3") && !parseSelector("kr.national.station") && !parseSelector("kr.national.station.guro:wagon.*"),
           "bad selectors refused");
    expect(table.find(*parseAddress("kr.national.station.guro:edge.e001@5")) == 8u && !table.find(*parseAddress("kr.national.station.anyang")), "find (offset ignored)");
    {
        AddressTable dup;
        dup.add(*parseAddress("kr.national.station.guro"), 0), dup.add(*parseAddress("kr.national.station.guro"), 1);
        const auto r = dup.seal();
        expect(!r && r.error().find("kr.national.station.guro") != std::string::npos, "an address defined twice is refused");
    }
    // package paths and a directory source
    for (const std::string_view good : {"manifest.json", "facilities/guro/topology.json", "lang/ko_kr.json"}) expect(isPackagePath(good), std::format("package path {}", good));
    for (const std::string_view badPath : {"", "/etc/passwd", "../x", "a/../../x", "a\\b", "c:/x", "a//b", "./a", "a/"}) expect(!isPackagePath(badPath), std::format("refused path '{}'", badPath));
    {
        namespace fs = std::filesystem;
        const fs::path dir = fs::temp_directory_path() / std::format("ots-content-selftest-{}", std::chrono::steady_clock::now().time_since_epoch().count());
        fs::create_directories(dir / "pkg/facilities/guro");
        std::ofstream(dir / "pkg/manifest.json") << "{}";
        std::ofstream(dir / "pkg/facilities/guro/topology.json") << "[1]";
        std::ofstream(dir / "secret.txt") << "outside";
        std::error_code ec;
        fs::create_symlink(dir / "secret.txt", dir / "pkg/leak.json", ec);
        const DirSource src(dir / "pkg");
        const auto files = src.list();
        expect(files && std::ranges::find(*files, "facilities/guro/topology.json") != files->end() && std::ranges::find(*files, "manifest.json") != files->end(),
               "a directory source lists its files");
        expect(src.read("facilities/guro/topology.json").hasValue() && *src.read("facilities/guro/topology.json") == "[1]", "reads a file");
        expect(!src.read("../secret.txt"), "refuses ../");
        if (!ec) expect(!src.read("leak.json"), "refuses a symbolic link out of the package");
        fs::remove_all(dir, ec);
    }
    // manifests
    auto manifest = [](std::string_view text) {
        const auto j = JSON::parse(text);
        return j ? parseManifest(*j) : Expected<Manifest>(Unexpected(j.error()));
    };
    {
        const auto m = manifest(R"({"format": "ots-package", "formatVersion": 1, "id": "kr.national.package.guro_infra", "version": "1.2.0", "type": "infrastructure",
            "defaultLocale": "ko_kr", "provides": ["kr.national.station.guro"], "extends": [{"resource": "kr.national.station.seoul", "components": ["platforms"]}],
            "requires": [{"id": "kr.national.package.korea_macro", "version": ">=1.0.0 <2.0.0"}], "schema": {"topology": 1}})");
        expect(m && m->provides.size() == 1 && m->extends.size() == 1 && m->requires_.size() == 1 && m->version == Version{1, 2, 0} && m->schema.at("topology") == 1,
               "a full manifest");
        expect(!manifest(R"({"format": "ots-package", "formatVersion": 2, "id": "kr.national.package.a", "version": "1.0.0", "type": "macro"})"), "formatVersion 2 refused");
        expect(!manifest(R"({"format": "ots-package", "formatVersion": 1, "id": "kr.national.station.a", "version": "1.0.0", "type": "macro"})"), "a non-package id refused");
        expect(!manifest(R"({"format": "ots-package", "formatVersion": 1, "id": "kr.national.package.a", "version": "1.0", "type": "macro"})"), "version 1.0 refused");
        expect(!manifest(R"({"format": "ots-package", "formatVersion": 1, "id": "kr.national.package.a", "version": "1.0.0", "type": "mods"})"), "unknown type refused");
        expect(!manifest(R"({"format": "ots-package", "formatVersion": 1, "id": "kr.national.package.a", "version": "1.0.0", "type": "macro",
            "provides": ["kr.national.station.a:edge.e1"]})"), "a detailed object as a provided resource refused");
    }
    // load order
    {
        auto pkg = [](std::string id, std::string version, std::vector<std::pair<std::string, std::string>> req, std::vector<std::string> provides = {}) {
            Manifest m;
            m.id = *parseAddress(id), m.version = *parseVersion(version), m.type = "infrastructure";
            for (const auto& [r, range] : req) m.requires_.push_back({*parseAddress(r), *parseVersionRange(range)});
            for (const std::string& p : provides) m.provides.push_back(*parseAddress(p));
            return m;
        };
        auto ids = [](const std::vector<Manifest>& ms, const Resolution& r) {
            std::string s;
            for (const std::size_t i : r.order) s += ms[i].id.name + " ";
            return s;
        };
        const std::vector<Manifest> ok{pkg("kr.national.package.c", "1.0.0", {{"kr.national.package.a", ">=1.0.0"}}),
                                       pkg("kr.national.package.b", "1.0.0", {{"kr.national.package.a", ">=1.0.0 <2.0.0"}}), pkg("kr.national.package.a", "1.5.0", {})};
        const Resolution r = resolvePackages(ok);
        expect(r.problems.empty() && ids(ok, r) == "a b c ", std::format("dependencies first, ties by address: {}", ids(ok, r)));
        const std::vector<Manifest> broken{pkg("kr.national.package.a", "2.0.0", {}), pkg("kr.national.package.b", "1.0.0", {{"kr.national.package.a", "<2.0.0"}}),
                                           pkg("kr.national.package.c", "1.0.0", {{"kr.national.package.b", ">=1.0.0"}}),
                                           pkg("kr.national.package.d", "1.0.0", {{"kr.national.package.missing", ">=1.0.0"}}),
                                           pkg("kr.national.package.e", "1.0.0", {{"kr.national.package.f", ">=1.0.0"}}),
                                           pkg("kr.national.package.f", "1.0.0", {{"kr.national.package.e", ">=1.0.0"}})};
        const Resolution rb = resolvePackages(broken);
        expect(ids(broken, rb) == "a " && rb.problems.size() >= 4, std::format("version, missing, dependents, cycle left out (loaded: {}; {} problems)", ids(broken, rb), rb.problems.size()));
        const std::vector<Manifest> clash{pkg("kr.national.package.a", "1.0.0", {}, {"kr.national.station.guro"}),
                                          pkg("kr.hanrail.package.b", "1.0.0", {}, {"kr.national.station.guro"}), pkg("kr.national.package.c", "1.0.0", {})};
        const Resolution rc = resolvePackages(clash);
        expect(ids(clash, rc) == "c " && !rc.problems.empty(), "two packages providing one resource: both left out");
    }
    // the macroscopic network (B2)
    {
        expect(std::abs(geodesicDistance(0.0, 0.0, 0.0, 1.0) - 111319.4908) < 0.01, std::format("WGS84: 1° of longitude on the equator {:.4f} m", geodesicDistance(0.0, 0.0, 0.0, 1.0)));
        expect(std::abs(geodesicDistance(0.0, 0.0, 1.0, 0.0) - 110574.3886) < 0.01, std::format("WGS84: 1° of latitude from the equator {:.4f} m", geodesicDistance(0.0, 0.0, 1.0, 0.0)));
        auto check = [&](std::string_view macro, std::string_view lines) {
            MacroNetwork net;
            Report r;
            if (const auto j = JSON::parse(macro)) readMacro(*j, "macro.json", net, r);
            if (const auto j = JSON::parse(lines)) readLines(*j, "lines.json", net, r);
            validate(net, r);
            return r;
        };
        auto has = [](const std::vector<std::string>& v, std::string_view what) { return std::ranges::any_of(v, [&](const std::string& s) { return s.find(what) != std::string::npos; }); };
        const std::string u1 = "00000000-0000-4000-8000-000000000001", u2 = "00000000-0000-4000-8000-000000000002", u3 = "00000000-0000-4000-8000-000000000003";
        const std::string facilities = std::format(R"("facilities": [{{"id": "zz.t.station.a", "uuid": "{}", "position": {{"lla": [0, 0, 0]}}}},
                                                                     {{"id": "zz.t.station.b", "uuid": "{}", "position": {{"lla": [0, 0.01, 0]}}}}])", u1, u2);
        const Report good = check(std::format(R"({{{}, "links": [{{"id": "zz.t.section.ab", "uuid": "{}", "a": "zz.t.station.a", "b": "zz.t.station.b", "lengthM": 1200}}]}})", facilities, u3),
                                  R"({"lines": []})");
        expect(good.ok() && good.warnings.empty(), "a small network is clean");
        const Report shortLink = check(std::format(R"({{{}, "links": [{{"id": "zz.t.section.ab", "uuid": "{}", "a": "zz.t.station.a", "b": "zz.t.station.b", "lengthM": 900}}]}})", facilities, u3), "{}");
        expect(has(shortLink.errors, "shorter than the distance"), "a link shorter than its ends' distance");
        const Report loose = check(std::format(R"({{{}, "links": [{{"id": "zz.t.section.ac", "uuid": "{}", "a": "zz.t.station.a", "b": "zz.t.station.c"}}]}})", facilities, u3), "{}");
        expect(has(loose.errors, "is not a facility") && has(loose.warnings, "no link"), "a link to an undefined facility; an unlinked facility");
        const Report noUuid = check(R"({"facilities": [{"id": "zz.t.station.a", "position": {"lla": [0, 0]}}, {"id": "zz.t.station.b", "uuid": "X", "position": {"lla": [0, 0]}}]})", "{}");
        expect(has(noUuid.errors, "no uuid") && has(noUuid.errors, "not 8-4-4-4-12"), "a missing or malformed uuid");
        const Report dupUuid = check(std::format(R"({{"facilities": [{{"id": "zz.t.station.a", "uuid": "{0}", "position": {{"lla": [0, 0]}}}}, {{"id": "zz.t.station.b", "uuid": "{0}", "position": {{"lla": [0, 0]}}}}]}})", u1), "{}");
        expect(has(dupUuid.errors, "given to both"), "one uuid on two resources");
        const Report badLines = check(std::format(R"({{{}}})", facilities),
                                      std::format(R"({{"lines": [{{"id": "zz.t.line.m", "uuid": "{}", "kind": "main", "parent": "zz.t.line.x", "facilities": ["zz.t.station.a", "zz.t.station.z"]}},
                                                                   {{"id": "zz.t.line.c", "uuid": "{}", "kind": "connector", "facilities": ["zz.t.station.a"],
                                                                     "connections": [{{"line": "zz.t.line.m", "facility": "zz.t.station.b"}}]}}]}})", u1, u2));
        expect(has(badLines.errors, "only a branch line has a parent") && has(badLines.errors, "is not defined") && has(badLines.errors, "at least two lines") &&
                   has(badLines.errors, "not one of its facilities") && has(badLines.errors, "uuid " + u1),
               "line checks: parent, facilities, connector, connection facility (and the uuid clash with a facility)");
    }
    // display names (B4)
    {
        i18n::Catalog cat;
        std::vector<std::string> problems;
        auto lang = [&](std::string_view locale, std::string_view text) { cat.add(locale, *JSON::parse(text), std::string(locale), problems); };
        lang("ko_kr", R"({"zz.t.station.a": "가", "zz.t.station.a#official": "가역", "zz.t.station.b": "나"})");
        lang("en_us", R"({"zz.t.station.a": "A", "zz.t.station.c": "C"})");
        lang("en_gb", R"j({"zz.t.station.d": "D (GB)"})j");
        lang("ja_jp", R"({"zz.t.station.e": "ホ"})");
        cat.addDefaultLocale("ja_jp");
        const Address a = *parseAddress("zz.t.station.a"), b = *parseAddress("zz.t.station.b"), c = *parseAddress("zz.t.station.c"), d = *parseAddress("zz.t.station.d"),
                      e = *parseAddress("zz.t.station.e"), z = *parseAddress("zz.t.station.zulu");
        cat.select("ko_kr");
        expect(cat.name(a) == "가" && cat.name(a, "official") == "가역" && cat.name(b, "official") == "나", "selected locale, a variant, a missing variant");
        expect(cat.name(e) == "ホ" && cat.name(c) == "C" && cat.name(z) == "zulu", "fallback: package default, then en_us, then the address name");
        lang("ko_kr", R"({"zz.t.station.g": "지"})");
        lang("en_us", R"({"zz.t.station.g#official": "G Station"})");
        expect(cat.name(*parseAddress("zz.t.station.g"), "official") == "지", "a variant only in another language: the plain name in the selected language first");
        cat.select("en_us");
        expect(cat.name(a) == "A" && cat.name(d) == "D (GB)", "en_us; the same language's other region (en_gb)");
        expect(cat.name(b) == "b", "no name in any reachable language: the address name (ko_kr is no fallback for en_us)");
        lang("ko_kr", R"j({"zz.t.station.a": "가(개정)"})j"); // a later package replaces a string
        cat.select("ko_kr");
        expect(cat.name(a) == "가(개정)", "a later language file replaces a string");
        problems.clear();
        lang("ko_kr", R"({"zz.t.station.a@3": "x", "ZZ.t.station.a": "x", "zz.t.station.a#Bad": "x", "zz.t.station.a#x": 3, "zz.t.station.f": "ok"})");
        lang("korean", R"({})");
        expect(problems.size() == 5 && cat.name(*parseAddress("zz.t.station.f")) == "ok", std::format("bad keys, values and locales reported ({}), good ones kept", problems.size()));
    }
    // ZIP packages (B5)
    {
        const std::vector<std::pair<std::string, std::string>> files{{"manifest.json", "{\"a\": 1}"}, {"lang/ko_kr.json", "{}"}, {"zz/evil.json", "x"}};
        const auto zip = makeZip(files);
        expect(zip && makeZip(files) && *makeZip(files) == *zip, "the same files give the same archive bytes");
        auto open = [&](std::string bytes, ZipLimits limits = {}) { return ZipSource::fromBytes(std::move(bytes), "test.otspkg", limits); };
        if (zip) {
            const auto z = open(*zip);
            expect(z && (*z)->list() && *(*z)->list() == std::vector<std::string>{"lang/ko_kr.json", "manifest.json", "zz/evil.json"} &&
                       *(*z)->read("manifest.json") == "{\"a\": 1}",
                   "an archive lists and reads its files");
            // the same archive with a name changed in place to leave the package
            auto patched = [&](std::string from, std::string to) {
                std::string b2 = *zip;
                for (std::size_t at = b2.find(from); at != std::string::npos; at = b2.find(from, at + 1)) b2.replace(at, from.size(), to);
                return b2;
            };
            expect(!open(patched("zz/evil.json", "../evil.json")), "'../' in an entry refused");
            expect(!open(patched("zz/evil.json", "/zz/evil.jso")), "an absolute entry refused");
            expect(!open(patched("zz/evil.json", "zz\\evil.json")), "a backslash entry refused");
            const auto twice = makeZip({{"Manifest.json", "1"}, {"manifest.json", "2"}});
            expect(twice && !open(*twice), "names equal but for case refused");
            // a symbolic link: Unix host, S_IFLNK in the central directory's external attributes
            std::string link = *zip;
            for (std::size_t at = link.find("PK\x01\x02"); at != std::string::npos; at = link.find("PK\x01\x02", at + 4)) {
                link[at + 5] = 3; // made by: Unix
                const u32 attr = 0120777u << 16;
                for (int k = 0; k < 4; ++k) link[at + 38 + std::size_t(k)] = char((attr >> (8 * k)) & 0xFF);
            }
            expect(!open(link), "a symbolic link refused");
            std::string damaged = *zip;
            if (const std::size_t at = damaged.find("lang/ko_kr.json"); at != std::string::npos) damaged[at + 15] ^= 0x55; // its first data byte (the local header has no extra field)
            const auto zd = open(damaged);
            expect(!zd || !(*zd)->read("lang/ko_kr.json"), "a damaged entry refused (CRC)");
        }
        // a bomb: 8 MiB of zeros deflate to a few KiB
        const auto bomb = makeZip({{"zeros.bin", std::string(8u << 20, '\0')}});
        expect(bomb && !open(*bomb), "an entry compressed more than 200:1 refused");
        ZipLimits small;
        small.entryBytes = 4;
        expect(zip && !open(*zip, small), "an entry over the size limit refused");
        small = {};
        small.entries = 2;
        expect(zip && !open(*zip, small), "too many entries refused");
        expect(!open("not a zip"), "not an archive refused");
        {
            // the total limit is on what the archive declares: reading a file again is not more
            const auto twice = makeZip({{"a.json", std::string(1000, 'a')}, {"b.json", std::string(1000, 'b')}});
            ZipLimits tight;
            tight.totalBytes = 2000;
            const auto zt = twice ? open(*twice, tight) : Expected<std::unique_ptr<ZipSource>>(Unexpected(std::string("zip")));
            bool again = bool(zt);
            for (int k = 0; k < 3 && again; ++k) again = (*zt)->read("a.json") && (*zt)->read("b.json");
            expect(again, "files read again and again within the total limit");
        }
        // a directory and its package hold the same files
        const DirSource dir("examples/world/ExampleMacro");
        const auto packed = packSource(dir);
        const auto z = packed ? open(*packed) : Expected<std::unique_ptr<ZipSource>>(Unexpected(packed.error()));
        const auto dirFiles = dir.list();
        bool same = z && dirFiles && (*z)->list() && *dirFiles == *(*z)->list();
        if (same)
            for (const std::string& f : *dirFiles) same = same && *dir.read(f) == *(*z)->read(f);
        expect(same, "examples/world/ExampleMacro: directory and package hold the same files");
    }
    phx::log::info("content: {} failures", fails);
    return fails ? 1 : 0;
}

// Content packages (directories or .otspkg) in dependency order: their macro.json, lines.json
// and language files into `net` / `catalog`. Returns the number of failures (unreadable
// packages, manifests, dependency problems); file problems go to the report.
int loadPackages(const std::vector<std::string>& dirs, content::MacroNetwork& net, content::Report& report, i18n::Catalog& catalog) {
    using namespace content;
    std::vector<Manifest> manifests;
    std::vector<std::unique_ptr<Source>> sources;
    int failures = 0;
    for (const std::string& d : dirs) {
        std::unique_ptr<Source> src;
        if (d.ends_with(".otspkg")) {
            auto z = ZipSource::open(pathOf(d));
            if (!z) {
                phx::log::error("macro: {}", z.error());
                ++failures;
                continue;
            }
            src = std::move(*z);
        } else {
            src = std::make_unique<DirSource>(pathOf(d));
        }
        const auto text = src->read("manifest.json");
        auto j = text ? JSON::parse(*text) : Expected<JSON>(Unexpected(text.error()));
        auto m = j ? parseManifest(*j) : Expected<Manifest>(Unexpected(j.error()));
        if (!m) {
            phx::log::error("macro: {}: {}", d, m.error());
            ++failures;
            continue;
        }
        manifests.push_back(std::move(*m));
        sources.push_back(std::move(src));
    }
    const Resolution res = resolvePackages(manifests);
    for (const std::string& p : res.problems) phx::log::error("macro: {}", p), ++failures;
    for (const std::size_t i : res.order) {
        const Source& src = *sources[i];
        const auto files = src.list();
        for (const auto& [file, read] : {std::pair{"macro.json", &readMacro}, std::pair{"lines.json", &readLines}}) {
            if (!files || std::ranges::find(*files, file) == files->end()) continue;
            const std::string where = std::format("{}/{}", src.describe(), file);
            const auto text = src.read(file);
            const auto j = text ? JSON::parse(*text) : Expected<JSON>(Unexpected(text.error()));
            if (!j) report.errors.push_back(std::format("{}: {}", where, j.error()));
            else read(*j, where, net, report);
        }
        // language files: lang/<locale>.json
        catalog.addDefaultLocale(manifests[i].defaultLocale);
        std::vector<std::string> langProblems;
        for (const std::string& file : files ? *files : std::vector<std::string>{}) {
            if (!file.starts_with("lang/") || !file.ends_with(".json") || file.size() != 15) continue;
            const auto text = src.read(file);
            const auto j = text ? JSON::parse(*text) : Expected<JSON>(Unexpected(text.error()));
            if (!j) langProblems.push_back(std::format("{}/{}: {}", src.describe(), file, j.error()));
            else catalog.add(std::string_view(file).substr(5, 5), *j, src.describe() + "/" + file, langProblems);
        }
        for (const std::string& p : langProblems) report.errors.push_back(p);
        phx::log::info("macro: loaded {} {}.{}.{}", manifests[i].id.str(), manifests[i].version[0], manifests[i].version[1], manifests[i].version[2]);
    }
    return failures;
}

// The macroscopic network of content packages (B2, B3): manifests, load order, macro.json and
// lines.json of every package checked without any detailed track; optionally GeoJSON of it.
int macroCheck(Args a) {
    using namespace content;
    std::vector<std::string> dirs;
    std::optional<std::string> geojson;
    i18n::Catalog catalog;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i] == "--geojson" && i + 1 < a.size()) geojson = std::string(a[++i]);
        else if (a[i] == "--lang" && i + 1 < a.size()) catalog.select(std::string(a[++i]));
        else dirs.emplace_back(a[i]);
    }
    if (dirs.empty()) return phx::log::error("macro: no package directories"), 1;
    MacroNetwork net;
    Report report;
    int failures = loadPackages(dirs, net, report, catalog);
    validate(net, report);
    for (const std::string& w : report.warnings) phx::log::warn("macro: {}", w);
    for (const std::string& e : report.errors) phx::log::error("macro: {}", e);
    failures += int(report.errors.size());
    // every line and facility with its display name in the selected language
    for (const RailwayLine& l : net.lines) {
        std::string members;
        for (const Address& f : l.facilities) members += (members.empty() ? "" : " – ") + catalog.name(f);
        phx::log::info("macro: {} {} ({}): {}", catalog.name(l.id), l.kind, l.id.str(), members);
    }
    phx::log::info("macro: {} facilities, {} links, {} lines: {} errors, {} warnings", net.facilities.size(), net.links.size(), net.lines.size(), failures,
                   report.warnings.size());
    if (geojson) {
        std::ofstream f{std::filesystem::path(*geojson), std::ios::binary};
        f << toGeoJSON(net, [&](const Address& x) { return catalog.name(x); });
        if (!f) return phx::log::error("macro: cannot write {}", *geojson), 1;
        phx::log::info("macro: GeoJSON written to {}", *geojson);
    }
    return failures ? 1 : 0;
}

// A legacy route on the map (A7): its track graph's geometry (flat local frame) through the
// terrain anchors' approximate frame (spec §8.3) to latitude / longitude, against the macro
// network of content packages: every station of the route must lie near the facility of its
// name. Optionally GeoJSON of the tracks (rail 0's line) and stations.
int georefCheck(Args a) {
    using namespace content;
    std::vector<std::string> dirs;
    std::optional<std::string> geojson;
    double tolerance = 300.0; // along the track: a stop point is anywhere on a platform, a facility's position anywhere in the station
    i18n::Catalog catalog;
    catalog.select("ko_kr");
    for (std::size_t i = 2; i < a.size(); ++i) {
        if (a[i] == "--geojson" && i + 1 < a.size()) geojson = std::string(a[++i]);
        else if (a[i] == "--lang" && i + 1 < a.size()) catalog.select(std::string(a[++i]));
        else if (a[i] == "--tolerance" && i + 1 < a.size()) tolerance = std::atof(std::string(a[++i]).c_str());
        else dirs.emplace_back(a[i]);
    }
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(a[0]), lib);
    if (!loaded) return phx::log::error("georef: {}", loaded.error()), 1;
    const Route& route = loaded->route;
    const auto settings = loadTerrainSettings(pathOf(a[1]), route);
    if (!settings) return phx::log::error("georef: {}", settings.error()), 1;
    const auto geo = terrain::GeoMapping::fit(route, *settings);
    if (!geo) return phx::log::error("georef: {}", geo.error()), 1;
    auto latLon = [&](const TrackPose& p, double trackPos) { return geo->toLatLon({p.position.x, p.position.z}, trackPos); };

    MacroNetwork net;
    Report report;
    int failures = dirs.empty() ? 0 : loadPackages(dirs, net, report, catalog);
    for (const std::string& e : report.errors) phx::log::error("georef: {}", e);
    failures += int(report.errors.size());

    // stations: the first stop point (else the station's own position) on rail 0
    std::string features;
    auto feature = [&](const std::string& geometry, const std::string& props) {
        features += std::format("{}{{\"type\":\"Feature\",\"geometry\":{},\"properties\":{{{}}}}}", features.empty() ? "" : ",\n", geometry, props);
    };
    std::vector<double> found;
    std::size_t unmatched = 0, far = 0;
    for (const Station& st : route.stations) {
        if (st.name.empty()) continue;
        const double s = st.stops.empty() ? st.trackPos : st.stops.front().trackPos;
        const terrain::LatLon ll = latLon(route.poseAt(s), s);
        feature(std::format("{{\"type\":\"Point\",\"coordinates\":[{:.7f},{:.7f}]}}", ll.lon, ll.lat), std::format("\"kind\":\"station\",\"name\":\"{}\",\"track\":{:.1f}", st.name, s));
        if (net.facilities.empty()) continue;
        // the facility the station names by address, else the nearest one named so (a trailing 역 aside)
        auto bare = [](std::string n) {
            if (n.ends_with("역")) n.resize(n.size() - std::string("역").size());
            return n;
        };
        const Facility* best = nullptr;
        double dist = 0.0;
        for (const Facility& f : net.facilities) {
            if (!st.address.empty() ? f.id.str() != st.address : bare(catalog.name(f.id)) != bare(st.name)) continue;
            const double d = geodesicDistance(ll.lat, ll.lon, f.lat, f.lon);
            if (!best || d < dist) best = &f, dist = d;
        }
        if (!best) {
            ++unmatched;
            phx::log::info("georef: {} ({:.0f} m): no facility of that name", st.name, s);
            continue;
        }
        const bool ok = dist <= best->accuracyM + tolerance;
        found.push_back(dist);
        if (!ok) ++far;
        (ok ? phx::log::info("georef: ok   {} ({:.0f} m) → {}: {:.0f} m", st.name, s, best->id.str(), dist)
            : phx::log::error("georef: FAR  {} ({:.0f} m) → {}: {:.0f} m (accuracy {:.0f} m + tolerance {:.0f} m)", st.name, s, best->id.str(), dist, best->accuracyM,
                              tolerance));
    }
    failures += int(far);
    if (!found.empty()) {
        std::ranges::sort(found);
        phx::log::info("georef: {} stations matched (median {:.0f} m, worst {:.0f} m), {} not in the packages, {} too far", found.size(), found[found.size() / 2],
                       found.back(), unmatched, far);
    }
    // tracks: every edge of rail 0's line every 25 m (other lines' positions do not pick the
    // anchor span: left out)
    std::size_t edges = 0, otherLines = 0;
    for (u32 e = 0; e < route.network.edges.size(); ++e) {
        const TrackEdge& te = route.network.edges[e];
        if (te.line != 0) {
            ++otherLines;
            continue;
        }
        std::string coords;
        const int n = std::max(1, int(std::ceil((te.s1 - te.s0) / 25.0)));
        for (int k = 0; k <= n; ++k) {
            const double s = te.s0 + (te.s1 - te.s0) * k / n;
            const terrain::LatLon ll = latLon(route.network.pose(route, e, s), s);
            coords += std::format("{}[{:.7f},{:.7f}]", coords.empty() ? "" : ",", ll.lon, ll.lat);
        }
        feature(std::format("{{\"type\":\"LineString\",\"coordinates\":[{}]}}", coords), std::format("\"kind\":\"edge\",\"edge\":{}", e));
        ++edges;
    }
    if (geojson) {
        std::ofstream f{std::filesystem::path(*geojson), std::ios::binary};
        f << "{\"type\":\"FeatureCollection\",\"features\":[" << features << "]}\n";
        if (!f) return phx::log::error("georef: cannot write {}", *geojson), 1;
        phx::log::info("georef: GeoJSON ({} edges of rail 0's line, {} on other lines left out) written to {}", edges, otherLines, *geojson);
    }
    return failures ? 1 : 0;
}

// Coordinate frames and alignment geometry (A7): geodetic ↔ ECEF ↔ ENU ↔ engine round trips,
// closed-form checks of arcs and clothoids, vertical curves.
int geometrySelftest(Args) {
    using namespace rail;
    int fails = 0;
    auto expect = [&](bool ok, std::string_view what) {
        if (!ok) ++fails;
        (ok ? phx::log::info("geometry: ok   {}", what) : phx::log::error("geometry: FAIL {}", what));
    };
    // ECEF of the equator / prime meridian and of the pole
    expect(glm::length(toECEF({0, 0, 0}) - glm::dvec3(kWgs84A, 0, 0)) < 1e-9, "(0°, 0°, 0 m) is (a, 0, 0)");
    expect(std::abs(toECEF({90, 0, 0}).z - kWgs84A * (1.0 - kWgs84F)) < 1e-6, "the pole is at the semi-minor axis");
    // round trips (sample places: positions only, no claim about any railway there)
    double worstGeo = 0.0;
    for (const Geodetic g : {Geodetic{37.5547, 126.9707, 40.0}, Geodetic{36.3504, 127.3845, 60.0}, Geodetic{40.1006, 124.3980, 10.0}, Geodetic{43.1155, 131.8855, 20.0},
                             Geodetic{0.0, 0.0, 0.0}, Geodetic{-33.8688, 151.2093, 5.0}, Geodetic{89.9999, 45.0, 100.0}, Geodetic{-89.99, -170.0, 2000.0},
                             Geodetic{51.5, -0.12, -100.0}, Geodetic{27.98, 86.92, 8848.0}, Geodetic{10.0, 179.9999, 10000.0}}) {
        const glm::dvec3 p = toECEF(g);
        const glm::dvec3 back = toECEF(toGeodetic(p));
        worstGeo = std::max(worstGeo, glm::length(back - p));
    }
    expect(worstGeo < 1e-6, std::format("geodetic → ECEF → geodetic → ECEF within a micrometre (worst {:.2e} m)", worstGeo));
    // ENU: a rigid transform, exact far from its origin
    const ENUFrame f({36.3504, 127.3845, 60.0});
    double worstEnu = 0.0;
    for (const glm::dvec3 enu : {glm::dvec3(0.0), glm::dvec3(10000, 0, 0), glm::dvec3(0, 50000, -200), glm::dvec3(-300000, 250000, 1500), glm::dvec3(1, 2, 3)})
        worstEnu = std::max(worstEnu, glm::length(f.fromECEF(f.toECEF(enu)) - enu));
    expect(worstEnu < 1e-6, std::format("ENU → ECEF → ENU within a micrometre up to 400 km out (worst {:.2e} m)", worstEnu));
    expect(glm::length(f.fromECEF(toECEF(f.origin()))) < 1e-6, "the origin is (0, 0, 0)");
    const glm::dvec3 a = f.toECEF({1234.5, -678.9, 10.0}), b = f.toECEF({-4321.0, 9876.5, -20.0});
    expect(std::abs(glm::length(a - b) - glm::length(glm::dvec3(1234.5 + 4321.0, -678.9 - 9876.5, 30.0))) < 1e-6, "distances are kept (rigid)");
    // the ellipsoid surface 10 km east of the origin lies about 7.8 m below the tangent plane
    const Geodetic east10 = toGeodetic(f.toECEF({10000.0, 0.0, 0.0}));
    const glm::dvec3 surface = f.fromECEF(toECEF({east10.lat, east10.lon, f.origin().height}));
    expect(surface.z < -7.6 && surface.z > -8.0, std::format("10 km out the ground is {:.2f} m below the tangent plane", -surface.z));
    const glm::dvec3 up10 = f.upAt({10000.0, 0.0, 0.0});
    const double tilt = std::acos(std::clamp(up10.z, -1.0, 1.0)) * 180.0 / 3.14159265358979323846;
    expect(tilt > 0.08 && tilt < 0.1, std::format("10 km out the local vertical leans {:.3f}°", tilt));
    // engine axes: east → +x, north → +z, up → +y; facing north, east is on the right
    expect(enuToEngine({1, 0, 0}) == glm::dvec3(1, 0, 0) && enuToEngine({0, 1, 0}) == glm::dvec3(0, 0, 1) && enuToEngine({0, 0, 1}) == glm::dvec3(0, 1, 0),
           "ENU (E, N, U) → engine (x, z, y)");
    expect(engineToEnu(enuToEngine({3, -4, 5})) == glm::dvec3(3, -4, 5), "engine → ENU round trip");
    expect(glm::length(azimuthToEngineDir(0) - glm::dvec2(0, 1)) < 1e-12 && glm::length(azimuthToEngineDir(90) - glm::dvec2(1, 0)) < 1e-12 &&
               std::abs(engineDirToAzimuth({-1, 0}) - 270.0) < 1e-9,
           "azimuths: north +z, east +x, west 270°");

    // transverse Mercator: known values (the UTM zone 31 origin, the meridian arc to 45°),
    // round trips 1000 km out, and conformality (the same scale north and east)
    {
        const TransverseMercator utm(0.0, 3.0, 0.9996);
        const glm::dvec2 p0 = utm.forward(0.0, 0.0);
        expect(std::abs(p0.x + (500000.0 - 166021.443)) < 1e-3 && std::abs(p0.y) < 1e-6, std::format("UTM 31: (0°, 0°) at easting {:.3f}", 500000.0 + p0.x));
        const TransverseMercator tm(0.0, 3.0);
        expect(std::abs(tm.forward(45.0, 3.0).y - 4984944.378) < 1e-3, std::format("meridian arc to 45°: {:.3f} m", tm.forward(45.0, 3.0).y));
        const TransverseMercator korea(37.5, 127.0);
        double worstTm = 0.0, worstConformal = 0.0;
        for (double lat = 33.0; lat <= 43.0; lat += 0.5)
            for (double lon = 117.0; lon <= 137.0; lon += 0.5) {
                const glm::dvec2 xy = korea.forward(lat, lon);
                const Geodetic g = korea.inverse(xy);
                worstTm = std::max(worstTm, content::geodesicDistance(lat, lon, g.lat, g.lon));
                const double d = 1e-4, kn = glm::length(korea.forward(lat + d, lon) - xy) / content::geodesicDistance(lat, lon, lat + d, lon);
                const double ke = glm::length(korea.forward(lat, lon + d) - xy) / content::geodesicDistance(lat, lon, lat, lon + d);
                worstConformal = std::max(worstConformal, std::abs(kn / ke - 1.0));
            }
        expect(worstTm < 1e-6, std::format("TM forward → inverse within a micrometre out to 10° from the central meridian (worst {:.2e} m)", worstTm));
        expect(worstConformal < 1e-6, std::format("TM is conformal: north and east scales agree (worst {:.1e})", worstConformal));
        expect(glm::length(korea.forward(37.5, 127.0)) < 1e-9, "TM origin is (0, 0)");
    }
    // a flat route on the map with one anchor (no scale fitted): distances on the ground are
    // the route's (the earlier spherical mapping was 0.12–0.33 % off: about 8 m over this 3 km)
    {
        ObjectLibrary lib;
        const auto loaded = loadAnyRoute(pathOf("examples/routes/GraphTest.route.json"), lib);
        if (!loaded) expect(false, loaded.error());
        else {
            TerrainSettings ts;
            ts.anchors.push_back({0.0, 37.5, 127.0});
            ts.heading = 30.0;
            const auto geo = terrain::GeoMapping::fit(loaded->route, ts);
            double worst = 0.0;
            const glm::dvec3 w0 = loaded->route.poseAt(0.0).position;
            for (double s = 250.0; s <= 3000.0; s += 250.0) {
                const glm::dvec3 w = loaded->route.poseAt(s).position;
                const terrain::LatLon ll = geo->toLatLon({w.x, w.z}, s);
                worst = std::max(worst, std::abs(content::geodesicDistance(37.5, 127.0, ll.lat, ll.lon) - glm::length(glm::dvec2(w.x - w0.x, w.z - w0.z))));
            }
            expect(geo && worst < 1e-3, std::format("one terrain anchor: ground distances are the route's within a millimetre over 3 km (worst {:.2e} m)", worst));
        }
    }

    // alignment: a quarter circle of radius 500 m to the right, heading north
    using K = HorizontalElement::Kind;
    const double R = 500.0, pi = 3.14159265358979323846;
    const Alignment arc({0, 0}, 0.0, 0.0, {{K::Arc, R * pi / 2, 1 / R, 1 / R}});
    const AlignmentPoint e = arc.at(arc.length());
    expect(glm::length(e.en - glm::dvec2(R, R)) < 1e-9 && std::abs(e.azimuth - pi / 2) < 1e-12, "a right quarter circle ends at (R, R) heading east");
    const Alignment circle({100, 200}, 0.0, 0.3, {{K::Arc, 2 * pi * 300, -1.0 / 300, -1.0 / 300}});
    expect(glm::length(circle.at(circle.length()).en - glm::dvec2(100, 200)) < 1e-9, "a full left circle closes");
    // a clothoid from straight to R 400 m over 120 m, against a fine Simpson reference
    const HorizontalElement cl{K::Clothoid, 120.0, 0.0, 1.0 / 400.0};
    const Alignment spiral({0, 0}, 0.0, 0.0, {cl});
    glm::dvec2 ref(0.0);
    const int n = 200000;
    for (int i = 0; i <= n; ++i) {
        const double u = 120.0 * i / n, w = (i == 0 || i == n) ? 1 : (i % 2 ? 4 : 2);
        const double ang = 0.5 * u * u / (400.0 * 120.0);
        ref += w * glm::dvec2(std::sin(ang), std::cos(ang));
    }
    ref *= 120.0 / n / 3.0;
    const AlignmentPoint se = spiral.at(120.0);
    expect(glm::length(se.en - ref) < 1e-9, std::format("clothoid end against Simpson: {:.2e} m off", glm::length(se.en - ref)));
    expect(std::abs(se.azimuth - 120.0 / (2 * 400.0)) < 1e-12 && std::abs(spiral.at(60.0).curvature - 0.5 / 400.0) < 1e-15, "clothoid: turn L/2R, curvature linear");
    // straight – clothoid – arc – clothoid – straight: continuous position and heading at every joint
    const Alignment route({0, 0}, 0.0, 0.0, {{K::Straight, 200, 0, 0}, {K::Clothoid, 80, 0, 1.0 / 600}, {K::Arc, 300, 1.0 / 600, 1.0 / 600}, {K::Clothoid, 80, 1.0 / 600, 0}, {K::Straight, 100, 0, 0}});
    double jump = 0.0, turnJump = 0.0;
    for (const double j : {200.0, 280.0, 580.0, 660.0}) {
        jump = std::max(jump, glm::length(route.at(j + 1e-7).en - route.at(j - 1e-7).en) - 2e-7);
        turnJump = std::max(turnJump, std::abs(route.at(j + 1e-7).azimuth - route.at(j - 1e-7).azimuth));
    }
    expect(jump < 1e-9 && turnJump < 1e-9, "position and heading continuous at the element joints");
    expect(std::abs(route.at(760.0).azimuth - (80.0 / 600.0 + 300.0 / 600.0)) < 1e-12, "total turn: two clothoids and the arc");
    // vertical: +5 ‰ into a 400 m parabolic curve to −3 ‰
    const Alignment profile({0, 0}, 10.0, 0.0, {{K::Straight, 1000, 0, 0}}, {{300, 0.005, 0.005}, {400, 0.005, -0.003}, {300, -0.003, -0.003}});
    const AlignmentPoint p1 = profile.atPlan(500.0), p2 = profile.atPlan(1000.0);
    expect(std::abs(p1.height - (10.0 + 1.5 + 0.005 * 200 - 0.5 * 0.008 / 400 * 200 * 200)) < 1e-9 && std::abs(p1.grade - 0.001) < 1e-12, "vertical curve: height and grade");
    expect(std::abs(p2.height - (10.0 + 1.5 + 0.4 - 0.9)) < 1e-9, "profile end height");
    // plan length x and distance along the rail s: ds = √(1 + g²) dx, closed form on the parabola
    double ref2 = 0.0;
    for (int i = 0; i < 1000000; ++i) {
        const double x = (i + 0.5) * 1000.0 / 1000000, g = profile.atPlan(x).grade;
        ref2 += std::sqrt(1.0 + g * g) * 1000.0 / 1000000;
    }
    expect(std::abs(profile.length() - ref2) < 1e-6 && profile.length() > profile.planLength(), std::format("along the rail {:.6f} m for {:.0f} m in plan (midpoint sum {:.6f})", profile.length(), profile.planLength(), ref2));
    double worstInverse = 0.0;
    for (double s = 0.0; s <= profile.length(); s += 37.3) worstInverse = std::max(worstInverse, std::abs(profile.toPath(profile.toPlan(s)) - s));
    expect(worstInverse < 1e-9, std::format("s → x → s within a nanometre ({:.1e} m)", worstInverse));
    phx::log::info("geometry: {} failures", fails);
    return fails ? 1 : 0;
}

// An authoring directory as a .otspkg package (deterministic ZIP).
int pack(Args a) {
    const content::DirSource src(pathOf(a[0]));
    const auto zip = content::packSource(src);
    if (!zip) return phx::log::error("pack: {}", zip.error()), 1;
    std::ofstream f{std::filesystem::path(a[1]), std::ios::binary};
    f << *zip;
    if (!f) return phx::log::error("pack: cannot write {}", a[1]), 1;
    phx::log::info("pack: {} → {} ({} bytes)", a[0], a[1], zip->size());
    return 0;
}

// rail::Topology on hand-made layouts, then LegacyRouteAdapter against TrackNetwork::next() on
// routes: every edge end, both directions, every position of the switch met there, plus the
// legacy fallbacks (no positions, too few positions, out of range).
int railSelftest(Args a) {
    using namespace rail;
    int fails = 0;
    auto expect = [&](bool ok, std::string_view what) {
        if (!ok) ++fails;
        (ok ? phx::log::info("rail: ok   {}", what) : phx::log::error("rail: FAIL {}", what));
    };
    using B = Topology::Builder;
    const auto F = Direction::Forward, R = Direction::Backward;
    auto conds = [](std::initializer_list<SwitchCond> c) { return std::vector<SwitchCond>(c); };

    { // a turnout: approach e0 → toe node → through e1 / diverging e2
        B b;
        const NodeHandle n0 = b.addNode(), toe = b.addNode(), n1 = b.addNode(), n2 = b.addNode();
        const EdgeHandle e0 = b.addEdge(n0, toe, 100), e1 = b.addEdge(toe, n1, 100), e2 = b.addEdge(toe, n2, 80);
        const SwitchHandle s = b.addSwitch(2);
        const auto c0 = conds({{s, 0}}), c1 = conds({{s, 1}});
        b.addTransition(B::port(e0, EdgeEnd::End), B::port(e1, EdgeEnd::Start), c0);
        b.addTransition(B::port(e0, EdgeEnd::End), B::port(e2, EdgeEnd::Start), c1);
        b.addTransition(B::port(e1, EdgeEnd::Start), B::port(e0, EdgeEnd::End));
        b.addTransition(B::port(e2, EdgeEnd::Start), B::port(e0, EdgeEnd::End));
        auto t = b.build();
        expect(t.hasValue(), "turnout builds");
        if (t) {
            const std::vector<u8> normal{0}, reverse{1}, bad{2};
            expect(t->next(e0, F, normal).step == Step{e1, F}, "facing, normal: through track");
            expect(t->next(e0, F, reverse).step == Step{e2, F}, "facing, reverse: diverging track");
            expect(t->next(e2, R, normal).step == Step{e0, R}, "trailing from the diverging track whatever the switch");
            expect(t->next(e1, R, reverse).step == Step{e0, R}, "trailing from the through track whatever the switch");
            bool noCut = true;
            for (const auto& x : t->transitionsFrom(B::port(e1, EdgeEnd::Start))) noCut = noCut && t->port(x.to).edge != e2;
            expect(noCut, "no transition between the two legs (P1 → P2)");
            expect(t->next(e1, F, normal).status == Topology::NextStatus::End, "buffer stop at the end of the through track");
            expect(t->next(e0, F, bad).status == Topology::NextStatus::InvalidState, "out-of-range switch state is refused");
            expect(t->next(e0, F, {}).status == Topology::NextStatus::InvalidState, "missing switch state is refused");
        }
    }
    { // a double slip: one node, A/B on one side, C/D on the other, each way needing two switch ends
        B b;
        const NodeHandle x = b.addNode();
        std::vector<EdgeHandle> e;
        for (int i = 0; i < 4; ++i) e.push_back(b.addEdge(b.addNode(), x, 50)); // ends at x
        const SwitchHandle sa = b.addSwitch(2), sb = b.addSwitch(2), sc = b.addSwitch(2), sd = b.addSwitch(2);
        auto P = [&](int i) { return B::port(e[std::size_t(i)], EdgeEnd::End); };
        const auto ac = conds({{sa, 0}, {sc, 0}}), ad = conds({{sa, 1}, {sd, 0}}), bc = conds({{sb, 1}, {sc, 1}}), bd = conds({{sb, 0}, {sd, 1}});
        b.addTransition(P(0), P(2), ac), b.addTransition(P(0), P(3), ad), b.addTransition(P(1), P(2), bc), b.addTransition(P(1), P(3), bd);
        const auto ca = conds({{sc, 0}, {sa, 0}}), cb = conds({{sc, 1}, {sb, 1}}), da = conds({{sd, 0}, {sa, 1}}), db = conds({{sd, 1}, {sb, 0}});
        b.addTransition(P(2), P(0), ca), b.addTransition(P(2), P(1), cb), b.addTransition(P(3), P(0), da), b.addTransition(P(3), P(1), db);
        auto t = b.build();
        expect(t.hasValue(), "double slip builds");
        if (t) {
            expect(t->next(e[0], F, std::vector<u8>{0, 0, 0, 0}).step == Step{e[2], R}, "slip A → C with both ends set for it");
            expect(t->next(e[0], F, std::vector<u8>{1, 0, 0, 0}).step == Step{e[3], R}, "slip A → D");
            expect(t->next(e[0], F, std::vector<u8>{0, 0, 1, 0}).status == Topology::NextStatus::End, "slip A: C end set the other way stops it");
            expect(t->next(e[1], F, std::vector<u8>{0, 0, 0, 1}).step == Step{e[3], R}, "slip B → D");
        }
    }
    { // two ways active at once: refused
        B b;
        const NodeHandle x = b.addNode();
        const EdgeHandle e0 = b.addEdge(b.addNode(), x, 10), e1 = b.addEdge(x, b.addNode(), 10), e2 = b.addEdge(x, b.addNode(), 10);
        const SwitchHandle s = b.addSwitch(2), u = b.addSwitch(2);
        const auto c0 = conds({{s, 0}}), c1 = conds({{u, 0}});
        b.addTransition(B::port(e0, EdgeEnd::End), B::port(e1, EdgeEnd::Start), c0);
        b.addTransition(B::port(e0, EdgeEnd::End), B::port(e2, EdgeEnd::Start), c1);
        auto t = b.build();
        expect(!t.hasValue() && t.error().find("active at once") != std::string::npos, "ambiguous transitions are refused");
    }
    { // contradictory and out-of-range conditions, cross-node transitions: refused
        B b;
        const NodeHandle x = b.addNode(), y = b.addNode();
        const EdgeHandle e0 = b.addEdge(y, x, 10), e1 = b.addEdge(x, y, 10);
        const SwitchHandle s = b.addSwitch(2);
        const auto both = conds({{s, 0}, {s, 1}}), three = conds({{s, 2}});
        b.addTransition(B::port(e0, EdgeEnd::End), B::port(e1, EdgeEnd::Start), both);
        b.addTransition(B::port(e1, EdgeEnd::Start), B::port(e0, EdgeEnd::End), three);
        b.addTransition(B::port(e0, EdgeEnd::Start), B::port(e0, EdgeEnd::End));
        auto t = b.build();
        const std::string err = t ? std::string() : t.error();
        expect(err.find("two states at once") != std::string::npos, "a switch in two states at once is refused");
        expect(err.find("has no state 2") != std::string::npos, "a switch state out of range is refused");
        expect(err.find("different nodes") != std::string::npos, "a transition between two nodes is refused");
    }
    { // a loop edge: its two ends are two ports of one node
        B b;
        const NodeHandle x = b.addNode();
        const EdgeHandle loop = b.addEdge(x, x, 300);
        b.addTransition(B::port(loop, EdgeEnd::End), B::port(loop, EdgeEnd::Start));
        b.addTransition(B::port(loop, EdgeEnd::Start), B::port(loop, EdgeEnd::End));
        auto t = b.build();
        expect(t && t->next(loop, F, {}).step == Step{loop, F} && t->next(loop, R, {}).step == Step{loop, R}, "a loop edge runs round in both directions");
    }

    // routes: the adapter against TrackNetwork::next
    std::vector<std::string> routes(a.begin(), a.end());
    if (routes.empty()) routes = {"examples/routes/GraphTest.route.json", "examples/routes/safety-test.route.json"};
    for (const std::string& file : routes) {
        ObjectLibrary lib;
        auto loaded = loadAnyRoute(pathOf(file), lib);
        if (!loaded) {
            expect(false, std::format("{}: {}", file, loaded.error()));
            continue;
        }
        const Route& route = loaded->route;
        const TrackNetwork& net = route.network;
        auto adapted = adaptLegacy(route);
        if (!adapted) {
            expect(false, std::format("{}: {}", file, adapted.error()));
            continue;
        }
        const LegacyRail& rail = *adapted;
        for (const std::string& d : rail.diagnostics) phx::log::warn("rail: {}: {}", file, d);
        std::size_t compared = 0, differ = 0, loopCases = 0;
        if (!net.empty())
            for (u32 e = 0; e < net.edges.size(); ++e) {
                if (std::ranges::find(rail.loopEdges, e) != rail.loopEdges.end()) continue;
                for (const int dir : {1, -1}) {
                    std::vector<std::vector<u8>> cases{{}, std::vector<u8>(net.switches.size(), 0)};
                    if (const auto sw = net.switchAhead(e, dir))
                        for (std::size_t p = 0; p <= net.switches[*sw].options.size(); ++p) { // one past the last: out of range
                            std::vector<u8> v(net.switches.size(), 0);
                            v[*sw] = u8(p);
                            cases.push_back(std::move(v));
                        }
                    auto run = [&](const std::vector<u8>* pos) {
                        const auto want = net.next(e, dir, pos);
                        const auto got = rail.next(e, dir, pos);
                        const bool same = want.has_value() == got.has_value() && (!want || (want->edge == got->edge && want->dir == got->dir));
                        // onto a loop edge the legacy graph cannot tell its ends apart: a known
                        // difference (reported), not a failure
                        if (!same && want && got && want->edge == got->edge && std::ranges::find(rail.loopEdges, want->edge) != rail.loopEdges.end()) {
                            ++loopCases;
                            return;
                        }
                        ++compared;
                        if (!same && ++differ <= 10)
                            phx::log::error("rail: {}: edge {} dir {:+d}: legacy {} adapter {}", file, e, dir, want ? std::format("{} {:+d}", want->edge, want->dir) : "end",
                                            got ? std::format("{} {:+d}", got->edge, got->dir) : "end");
                    };
                    run(nullptr);
                    for (const auto& c : cases) run(&c);
                }
            }
        std::size_t placed = 0;
        for (const LegacyRail::SectionPlace& p : rail.sections) placed += p.at.has_value();
        expect(differ == 0, std::format("{}: {} edges, {} switches: next() agrees in {} of {} cases", file, net.edges.size(), net.switches.size(), compared - differ, compared));
        if (loopCases) phx::log::warn("rail: {}: {} cases onto loop edges differ only in the direction (legacy: always +1)", file, loopCases);
        expect(placed == rail.sections.size(), std::format("{}: {} of {} sections placed on an edge", file, placed, rail.sections.size()));

        // A7: rail 0's blocks as an alignment (plan elements, s along the rail) put the track where
        // the route's own geometry does
        {
            const LegacyAlignment la = legacyAlignment(route.blocks, route.blockLength);
            double worst = 0.0;
            const double end = std::min(la.alignment.length(), route.endPosition());
            for (double sp = 0.0; sp <= end; sp += 7.1) {
                const AlignmentPoint p = la.alignment.at(sp);
                worst = std::max(worst, glm::length(enuToEngine({p.en.x, p.en.y, p.height}) - route.poseAt(sp).position));
            }
            if (la.kinks == 0) expect(worst < 1e-3, std::format("{}: rail 0 as an alignment lies within {:.2e} m of the route's geometry over {:.0f} m", file, worst, end));
            else phx::log::info("rail: {}: rail 0 has {} kinks (Track.Turn): not one alignment ({:.2f} m apart)", file, la.kinks, worst);
        }

        // A2: lineside copies (every rail-0-line edge at their track position) agree with it
        std::size_t items = 0, wrong = 0;
        auto lineside = [&](const LegacyRail::Places& places, double s) {
            ++items;
            const bool inside = s >= 0.0 && s <= route.endPosition();
            bool ok = places.empty() != inside;
            for (const TrackPosition& p : places) {
                const double s0 = net.empty() ? 0.0 : net.edges[p.edge.index()].s0;
                ok = ok && (net.empty() || net.edges[p.edge.index()].line == 0) && std::abs(s0 + p.offset - s) < 1e-9;
            }
            if (!ok && ++wrong <= 5) phx::log::error("rail: {}: lineside object at {:.3f} m: {} places", file, s, places.size());
        };
        for (std::size_t i = 0; i < route.stations.size(); ++i) {
            lineside(rail.stations[i], route.stations[i].trackPos);
            for (std::size_t k = 0; k < route.stations[i].stops.size(); ++k) lineside(rail.stopPoints[i][k], route.stations[i].stops[k].trackPos);
        }
        for (std::size_t i = 0; i < route.limits.size(); ++i) lineside(rail.limits[i], route.limits[i].trackPos);
        for (std::size_t i = 0; i < route.beacons.size(); ++i) lineside(rail.beacons[i], route.beacons[i].trackPos);
        expect(wrong == 0, std::format("{}: {} lineside objects (stations, stop points, limits, beacons) placed across the tracks", file, items));

        // A2: the train's edge position agrees with its train coordinate while it drives: as the
        // switches start, then with every switch reversed (onto turnouts and other lines),
        // changing ends at the first buffer stop
        const std::filesystem::path trainDir = "examples/trains/test-emu";
        if (!std::filesystem::exists(trainDir)) continue;
        const auto def = loadTrain(trainDir, lib);
        if (!def) {
            expect(false, std::format("{}: {}", trainDir.string(), def.error()));
            continue;
        }
        for (const bool reverseAll : {false, true}) {
            Simulation sim(route, *def);
            sim.start();
            if (reverseAll)
                for (std::size_t i = 0; i < net.switches.size(); ++i) (void)sim.setSwitch(i, true);
            TrainSim& t = *sim.train;
            std::size_t ticks = 0, bad = 0, offMain = 0;
            bool turned = false;
            for (int k = 0; k < 60 * 240; ++k, ++ticks) {
                const double v = std::abs(t.speed), limit = std::min({sim.speedLimit(), t.trackSpeedLimit(), 45.0 / 3.6});
                if (t.atBufferStop && v < 1e-3 && !turned) {
                    t.reverser = 0, t.powerNotch = 0;
                    turned = t.changeEnds();
                } else {
                    t.reverser = 1;
                    t.powerNotch = v < limit - 1.5 ? t.maxPower() : 0;
                    t.brakeNotch = v > limit + 0.5 ? std::max(1, t.maxBrake() / 2) : 0;
                }
                sim.step();
                const DirectedTrackPosition lp = t.leadPosition();
                bool ok = lp.at.edge.valid();
                if (!net.empty() && ok) {
                    const TrackEdge& e = net.edges[lp.at.edge.index()];
                    const auto l = t.linkAt(t.lead());
                    ok = std::ranges::find(t.trackChain(), lp.at.edge.index()) != t.trackChain().end() && lp.at.offset >= 0.0 && lp.at.offset <= e.s1 - e.s0 &&
                         l && (l->dir * t.heading > 0) == (lp.dir == Direction::Forward);
                    // on rail 0's line, mainPosition is the edge's track position there
                    if (const auto m = t.mainPosition(t.lead())) ok = ok && e.line == 0 && std::abs(e.s0 + lp.at.offset - *m) < 1e-6;
                    else ++offMain;
                } else if (ok) {
                    ok = std::abs(lp.at.offset - std::clamp(t.lead(), 0.0, route.endPosition())) < 1e-9;
                }
                if (!ok && ++bad <= 5)
                    phx::log::error("rail: {}: tick {}: lead {:.3f} heading {:+d}: edge {} offset {:.3f}", file, k, t.lead(), t.heading, lp.at.edge.index(), lp.at.offset);
            }
            expect(bad == 0, std::format("{}: {} drive: edge position agrees with the train coordinate in {} ticks ({} off rail 0's line{})", file,
                                         reverseAll ? "switches reversed" : "switches normal", ticks, offMain, turned ? ", ends changed" : ""));
        }

        // A6: a remote train follows its sender over the whole graph (other lines, loops): the
        // sender's states go through the wire format at 30 Hz into a second simulation, whose
        // remote train must stand where the sender stood kRemoteDelayTicks before
        if (!net.empty()) {
            Simulation a(route, *def), b(route, *def);
            a.start(), b.start();
            for (std::size_t i = 0; i < net.switches.size(); ++i) (void)a.setSwitch(i, true);
            b.switchPositions = a.switchPositions; // as the session relays switch throws
            b.addPlayer(7, "remote", *def);
            TrainSim& t = *a.train;
            std::deque<DirectedTrackPosition> history;
            std::size_t compared = 0, bad = 0, offMain = 0;
            bool turned = false;
            for (int k = 0; k < 60 * 240; ++k) {
                const double v = std::abs(t.speed), limit = std::min({a.speedLimit(), t.trackSpeedLimit(), 45.0 / 3.6});
                if (t.atBufferStop && v < 1e-3 && !turned) t.reverser = 0, t.powerNotch = 0, turned = t.changeEnds();
                else t.reverser = 1, t.powerNotch = v < limit - 1.5 ? t.maxPower() : 0, t.brakeNotch = v > limit + 0.5 ? std::max(1, t.maxBrake() / 2) : 0;
                a.step();
                if (a.tick % 2 == 0) {
                    u32 who = 0;
                    RemoteTrainState got;
                    if (!net::decodeTrainState(net::encodeTrainState(7, a.localState()), who, got) || !got.track) ++bad;
                    else b.pushRemoteState(7, got);
                }
                b.tick = a.tick - 1; // the receiver runs in step (same tick after its step)
                b.step();
                history.push_back(t.positionAt(t.front));
                if (history.size() <= Simulation::kRemoteDelayTicks) continue;
                const DirectedTrackPosition want = history[history.size() - 1 - Simulation::kRemoteDelayTicks];
                const TrainSim& r = *b.player(7)->train;
                const DirectedTrackPosition got = r.positionAt(r.front);
                // the sender's states arrive every other tick: on a tick between two, the remote
                // front is interpolated between them; compare on the ticks a state names
                if ((a.tick - Simulation::kRemoteDelayTicks) % 2 != 0) continue;
                ++compared;
                if (!r.mainPosition(r.front)) ++offMain;
                const bool same = got.at.edge == want.at.edge && std::abs(got.at.offset - want.at.offset) < 1e-6 && got.dir == want.dir;
                if (!same && ++bad <= 5)
                    phx::log::error("rail: {}: remote at tick {}: edge {} {:.3f} m, sender had edge {} {:.3f} m", file, a.tick, got.at.edge.index(), got.at.offset,
                                    want.at.edge.index(), want.at.offset);
            }
            expect(bad == 0, std::format("{}: remote train follows its sender in {} states ({} off rail 0's line)", file, compared, offMain));
        }

        // A4: the train protection sees the signals along the path as the switches are set: over a
        // facing crossover set reverse, the other track's block it runs into (held by the
        // dispatcher here) ends its movement authority where it joins that track
        if (file.find("GraphTest") != std::string::npos) {
            Simulation sim(route, *def);
            sim.start();
            sim.train->placeAt(800.0);
            std::optional<std::size_t> crossover;
            for (std::size_t i = 0; i < net.switches.size(); ++i) {
                const TrackSwitch& sw = net.switches[i];
                const TrackNode& n = net.nodes[sw.node];
                if (n.line == 0 && sw.dir > 0 && std::abs(n.offset) < 1e-3 && std::abs(n.s - 1000.0) < 1.0) crossover = i;
            }
            expect(crossover.has_value(), "GraphTest: the facing crossover at 1000 m");
            auto describe = [&](const std::vector<safety::PathSection>& p) {
                std::string d;
                for (const auto& x : p) d += std::format(" {}@{:.1f}", x.index, x.trackPos);
                return d;
            };
            const auto normal = sim.pathSections(*sim.train);
            expect(normal.has_value(), std::format("a train at 800 m is on a signalled track (line {}, front on main {}, chain {})", sim.lineOf(*sim.train),
                                                   sim.train->frontOnMain(), sim.train->trackChain().size()));
            if (crossover && normal) {
                const bool allMain = std::ranges::all_of(*normal, [&](const safety::PathSection& p) { return route.sections[p.index].line == 0; });
                expect(allMain, std::format("switch normal: the path's blocks are the first track's:{}", describe(*normal)));
                (void)sim.setSwitch(*crossover, true);
                const auto reversed = sim.pathSections(*sim.train);
                const auto joined = reversed ? std::ranges::find_if(*reversed, [&](const safety::PathSection& p) { return route.sections[p.index].line == 1; }) : reversed->end();
                const bool joins = reversed && joined != reversed->end() && joined->trackPos > 1000.0 && joined->trackPos < 1100.0 && route.sections[joined->index].trackPos < 1000.0;
                expect(joins, std::format("switch reverse: the other track's block begins where the path joins it:{}", reversed ? describe(*reversed) : std::string(" none")));
                if (joins) {
                    sim.dispatch(joined->index, DispatchOrder::Hold);
                    for (int k = 0; k < 3; ++k) sim.step();
                    const auto now = sim.pathSections(*sim.train);
                    const safety::Trackside track(route, sim.sections, *now, sim.train->routeHeading());
                    const auto stop = track.nextStop(track.along(sim.train->routePosition(sim.train->lead())));
                    expect(stop && std::abs(track.signalPosition(*stop) - joined->trackPos) < 1e-9,
                           std::format("held block: movement authority ends where the path joins it ({:.1f} m)", stop ? track.signalPosition(*stop) : -1.0));
                    (void)sim.setSwitch(*crossover, false);
                    const auto back = sim.pathSections(*sim.train);
                    const bool clear = back && std::ranges::none_of(*back, [&](const safety::PathSection& p) { return p.index == joined->index; });
                    expect(clear, "switch normal again: the held block is off the path");
                }
            }

            // a remote train standing on the branch line: the local train running in onto it
            // stops behind it instead of passing through it
            std::optional<u32> branchEdge;
            for (u32 e = 0; e < net.edges.size() && !branchEdge; ++e)
                if (net.edges[e].line == 1 && net.edges[e].s0 < 1e-3) branchEdge = e;
            Simulation c(route, *def);
            c.start();
            for (std::size_t i = 0; i < net.switches.size(); ++i)
                if (net.nodes[net.switches[i].node].line == 0 && net.switches[i].dir > 0 &&
                    std::ranges::any_of(net.switches[i].options, [&](u32 e) { return net.edges[e].line == 1; }))
                    (void)c.setSwitch(i, true);
            PlayerTrain& other = c.addPlayer(8, "standing", *def);
            if (branchEdge) {
                RemoteTrainState st{0, 0.0, 0.0};
                const double s = net.edges[*branchEdge].s0 + 250.0;
                st.track = RemoteTrainState::Track{*branchEdge, 1, s - 5000.0, 5000.0};
                c.pushRemoteState(8, st);
            }
            TrainSim& t = *c.train;
            double worst = -1e9, gap = 1e9;
            for (int k = 0; k < 60 * 300 && branchEdge; ++k) {
                const double v = std::abs(t.speed), limit = std::min({c.speedLimit(), t.trackSpeedLimit(), 45.0 / 3.6});
                t.reverser = 1, t.powerNotch = v < limit - 1.5 ? t.maxPower() : 0, t.brakeNotch = v > limit + 0.5 ? std::max(1, t.maxBrake() / 2) : 0;
                c.step();
                const auto me = t.span(*branchEdge), them = other.train->span(*branchEdge);
                if (me && them) worst = std::max(worst, std::min(me->second, them->second) - std::max(me->first, them->first)), gap = them->first - me->second;
            }
            expect(branchEdge && worst < 0.05 && gap < 5.0,
                   std::format("a train standing on the branch line stops the local train behind it (overlap at most {:.2f} m, gap {:.2f} m)", worst, gap));
        }
    }
    phx::log::info("rail: {} failures", fails);
    return fails ? 1 : 0;
}

// Track graph: fouling zones, signalling of a fouled main track, switch locking, a train
// taking a diverging route.
int turnouts(Args a) {
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(a[0]), lib);
    if (!loaded) return phx::log::error("{}", loaded.error()), 1;
    const Route& route = loaded->route;
    const auto def = loadTrain(pathOf(a[1]), lib);
    if (!def) return phx::log::error("{}", def.error()), 1;
    const TrackNetwork& net = route.network;
    int fails = 0;
    auto expect = [&](bool ok, std::string_view what) {
        if (!ok) ++fails;
        (ok ? phx::log::info("turnouts: ok   {}", what) : phx::log::error("turnouts: FAIL {}", what));
    };
    std::size_t marks = 0;
    for (const TrackFouling& f : net.foulings) marks += f.marks.size();
    phx::log::info("turnouts: {} edges, {} switches, {} fouling zones, {} marker posts", net.edges.size(), net.switches.size(), net.foulings.size(), marks);
    expect(!net.switches.empty() && !net.foulings.empty(), "the route has switches and fouling zones");
    for (const TrackSwitch& sw : net.switches)
        phx::log::info("turnouts:   {} at {:.1f} m on track {:.1f} dir {:+d}, locked {:.1f} m from the toe", sw.name, net.nodes[sw.node].s, net.nodes[sw.node].offset, sw.dir, sw.clearance);

    // a train standing on a side track inside a fouling zone of the main track
    const double len = Simulation(route, *def).train->length();
    const TrackFouling* zone = nullptr;
    for (const TrackFouling& f : net.foulings) {
        const TrackEdge &ea = net.edges[f.a], &eb = net.edges[f.b];
        const TrackEdge& side = ea.main() ? eb : ea;
        if (ea.main() != eb.main() && !side.path && f.hi > len + 20.0) {
            zone = &f;
            break;
        }
    }
    expect(zone != nullptr, "a fouling zone between the main and a side track");
    if (zone) {
        const TrackEdge& side = net.edges[net.edges[zone->a].main() ? zone->b : zone->a];
        Simulation sim(route, *def);
        sim.start();
        sim.train->placeAt(zone->hi - 2.0, side.offset);
        for (int i = 0; i < 30; ++i) sim.step();
        expect(!sim.train->frontOnMain(), std::format("train placed on the side track {:.1f} m", side.offset));
        expect(sim.train->foulsMain(zone->lo, zone->hi), "it fouls the main track");
        if (const auto sec = route.sectionAt(zone->lo); sec && !sim.sections[*sec].aspects.empty())
            expect(sim.sections[*sec].currentAspect == sim.sections[*sec].aspects.front(), "the main track section there shows danger");
        bool locked = false;
        for (std::size_t i = 0; i < net.switches.size(); ++i)
            if (std::ranges::find(net.switches[i].options, zone->a) != net.switches[i].options.end() ||
                std::ranges::find(net.switches[i].options, zone->b) != net.switches[i].options.end())
                locked = locked || sim.switchLocked(i);
        expect(locked, "the switch of that turnout is locked");
    }

    // a train taking the diverging route of a facing switch on the main track
    for (std::size_t i = 0; i < net.switches.size(); ++i) {
        const TrackSwitch& sw = net.switches[i];
        const TrackEdge& rev = net.edges[sw.options.back()];
        const double toe = net.nodes[sw.node].s;
        if (sw.dir < 0 || !rev.path || std::abs(net.nodes[sw.node].offset) > 1e-3 || toe < len + 60.0) continue;
        Simulation sim(route, *def);
        sim.start();
        sim.train->placeAt(toe - 40.0, 0.0);
        expect(sim.setSwitch(i, true), std::format("{} thrown to reverse", sw.name));
        bool onPath = false;
        for (int k = 0; k < 60 * 120 && !onPath; ++k) {
            TrainSim& t = *sim.train;
            t.reverser = 1, t.brakeNotch = 0, t.powerNotch = std::abs(t.speed) < 30.0 / 3.6 ? t.maxPower() : 0;
            sim.step();
            onPath = std::ranges::find(t.trackChain(), sw.options.back()) != t.trackChain().end();
        }
        expect(onPath, std::format("the train ran onto the diverging track of {}", sw.name));
        expect(sim.speedLimit() <= rev.path->speed + 1e-6, std::format("turnout speed applies ({:.0f} km/h)", rev.path->speed * 3.6));
        expect(!sim.setSwitch(i, false), "the switch cannot be thrown under the train");
        break;
    }
    phx::log::info("turnouts: {} failures", fails);
    return fails ? 1 : 0;
}

// Switch blades: every animated switch object carries two blades that swing about their heels
// with the throw. Checks the swing evaluated from the throw (open one end, closed the other),
// that the toes move by the throw gap and that the two blades open in opposite directions.
int blades(Args a) {
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(a[0]), lib);
    if (!loaded) return phx::log::error("{}", loaded.error()), 1;
    const Route& route = loaded->route;
    const auto def = loadTrain(pathOf(a[1]), lib);
    if (!def) return phx::log::error("{}", def.error()), 1;
    int fails = 0;
    auto expect = [&](bool ok, std::string_view what) {
        if (!ok) ++fails;
        (ok ? phx::log::info("blades: ok   {}", what) : phx::log::error("blades: FAIL {}", what));
    };
    Simulation sim(route, *def);
    ScriptContext ctx(sim);
    std::size_t objects = 0;
    for (const Placement& p : route.placements) {
        ObjectRecord& r = lib[p.object];
        if (r.kind != ObjectKind::Animated || r.path.string().find("native-switch-") == std::string::npos) continue;
        lib.load(p.object);
        if (!r.anim || !p.section) continue;
        ++objects;
        ctx.section = p.section;
        const std::string name = r.path.filename().string();
        expect(r.anim->parts.size() == 2, name + ": two blades");
        if (r.anim->parts.size() != 2) continue;
        // toe displacement (m) of each blade for a throw, from its closed mesh and the swing angle
        double move[2][2]{}; // [blade][throw 0, 1]
        for (int b = 0; b < 2; ++b) {
            const AnimatedPart& part = r.anim->parts[std::size_t(b)];
            expect(part.rotateFn[1] != nullptr && part.states.size() == 1, name + ": blade swings (no stepped states)");
            if (!part.rotateFn[1] || part.states.empty()) continue;
            lib.load(part.states[0]);
            if (!lib[part.states[0]].mesh) continue;
            f32 toeZ = 0.0f;
            for (const SubMesh& sm : lib[part.states[0]].mesh->parts)
                for (const MeshVertex& v : sm.vertices)
                    if (std::abs(v.pos.z) > std::abs(toeZ)) toeZ = v.pos.z;
            for (int t = 0; t < 2; ++t) {
                sim.switchThrow[*p.section] = f32(t);
                const double angle = part.rotateFn[1]->evaluate(ctx, 0.0);
                move[b][t] = toeZ * angle; // x' − x ≈ z·φ for a turn φ about y
            }
        }
        // throw 0 (normal): the curved blade (0) is open, the straight one (1) closed; throw 1 the reverse
        expect(std::abs(std::abs(move[0][0]) - 0.10) < 0.004 && std::abs(move[0][1]) < 1e-6, name + ": the curved blade opens 10 cm at normal, closed at reverse");
        expect(std::abs(std::abs(move[1][1]) - 0.10) < 0.004 && std::abs(move[1][0]) < 1e-6, name + ": the straight blade opens 10 cm at reverse, closed at normal");
        expect(move[0][0] * move[1][1] < 0.0, name + ": the two blades open in opposite directions");
    }
    expect(objects > 0, std::format("{} animated switch objects", objects));
    phx::log::info("blades: {} failures", fails);
    return fails ? 1 : 0;
}

// Loopback QUIC + TLS 1.3 + ECH: handshake with Retry, pinning, ECH rejection → retry configs,
// messages and datagrams, protocol round trips.
int netSelftest(Args) {
    using namespace net;
    int fails = 0;
    auto expect = [&](bool ok, std::string_view what) {
        if (!ok) ++fails;
        (ok ? phx::log::info("net: ok   {}", what) : phx::log::error("net: FAIL {}", what));
    };
    auto id = ServerIdentity::ephemeral("ots.invalid");
    if (!id) return phx::log::error("{}", id.error()), 1;
    auto server = Endpoint::listen(*id, 0, "127.0.0.1");
    if (!server) return phx::log::error("{}", server.error()), 1;
    ServerPin pin{"127.0.0.1", (*server)->port(), "train.server", id->fingerprint(), id->echConfigList()};
    std::vector<NetEvent> sev, cev;
    // runs both ends until `done` or 3 s
    auto pump = [&](Endpoint& client, auto done) {
        const auto t0 = std::chrono::steady_clock::now();
        while (!done() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3)) {
            (*server)->poll(1, sev);
            client.poll(1, cev);
        }
        return done();
    };
    auto has = [](const std::vector<NetEvent>& ev, NetEvent::Kind k) { return std::ranges::any_of(ev, [&](const NetEvent& e) { return e.kind == k; }); };

    // invite link round trip
    const auto parsed = parseInviteLink(inviteLink(pin));
    expect(parsed && parsed->port == pin.port && parsed->fingerprint == pin.fingerprint && parsed->echConfigList == pin.echConfigList && parsed->name == pin.name,
           "invite link round trip");
    {
        auto c = Endpoint::connect(pin);
        if (!c) return phx::log::error("{}", c.error()), 1;
        Endpoint& cl = **c;
        expect(pump(cl, [&] { return cl.connected() && has(sev, NetEvent::Kind::Connected); }), "handshake (TLS 1.3, pinned certificate)");
        expect(cl.echAccepted(), "ECH accepted (inner SNI encrypted)");
        expect((*server)->retriesSent >= 1, "address validation by Retry");
        const u32 sc = std::ranges::find(sev, NetEvent::Kind::Connected, &NetEvent::kind)->conn;
        Hello hello;
        hello.name = "기관사";
        hello.routeHash = 42;
        cl.send(1, encode(hello));
        expect(pump(cl, [&] { return has(sev, NetEvent::Kind::Message); }), "reliable message client → server");
        const auto msg = decode(std::ranges::find(sev, NetEvent::Kind::Message, &NetEvent::kind)->data);
        expect(msg && std::holds_alternative<Hello>(*msg) && std::get<Hello>(*msg).name == "기관사" && std::get<Hello>(*msg).routeHash == 42, "Hello decoded");
        Bytes big(20000, 7); // several packets
        (*server)->send(sc, big);
        expect(pump(cl, [&] { return has(cev, NetEvent::Kind::Message); }), "20 kB message server → client");
        expect(std::ranges::find(cev, NetEvent::Kind::Message, &NetEvent::kind)->data == big, "message content intact");
        RemoteTrainState st{1234, 5678.25, 33.5, -0.7, 1, 3, 0, 0.0, 1.0, true, false, true};
        cl.sendDatagram(1, encodeTrainState(9, st));
        expect(pump(cl, [&] { return has(sev, NetEvent::Kind::Datagram); }), "datagram client → server");
        u32 who = 0;
        RemoteTrainState got;
        expect(decodeTrainState(std::ranges::find(sev, NetEvent::Kind::Datagram, &NetEvent::kind)->data, who, got) && who == 9 && got.tick == 1234 &&
                   got.front == 5678.25 && got.headlights && got.rightDoors == 1.0,
               "train state decoded");
        cl.close(1, "bye");
        sev.clear(), cev.clear();
        pump(cl, [&] { return has(sev, NetEvent::Kind::Closed); });
        expect((*server)->connectionCount() == 0, "server released the connection");
    }
    {
        ServerPin wrong = pin;
        (*wrong.fingerprint)[0] ^= 1;
        auto c = Endpoint::connect(wrong);
        Endpoint& cl = **c;
        pump(cl, [&] { return has(cev, NetEvent::Kind::Closed); });
        expect(!cl.connected() && cl.closeReason().find("fingerprint") != std::string::npos, "wrong fingerprint rejected: " + cl.closeReason());
        sev.clear(), cev.clear();
    }
    {
        // the client holds an outdated ECH config (the server rotated): rejected, no plaintext
        // fallback; the server's retry configs let it connect again
        auto other = ServerIdentity::ephemeral("ots.invalid");
        ServerPin stale = pin;
        stale.echConfigList = other->echConfigList();
        auto c = Endpoint::connect(stale);
        Endpoint& cl = **c;
        pump(cl, [&] { return has(cev, NetEvent::Kind::Closed) || cl.connected(); });
        expect(!cl.connected(), "outdated ECH config: no connection without ECH (" + cl.closeReason() + ")");
        const Bytes retry = cl.echRetryConfigs();
        expect(retry == id->echConfigList(), "retry configs = the server's current ECH config");
        stale.echConfigList = retry;
        sev.clear(), cev.clear();
        auto c2 = Endpoint::connect(stale);
        Endpoint& cl2 = **c2;
        expect(pump(cl2, [&] { return cl2.connected(); }) && cl2.echAccepted(), "reconnect with retry configs: ECH accepted");
        cl2.close(1);
        pump(cl2, [&] { return (*server)->connectionCount() == 0; });
    }
    // protocol: unknown fields are skipped, malformed records rejected
    {
        Bytes b = encode(DispatchMessage{12, DispatchOrder::Hold, 40.0 / 3.6, 99});
        b.insert(b.end(), {200, 2, 0, 1, 2}); // a field from a newer version
        const auto m = decode(b);
        expect(m && std::get<DispatchMessage>(*m).section == 12 && std::get<DispatchMessage>(*m).order == DispatchOrder::Hold && std::get<DispatchMessage>(*m).speedLimit,
               "unknown field skipped");
        b.push_back(9); // truncated record
        expect(!decode(b), "truncated field rejected");
        expect(!decode(Bytes{0xff, 0xff}), "unknown message type ignored");
    }
    {
        RemoteTrainState a{100, 1000.0, 30.0}, b{102, 1001.0, 30.1}, tele{104, 1500.0, 30.0}, fast{106, 1002, 200.0};
        expect(plausible(a, b), "plausible state accepted");
        expect(!plausible(b, tele), "teleport rejected");
        expect(!plausible(b, fast), "impossible speed rejected");
    }
    { // train states with a track graph position (A6), and without (older peers)
        RemoteTrainState s{500, 2400.0, 10.0};
        s.track = RemoteTrainState::Track{15, -1, 6374.25, 3911.5};
        Bytes wire = encodeTrainState(3, s);
        u32 who = 0;
        RemoteTrainState got;
        expect(decodeTrainState(wire, who, got) && got.track && got.track->edge == 15 && got.track->dir == -1 && got.track->k == 6374.25 && got.track->x == 3911.5 &&
                   got.front == 2400.0,
               "track position round trip");
        Bytes old = encodeTrainState(3, RemoteTrainState{500, 2400.0, 10.0});
        expect(decodeTrainState(old, who, got) && !got.track && got.front == 2400.0, "state without a track position (older peer)");
        Bytes newer = wire;
        newer.insert(newer.end(), {77, 3, 1, 2, 3}); // an extension from a newer version
        expect(decodeTrainState(newer, who, got) && got.track && got.track->edge == 15, "unknown state extension skipped");
        wire.pop_back(); // truncated extension
        expect(!decodeTrainState(wire, who, got), "truncated state extension rejected");
        // plausibility in the sender's own coordinate: rail 0's position may jump where it rejoins
        RemoteTrainState p{100, 2300.0, 6.0}, q{102, 1000.0, 6.0};
        p.track = RemoteTrainState::Track{14, 1, 0.0, 4000.0};
        q.track = RemoteTrainState::Track{7, -1, 6374.0, 4000.2};
        expect(plausible(p, q), "rejoining rail 0 elsewhere is no teleport in the train coordinate");
    }
    phx::log::info("net selftest: {} failures", fails);
    return fails ? 1 : 0;
}

// Server + two drivers + a dispatcher in one process, each with its own simulation: the
// drivers see each other's trains, dispatcher orders reach everyone, drivers cannot dispatch.
int netSession(Args a) {
    using namespace net;
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(a[0]), lib);
    if (!loaded) return phx::log::error("{}", loaded.error()), 1;
    const Route& route = loaded->route;
    const auto def = loadTrain(pathOf(a[1]), lib);
    if (!def) return phx::log::error("{}", def.error()), 1;
    int fails = 0;
    auto expect = [&](bool ok, std::string_view what) {
        if (!ok) ++fails;
        (ok ? phx::log::info("session: ok   {}", what) : phx::log::error("session: FAIL {}", what));
    };
    auto id = ServerIdentity::ephemeral("ots.invalid");
    auto server = SessionServer::start(*id, {.port = 0, .bindAddress = "127.0.0.1", .password = "pw", .routeHash = 77, .sectionCount = route.sections.size()});
    if (!server) return phx::log::error("{}", server.error()), 1;
    (*server)->onLog = [](std::string_view s) { phx::log::info("server: {}", s); };
    const ServerPin pin{"127.0.0.1", (*server)->port(), "train.server", id->fingerprint(), id->echConfigList()};
    struct Peer {
        std::unique_ptr<Simulation> sim;
        std::unique_ptr<SessionClient> net;
    };
    auto join = [&](std::string name, Role role, double startOffset, std::string password = "pw", u64 routeHash = 77) {
        Peer p;
        p.sim = std::make_unique<Simulation>(route, *def);
        p.sim->start();
        p.sim->train->placeAt(p.sim->train->front + startOffset);
        Hello h;
        h.name = std::move(name), h.role = role, h.routeHash = routeHash, h.password = std::move(password), h.trainFolder = "KTX";
        p.net = std::move(*SessionClient::connect(pin, h));
        p.net->trainFor = [&](const PlayerInfo&) { return &*def; };
        return p;
    };
    std::vector<Peer> peers;
    peers.push_back(join("A", Role::Driver, 0.0));
    peers.push_back(join("B", Role::Driver, 2000.0));
    peers.push_back(join("관제사", Role::Dispatcher, 0.0));
    Peer intruder = join("X", Role::Driver, 0.0, "wrong");
    Peer otherRoute = join("Y", Role::Driver, 0.0, "pw", 78);
    // 6 s of play: A drives off, the others stand
    for (int i = 0; i < 360; ++i) {
        (*server)->poll(0);
        for (Peer* p : {&peers[0], &peers[1], &peers[2], &intruder, &otherRoute}) {
            TrainSim& t = *p->sim->train;
            if (p == &peers[0]) t.reverser = 1, t.powerNotch = t.maxPower(), t.brakeNotch = 0;
            p->sim->step();
            p->net->poll(*p->sim, 0);
            p->net->sendState(*p->sim);
        }
        if (i == 180) peers[2].net->sendDispatch(u32(route.sections.size() / 2), DispatchOrder::Hold, 30.0 / 3.6);
        if (i == 200) peers[0].net->sendDispatch(0, DispatchOrder::Proceed, std::nullopt); // not allowed
        if (i == 220 && !route.network.switches.empty()) { // a driver throws the last switch (no train near it)
            const std::size_t last = route.network.switches.size() - 1;
            if (peers[1].sim->setSwitch(last, true)) peers[1].net->sendSwitch(u32(last), true);
        }
        std::this_thread::sleep_for(std::chrono::microseconds(16667));
    }
    expect(peers[0].net->echAccepted() && peers[0].net->joined(), "driver A joined over ECH");
    expect((*server)->playerCount() == 3, std::format("3 players admitted ({})", (*server)->playerCount()));
    expect(intruder.net->status().find("wrong password") != std::string::npos, "wrong password rejected: " + intruder.net->status());
    expect(otherRoute.net->status().find("different route") != std::string::npos, "different route rejected: " + otherRoute.net->status());
    const PlayerTrain* aAtB = peers[1].sim->player(peers[0].net->playerId());
    expect(aAtB && aAtB->present, "B sees A's train");
    if (aAtB) {
        const double err = std::abs(aAtB->train->front - peers[0].sim->train->front);
        const double v = peers[0].sim->train->speed;
        // ≈ 100 ms interpolation delay plus a frame or two of network latency
        expect(err < std::max(2.0, v * 0.25), std::format("A at B within the interpolation delay ({:.2f} m behind at {:.1f} km/h)", err, v * 3.6));
    }
    const std::size_t held = route.sections.size() / 2;
    bool allHeld = true;
    for (Peer& p : peers) allHeld = allHeld && p.sim->dispatchState[held].order == DispatchOrder::Hold && p.sim->dispatchState[held].speedLimit;
    expect(allHeld, "dispatcher hold reached every client");
    if (!route.network.switches.empty()) {
        bool thrown = true;
        for (Peer& p : peers) thrown = thrown && p.sim->switchPositions.back() == 1;
        expect(thrown, "a thrown switch reached every client");
    }
    expect(peers[1].sim->dispatchState[0].order == DispatchOrder::None, "driver's dispatcher order refused");
    phx::log::info("net session: {} failures (states rejected: {})", fails, (*server)->rejectedStates);
    return fails ? 1 : 0;
}




// A train passing a listener, generated (audio/RailNoise) and written to a stereo WAV: each car's
// sound heard with the audio system's distance gain, delayed by the sound's travel (the Doppler
// shift comes from that), panned by where the car is. Prints the levels.
//   ots_check --rail-sound <out.wav> [km/h] [distance m] [cars] [joint spacing m] [train folder]
//   (OTS_RAIL_CURVE=<m>: the track a curve of that radius — curve squeal)
// (train folder: its cars' running gear from its opentrainsim.json, docs/train-sound.md)
// The place's sound (audio/Ambience): a stereo WAV of its two voices.
int ambienceSound(Args a) {
    AmbienceInput in;
    // the weather (render Weather's presets: wind at the clouds' height, rain, snow), or a wind (m/s)
    double wind = 8.0, rain = 0.0, snow = 0.0;
    if (a.size() > 1) {
        if (a[1] == "rain") rain = 0.6;
        else if (a[1] == "storm") wind = 20.0, rain = 1.0;
        else if (a[1] == "snow") snow = 0.7;
        else if (const auto v = parseDouble(a[1])) wind = *v;
    }
    in.wind = 0.5 * wind, in.rain = rain, in.snow = snow; // (as the game: the ground's wind half the clouds')
    in.hour = a.size() > 2 ? parseDouble(a[2]).value_or(12.0) : 12.0;
    AmbienceMap map;
    if (a.size() > 3) {
        AmbienceMap::Zone z{.from = -1e9, .to = 1e9};
        if (!habitatPreset(a[3], z.habitat)) return phx::log::error("habitat: country, forest, field, town or water"), 1;
        map.zones.push_back(z);
    }
    in.habitat = map.at(0.0);
    const double seconds = a.size() > 4 ? parseDouble(a[4]).value_or(20.0) : 20.0;
    in.month = a.size() > 5 ? std::atoi(std::string(a[5]).c_str()) : 0;
    constexpr int fs = 32000;
    // the game's voices: the recordings in data/assets/sounds/ambience if there are any (loaded
    // as asked for), else the synthesis alone
    const auto clips = std::make_shared<AmbienceClips>(AmbienceClips::installed(), true);
    phx::log::info("ambience: {}", clips->empty() ? "synthesised (no recordings)" : "recordings");
    AmbienceVoice l(clips, fs, 0x6A09E667u), r(clips, fs, 0x6A09E667u * 2u);
    l.set(in), r.set(in);
    const std::size_t n = std::size_t(seconds * fs);
    std::vector<std::int16_t> left(n), right(n), pcm(2 * n);
    for (std::size_t at = 0; at < n; at += 512) { // (in the game's blocks)
        const std::size_t m = std::min<std::size_t>(512, n - at);
        l.render(std::span(left.data() + at, m)), r.render(std::span(right.data() + at, m));
    }
    double sum = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        // each ear mostly its own side (the voices stand 5 m to either side)
        pcm[2 * i] = std::int16_t((3 * left[i] + right[i]) / 4), pcm[2 * i + 1] = std::int16_t((left[i] + 3 * right[i]) / 4);
        sum += double(left[i]) * left[i];
    }
    std::ofstream f(pathOf(a[0]), std::ios::binary);
    auto u32le = [&](std::uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16le = [&](std::uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    f.write("RIFF", 4), u32le(36 + std::uint32_t(pcm.size() * 2)), f.write("WAVEfmt ", 8), u32le(16), u16le(1), u16le(2), u32le(fs), u32le(fs * 4), u16le(4), u16le(16);
    f.write("data", 4), u32le(std::uint32_t(pcm.size() * 2)), f.write(reinterpret_cast<const char*>(pcm.data()), std::streamsize(pcm.size() * 2));
    phx::log::info("ambience: wind {:.1f} m/s, rain {:.1f}, snow {:.1f}, {:.1f} h, {}: {:.0f} s, rms {:.1f} dBFS → {}", in.wind, in.rain, in.snow, in.hour,
                   a.size() > 3 ? std::string(a[3]) : "country", seconds, 10.0 * std::log10(sum / double(n) / (32768.0 * 32768.0) + 1e-12), a[0]);
    return f ? 0 : 1;
}

// The trackside signs and the km post as meshes (route/NativeRoute): each made, finite and about
// the size a sign is (the catalog's: discs 0.6 m across, plates, the post a few metres high).
int signMeshes(Args) {
    struct Item {
        std::string name;
        StaticMesh mesh;
        double minHeight, maxHeight;
    };
    std::vector<Item> items;
    items.push_back({"starting signal, stop", nativeStartingSignalMesh(0), 5.7, 6.2});
    items.push_back({"starting signal, proceed", nativeStartingSignalMesh(1), 5.7, 6.2});
    items.push_back({"starting signal, extinguished", nativeStartingSignalMesh(2), 5.7, 6.2});
    items.push_back({"calling-on, cleared", nativeCallingOnSignalMesh(true), 1.0, 1.4});
    items.push_back({"calling-on, no indication", nativeCallingOnSignalMesh(false), 1.0, 1.4});
    for (int st = 0; st < 4; ++st) items.push_back({std::format("repeating {}", st), nativeRepeatingSignalMesh(st), 1.0, 1.4});
    items.push_back({"colour-light, extinguished", nativeSignalMesh(5), 5.7, 6.2});
    items.push_back({"home signal, extinguished", nativeSignalMesh(5, true), 5.7, 6.2});
    items.push_back({"stop 10", nativeSignMesh("stop", "10"), 2.5, 3.6});
    items.push_back({"stop 16", nativeSignMesh("stop", "16"), 2.5, 3.6});
    items.push_back({"speed 120", nativeSignMesh("speed", "120"), 2.0, 3.2});
    items.push_back({"speed 45", nativeSignMesh("speed", "45"), 2.0, 3.2});
    items.push_back({"buffer", nativeSignMesh("buffer", ""), 1.4, 2.0});
    for (const char* k : {"neutral_warning", "neutral_off", "neutral_start", "neutral_on"}) items.push_back({k, nativeSignMesh(k, ""), 2.0, 3.4});
    items.push_back({"km post 32 + 0.4 (major)", nativeKmPostMesh(32, 4, true), 1.6, 3.2});
    items.push_back({"km post 441 + 0.2", nativeKmPostMesh(441, 2, false), 1.6, 3.2});
    int bad = 0;
    for (Item& it : items) {
        it.mesh.computeBounds();
        bool finite = true;
        for (const SubMesh& p : it.mesh.parts)
            for (const auto& v : p.vertices) finite = finite && std::isfinite(v.pos.x) && std::isfinite(v.pos.y) && std::isfinite(v.pos.z);
        const double top = it.mesh.bmax.y;
        const bool ok = !it.mesh.empty() && finite && it.mesh.triangleCount() > 10 && top >= it.minHeight && top <= it.maxHeight;
        bad += !ok;
        phx::log::info("{:<28} {} {:4} triangles in {} parts, x {:.2f}…{:.2f}, y {:.2f}…{:.2f}, z {:.2f}…{:.2f}", it.name, ok ? "ok  " : "FAIL", it.mesh.triangleCount(), it.mesh.parts.size(),
                       it.mesh.bmin.x, it.mesh.bmax.x, it.mesh.bmin.y, it.mesh.bmax.y, it.mesh.bmin.z, it.mesh.bmax.z);
    }
    return bad ? 1 : 0;
}

int railSound(Args a) {
    constexpr double kPi = 3.14159265358979323846;
    const double kmh = a.size() > 1 ? parseDouble(a[1]).value_or(100.0) : 100.0;
    const double dist = a.size() > 2 ? parseDouble(a[2]).value_or(10.0) : 10.0;
    const int cars = a.size() > 3 ? std::max(1, std::atoi(std::string(a[3]).c_str())) : 10;
    const double spacing = a.size() > 4 ? parseDouble(a[4]).value_or(25.0) : 25.0;
    const char* curveEnv = std::getenv("OTS_RAIL_CURVE");
    const double curve = curveEnv ? std::atof(curveEnv) : 0.0;
    std::vector<RailVehicle> vehicles; // (per car of the train given, repeated past its last)
    std::vector<CarDef> trainCars;
    std::vector<bool> motors;
    if (a.size() > 5) {
        ObjectLibrary lib;
        const auto def = loadTrain(pathOf(a[5]), lib);
        if (!def) return phx::log::error("{}", def.error()), 1;
        vehicles = def->railVehicles;
        trainCars = def->cars;
        for (const CarDef& c : def->cars) motors.push_back(c.motor);
    }
    constexpr int fs = 48000;
    constexpr double kSoundSpeed = 343.0, kRadius = 6.0;
    const double v = kmh / 3.6;
    // the cars as the train has them (length, coupler gap, bogie positions), else 20 m cars with
    // bogies 14 m apart; repeated past the train's last car
    const std::size_t nCars = static_cast<std::size_t>(cars);
    std::vector<double> carCentre(nCars), carLength(nCars), carFront(nCars), carRear(nCars);
    double along = 0.0;
    for (int c = 0; c < cars; ++c) {
        const CarDef* cd = trainCars.empty() ? nullptr : &trainCars[std::size_t(c) % trainCars.size()];
        const double len = cd ? cd->length : 20.0;
        carLength[std::size_t(c)] = len, carCentre[std::size_t(c)] = along + 0.5 * len;
        carFront[std::size_t(c)] = cd ? cd->frontAxle : 7.0, carRear[std::size_t(c)] = cd ? cd->rearAxle : -7.0;
        along += len + (cd ? cd->couplerGap : 0.0);
    }
    const double trainLength = along;
    const double run = 2.0 * 250.0 + trainLength;      // from 250 m before to 250 m after
    const double seconds = run / v;
    const std::size_t n = std::size_t(seconds * fs);
    // the source signal of each car (its own time), then heard at the listener
    std::vector<std::vector<float>> src(std::size_t(cars), std::vector<float>(n + std::size_t(fs)));
    for (int c = 0; c < cars; ++c) {
        RailNoiseSynth synth(fs, 0x9E3779B9u * u32(c + 1));
        std::vector<std::int16_t> block(480);
        for (std::size_t at = 0; at < src[std::size_t(c)].size(); at += block.size()) {
            const double t = double(at) / fs;
            const double centre = -250.0 + v * t - carCentre[std::size_t(c)]; // the car's centre along the track (listener at 0)
            RailNoiseInput in;
            in.speed = v;
            in.axleCount = 4;
            { // its axles: its bogies and theirs (railAxles), as the game places them
                const bool firstOfItsKind = c == 0 || vehicles.empty() || !vehicles[std::size_t(c - 1) % vehicles.size()].articulated;
                in.axleCount = railAxles(in.vehicle, centre + 10000.0, carLength[std::size_t(c)], centre + 10000.0 + carFront[std::size_t(c)], centre + 10000.0 + carRear[std::size_t(c)], firstOfItsKind, in.axles);
            }
            in.motor = motors.empty() ? c % 2 == 1 : bool(motors[std::size_t(c) % motors.size()]);
            if (!vehicles.empty()) in.vehicle = vehicles[std::size_t(c) % vehicles.size()];
            in.torque = 0.3;
            in.aero = c == 0 || c == cars - 1 ? 2.0 : 1.0;
            in.distance = std::hypot(centre, dist);
            in.jointSpacing = spacing;
            in.curveRadius = curve;
            synth.set(in);
            const std::size_t m = std::min(block.size(), src[std::size_t(c)].size() - at);
            synth.render(std::span(block.data(), m));
            for (std::size_t i = 0; i < m; ++i) src[std::size_t(c)][at + i] = float(block[i]) / 32000.0f;
        }
    }
    std::vector<float> left(n), right(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double t = double(i) / fs;
        for (int c = 0; c < cars; ++c) {
            // where the car was when what is heard now left it (solved iteratively: d = c·delay)
            double delay = 0.0;
            for (int it = 0; it < 3; ++it) delay = std::hypot(-250.0 + v * (t - delay) - carCentre[std::size_t(c)], dist) / kSoundSpeed;
            const double x = -250.0 + v * (t - delay) - carCentre[std::size_t(c)];
            const double d = std::hypot(x, dist);
            const double g = d < 2.0 * kRadius ? 1.0 - d * d * (4.0 * kRadius - d) / (16.0 * kRadius * kRadius * kRadius) : kRadius / d;
            const double ts = (t - delay) * fs;
            if (ts < 0.0) continue;
            const std::size_t k = std::size_t(ts);
            if (k + 1 >= src[std::size_t(c)].size()) continue;
            const double frac = ts - double(k);
            const double y = (src[std::size_t(c)][k] * (1.0 - frac) + src[std::size_t(c)][k + 1] * frac) * g * kRailStreamGain; // (as the game's stream)
            const double pan = std::clamp(0.5 + 0.5 * x / std::max(d, 1.0), 0.0, 1.0); // (the track runs left to right)
            left[i] += float(y * std::cos(pan * kPi / 2.0)), right[i] += float(y * std::sin(pan * kPi / 2.0));
        }
    }
    { // the track by the listener (fixed: the rail's singing, the wake), as the game's track voice
        TrackSoundSynth track(fs, 0xA511E9B3u);
        std::vector<std::int16_t> block(480);
        const double d = dist;
        const double g = d < 2.0 * kRadius ? 1.0 - d * d * (4.0 * kRadius - d) / (16.0 * kRadius * kRadius * kRadius) : kRadius / d;
        std::array<double, 8> ax{};
        for (std::size_t at = 0; at < n; at += block.size()) {
            const double t = double(at) / fs;
            TrackSoundInput in;
            in.speed = v;
            double load = 0.0;
            for (int c = 0; c < cars && in.axleCount < int(in.axles.size()) - 8; ++c) {
                const double centre = -250.0 + v * t - carCentre[std::size_t(c)];
                const RailVehicle rv = vehicles.empty() ? RailVehicle{} : vehicles[std::size_t(c) % vehicles.size()];
                const bool first = c == 0 || vehicles.empty() || !vehicles[std::size_t(c - 1) % vehicles.size()].articulated;
                const int k = railAxles(rv, centre, carLength[std::size_t(c)], centre + carFront[std::size_t(c)], centre + carRear[std::size_t(c)], first, ax);
                for (int i = 0; i < k; ++i) in.axles[std::size_t(in.axleCount++)] = float(ax[std::size_t(i)]), load += rv.axleLoad / 14.3;
            }
            in.axleLoad = in.axleCount ? load / in.axleCount : 1.0;
            in.tail = -250.0 + v * t - trainLength;
            track.set(in);
            const std::size_t m = std::min(block.size(), n - at);
            track.render(std::span(block.data(), m));
            for (std::size_t i = 0; i < m; ++i) {
                const float y = float(block[i] / 32000.0 * g * kRailStreamGain * 0.7071);
                left[at + i] += y, right[at + i] += y;
            }
        }
    }
    double peak = 0.0, sum = 0.0, maxRms = 0.0, win = 0.0;
    const std::size_t w = fs / 8;
    for (std::size_t i = 0; i < n; ++i) {
        const double e = 0.5 * (double(left[i]) * left[i] + double(right[i]) * right[i]);
        peak = std::max({peak, double(std::abs(left[i])), double(std::abs(right[i]))}), sum += e, win += e;
        if (i >= w) win -= 0.5 * (double(left[i - w]) * left[i - w] + double(right[i - w]) * right[i - w]);
        maxRms = std::max(maxRms, std::sqrt(std::max(0.0, win) / double(w)));
    }
    // 16-bit stereo WAV
    std::ofstream f(pathOf(a[0]), std::ios::binary);
    auto u32le = [&](u32 x) { f.write(reinterpret_cast<const char*>(&x), 4); };
    auto u16le = [&](u16 x) { f.write(reinterpret_cast<const char*>(&x), 2); };
    f.write("RIFF", 4), u32le(u32(36 + n * 4)), f.write("WAVEfmt ", 8), u32le(16), u16le(1), u16le(2), u32le(fs), u32le(fs * 4), u16le(4), u16le(16), f.write("data", 4), u32le(u32(n * 4));
    for (std::size_t i = 0; i < n; ++i) {
        u16le(u16(std::int16_t(std::lround(std::clamp(double(left[i]), -1.0, 1.0) * 32767.0))));
        u16le(u16(std::int16_t(std::lround(std::clamp(double(right[i]), -1.0, 1.0) * 32767.0))));
    }
    phx::log::info("rail sound: {} cars at {:.0f} km/h, {:.0f} m away, joints every {:.0f} m: {:.1f} s, peak {:.2f} ({:.1f} dBFS), loudest 1/8 s {:.1f} dBFS, mean {:.1f} dBFS → {}",
                   cars, kmh, dist, spacing, seconds, peak, 20.0 * std::log10(std::max(peak, 1e-9)), 20.0 * std::log10(std::max(maxRms, 1e-9)),
                   10.0 * std::log10(std::max(sum / double(n), 1e-18)), a[0]);
    return peak > 1.0 ? 1 : 0;
}

// The cars' roll (cant) as drawn: a train driven along the route, each step shown at four
// interpolated frames (as the game draws at 240 fps); reports the largest roll change between
// frames and where — a stepped cant shows as jumps far above the smooth per-frame change.
//   ots_check --roll-probe <route> <train folder> [seconds]
int rollProbe(Args a) {
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(a[0]), lib);
    if (!loaded) return phx::log::error("{}", loaded.error()), 1;
    const auto def = loadTrain(pathOf(a[1]), lib);
    if (!def) return phx::log::error("{}", def.error()), 1;
    const double seconds = a.size() > 2 ? parseDouble(a[2]).value_or(300.0) : 300.0;
    Simulation sim(loaded->route, *def);
    sim.start();
    auto rollOf = [](const CarPose& c) { return std::asin(std::clamp(c.X.y, -1.0, 1.0)) * 180.0 / 3.14159265358979; }; // side axis against the vertical
    std::vector<double> last;
    double worstJump = 0.0, worstAt = 0.0, sumAbs = 0.0, maxRoll = 0.0;
    long frames = 0, jumps = 0;
    for (int i = 0; i < int(seconds * 60.0); ++i) {
        TrainSim& t = *sim.train;
        t.reverser = 1, t.powerNotch = std::abs(t.speed) < 100.0 / 3.6 ? t.maxPower() : 0, t.brakeNotch = 0;
        sim.step();
        for (int f = 1; f <= 4; ++f) {
            sim.interpolate(f / 4.0);
            if (last.size() != t.cars.size()) last.assign(t.cars.size(), std::nan(""));
            for (std::size_t c = 0; c < t.cars.size(); ++c) {
                const double r = rollOf(t.cars[c]);
                maxRoll = std::max(maxRoll, std::abs(r));
                if (!std::isnan(last[c])) {
                    const double d = std::abs(r - last[c]);
                    sumAbs += d, ++frames;
                    if (d > worstJump) worstJump = d, worstAt = t.front;
                    if (d > 0.05) ++jumps; // (0.05° in a 240th of a second: a step, not a transition)
                }
                last[c] = r;
            }
        }
    }
    phx::log::info("roll probe: {} frames, max roll {:.2f}°, mean change {:.4f}°/frame, largest {:.3f}° at {:.0f} m, {} jumps over 0.05°", frames, maxRoll,
                   frames ? sumAbs / double(frames) : 0.0, worstJump, worstAt, jumps);
    return 0;
}

// Load on a running ots_server: N clients join its invite link (each a small simulation of its
// own, its train driving off), and for `seconds` step, poll and send state at 60 Hz from one
// thread. Reports how long joining took, how many of the others each client sees, how far behind
// their positions are (the effective delay: interpolation + network), the achieved rate, and the
// server process's CPU, RSS and threads (pid given: from /proc).
//   ots_check --net-load <invite> <route> <train folder> <clients> [seconds] [server pid] [password] [first]
// (first: the index of its first client — several processes take different spots on the line)
int netLoad(Args a) {
    using namespace net;
    const auto pin = parseInviteLink(a[0]);
    if (!pin) return phx::log::error("invite: {}", pin.error()), 1;
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(a[1]), lib);
    if (!loaded) return phx::log::error("{}", loaded.error()), 1;
    const Route& route = loaded->route;
    const auto def = loadTrain(pathOf(a[2]), lib);
    if (!def) return phx::log::error("{}", def.error()), 1;
    const int clients = std::atoi(std::string(a[3]).c_str());
    const double seconds = a.size() > 4 ? parseDouble(a[4]).value_or(30.0) : 30.0;
    const int pid = a.size() > 5 ? std::atoi(std::string(a[5]).c_str()) : 0;
    const std::string password = a.size() > 6 && a[6] != "-" ? std::string(a[6]) : std::string();
    const int first = a.size() > 7 ? std::atoi(std::string(a[7]).c_str()) : 0;
    const u64 hash = fileHash(pathOf(a[1])); // (a route file: what ots_server --route hashes)
    auto procStat = [&](double& cpuSec, long& rssKb, long& threads) {
        cpuSec = 0, rssKb = threads = 0;
        if (!pid) return;
        std::ifstream st(std::format("/proc/{}/stat", pid));
        std::string all((std::istreambuf_iterator<char>(st)), {});
        const auto close = all.rfind(')');
        if (close == std::string::npos) return;
        std::istringstream rest(all.substr(close + 2));
        std::vector<std::string> f;
        for (std::string x; rest >> x;) f.push_back(x);
        if (f.size() > 20) cpuSec = (std::stod(f[11]) + std::stod(f[12])) / double(sysconf(_SC_CLK_TCK)), threads = std::stol(f[17]);
        std::ifstream status(std::format("/proc/{}/status", pid));
        for (std::string line; std::getline(status, line);)
            if (line.rfind("VmRSS:", 0) == 0) rssKb = std::atol(line.c_str() + 6);
    };
    struct Peer {
        std::unique_ptr<Simulation> sim;
        std::unique_ptr<SessionClient> net;
        double joinedAt = -1.0;
        u64 tick0 = 0; // its simulation's tick when the run began
    };
    std::vector<Peer> peers;
    const double length = route.sections.empty() ? 20000.0 : std::max(2000.0, route.sections.back().trackPos);
    const auto t0 = std::chrono::steady_clock::now();
    auto since = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    for (int i = 0; i < clients; ++i) {
        Peer p;
        p.sim = std::make_unique<Simulation>(route, *def);
        p.sim->start();
        p.sim->train->placeAt(std::fmod(500.0 + double(first + i) * 1000.0, length - 500.0)); // (a km apart: no two on one spot)
        Hello h;
        if (std::getenv("OTS_LOAD_NO_BATCH")) h.caps &= ~net::kCapStateBatch; // (A/B: the server relays one datagram per state)
        h.name = std::format("load{:03}", first + i), h.role = Role::Driver, h.routeHash = hash, h.password = password, h.trainFolder = "KTX";
        auto c = SessionClient::connect(*pin, h);
        if (!c) return phx::log::error("client {}: {}", i, c.error()), 1;
        p.net = std::move(*c);
        p.net->trainFor = [&](const PlayerInfo&) { return &*def; };
        peers.push_back(std::move(p));
    }
    phx::log::info("net load: {} clients connecting to {}:{}", clients, pin->host, pin->port);
    double cpu0, cpu1;
    long rss0, rss1, thr0, thr1;
    procStat(cpu0, rss0, thr0);
    const double tStart = since();
    for (Peer& p : peers) p.tick0 = p.sim->tick;
    long steps = 0;
    double worstStepMs = 0.0, nextReport = 5.0;
    std::vector<double> delays, seenFrac;
    auto sample = [&](bool keep) {
        double seenSum = 0;
        std::vector<double> d;
        for (Peer& p : peers) {
            int seen = 0;
            for (Peer& q : peers) {
                if (&p == &q || !q.net->joined()) continue;
                const PlayerTrain* o = p.sim->player(q.net->playerId());
                if (!o || !o->present) continue;
                ++seen;
                // the age of the newest state it has of q (q's tick now − that state's tick, both
                // on the clock: the relay latency, without the interpolation delay)
                if (!o->states.empty() && q.sim->tick >= o->states.back().tick) d.push_back(double(q.sim->tick - o->states.back().tick) * Simulation::kStep * 1000.0);
            }
            seenSum += clients > 1 ? double(seen) / double(clients - 1) : 1.0;
        }
        std::ranges::sort(d);
        auto q = [&](double f) { return d.empty() ? 0.0 : d[std::min(d.size() - 1, std::size_t(f * double(d.size())))]; };
        if (keep) delays.insert(delays.end(), d.begin(), d.end()), seenFrac.push_back(seenSum / clients);
        return std::format("sees {:.1f}% of the others, state age p50 {:.0f} / p95 {:.0f} / p99 {:.0f} ms", 100.0 * seenSum / clients, q(0.5), q(0.95), q(0.99));
    };
    while (since() - tStart < seconds) {
        const auto s0 = std::chrono::steady_clock::now();
        // as the game: the simulations keep to the clock (fixed steps, catching up after a slow
        // pass) — the tick a client converts the others' states with assumes so
        const u64 due = u64((since() - tStart) / Simulation::kStep) + 1;
        for (Peer& p : peers) {
            TrainSim& t = *p.sim->train;
            t.reverser = 1, t.powerNotch = std::abs(t.speed) < 80.0 / 3.6 ? t.maxPower() : 0, t.brakeNotch = 0; // (up to 80 km/h, then coast)
            for (int k = 0; k < 10 && (k == 0 || p.sim->tick < p.tick0 + due); ++k) p.sim->step();
            p.net->poll(*p.sim, 0);
            p.net->sendState(*p.sim);
            if (p.joinedAt < 0 && p.net->joined()) p.joinedAt = since() - tStart;
        }
        ++steps;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s0).count();
        worstStepMs = std::max(worstStepMs, ms);
        const double el = since() - tStart;
        if (el >= nextReport) {
            nextReport += 5.0;
            int joined = 0;
            for (Peer& p : peers) joined += p.net->joined();
            phx::log::info("net load {:4.0f} s: {} joined, {}", el, joined, sample(el > 10.0));
        }
        const double rest = 1000.0 / 60.0 - ms;
        if (rest > 0) std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(rest));
    }
    procStat(cpu1, rss1, thr1);
    const double el = since() - tStart;
    int joined = 0, closed = 0;
    std::vector<double> joins;
    std::map<std::string, int> why;
    for (Peer& p : peers) {
        joined += p.net->joined(), closed += p.net->closed();
        if (p.joinedAt >= 0) joins.push_back(p.joinedAt);
        if (!p.net->joined() || p.net->closed()) ++why[p.net->status()];
    }
    for (const auto& [w, n] : why) phx::log::info("net load result: {} client(s): {}", n, w);
    std::ranges::sort(joins), std::ranges::sort(delays);
    auto pick = [](const std::vector<double>& v, double f) { return v.empty() ? 0.0 : v[std::min(v.size() - 1, std::size_t(f * double(v.size())))]; };
    const double seen = seenFrac.empty() ? 0.0 : std::accumulate(seenFrac.begin(), seenFrac.end(), 0.0) / double(seenFrac.size());
    phx::log::info("net load result: clients {}, joined {}, closed {}, join p50 {:.2f} s / max {:.2f} s, client loop {:.1f} Hz (worst step {:.1f} ms)", clients, joined, closed,
                   pick(joins, 0.5), joins.empty() ? 0.0 : joins.back(), double(steps) / el, worstStepMs);
    phx::log::info("net load result: sees {:.1f}% of the others, state age p50 {:.0f} / p95 {:.0f} / p99 {:.0f} ms", 100.0 * seen, pick(delays, 0.5), pick(delays, 0.95), pick(delays, 0.99));
    if (pid) phx::log::info("net load result: server CPU {:.1f}% of a core, RSS {:.1f} → {:.1f} MB, threads {}", 100.0 * (cpu1 - cpu0) / el, rss0 / 1024.0, rss1 / 1024.0, thr1);
    return joined == clients ? 0 : 1;
}

// Rule-based NLP: the sentence corpus (accuracy report) and every phrasing in the phrase bank
// recognised as its own intent in each procedure context.
int nlpCheck(Args a) {
    using namespace voice;
    auto nlp = NLP::load(radio::contentDir() / "nlp/ko");
    if (!nlp) return phx::log::error("{}", nlp.error()), 1;
    for (const char* st : {"대전", "서대구", "동대구", "서울", "광명", "천안아산", "오송", "김천구미", "신경주", "울산", "부산"}) nlp->addStation(st);
    const std::filesystem::path corpus = a.empty() ? std::filesystem::path(OTS_CONTENT_DIR) / "../tests/nlp/radio.ko.txt" : pathOf(a[0]);
    std::ifstream in(corpus);
    if (!in) return phx::log::error("{}: cannot read", corpus.string()), 1;
    int total = 0, right = 0;
    auto trim = [](std::string s) {
        while (!s.empty() && s.back() == ' ') s.pop_back();
        while (!s.empty() && s.front() == ' ') s.erase(s.begin());
        return s;
    };
    for (std::string line; std::getline(in, line);) {
        if (line.empty() || line[0] == '#') continue;
        const std::size_t p1 = line.find('|'), p2 = line.find('|', p1 + 1);
        if (p2 == std::string::npos) continue;
        const std::string cands = trim(line.substr(0, p1)), sentence = trim(line.substr(p1 + 1, p2 - p1 - 1));
        std::istringstream want(line.substr(p2 + 1));
        std::string intent;
        want >> intent;
        std::vector<std::string> candidates;
        if (cands != "*")
            for (std::istringstream cs(cands); std::getline(cs, line, ',');) candidates.push_back(trim(line));
        const Recognition r = nlp->recognise(sentence, candidates);
        bool ok = intent == "-" ? !r.intent : r.intent == intent;
        for (std::string kv; want >> kv;) {
            const std::size_t eq = kv.find('=');
            const std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
            const Slots& sl = r.analysis.slots;
            if (k == "train") ok = ok && sl.train && std::to_string(*sl.train) == v;
            else if (k == "speed") ok = ok && sl.speed && std::format("{:.0f}", *sl.speed) == v;
            else if (k == "station") ok = ok && sl.station == v;
        }
        ++total, right += ok;
        if (!ok) {
            std::string lemmas;
            for (const std::string& l : r.analysis.lemmas) lemmas += l + " ";
            phx::log::error("nlp: \"{}\" → {} ({:.2f}), want {} | {}| {}", sentence, r.intent.value_or("-"), r.ranked.empty() ? 0.0 : r.ranked[0].score,
                            line.substr(0, 0) + intent, lemmas, r.analysis.normalised);
        }
    }
    phx::log::info("nlp corpus: {}/{} ({:.0f} %)", right, total, 100.0 * right / std::max(total, 1));
    // the phrase bank must be understood in its own procedures
    auto procs = radio::loadProcedures(radio::contentDir() / "radio/procedures.ko.json");
    auto bank = radio::PhraseBank::load(radio::contentDir() / "radio/phrases.ko.json");
    if (!procs || !bank) return phx::log::error("{}", !procs ? procs.error() : bank.error()), 1;
    int ptotal = 0, pright = 0;
    const radio::Fields fields{{"train", "101"}, {"station", "대전"}, {"speed", "30"}};
    for (const radio::Procedure& p : *procs)
        for (const auto& [nid, node] : p.nodes) {
            std::vector<std::string> cands;
            for (const radio::Option& o : node.options) cands.push_back(o.intent);
            for (const radio::Option& o : node.options)
                for (int k = 0; k < 12; ++k) { // every phrasing (random choice, recent avoided)
                    bank->rng.seed(u32(k * 7919 + ptotal));
                    const std::string text = bank->compose(o.intent, fields, node.speaker);
                    const Recognition r = nlp->recognise(text, cands);
                    ++ptotal;
                    if (r.intent == o.intent) ++pright;
                    else phx::log::error("phrase: {}.{} \"{}\" → {} (want {})", p.id, nid, text, r.intent.value_or("-"), o.intent);
                }
        }
    phx::log::info("phrase bank in context: {}/{}", pright, ptotal);
    return right == total && pright == ptotal ? 0 : 1;
}

// A departure conversation on a real route: driver phrases → NLP → procedure, the AI
// dispatcher answers; the departure hold is lifted only through the permission.
int radioCheck(Args a) {
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(a[0]), lib);
    if (!loaded) return phx::log::error("{}", loaded.error()), 1;
    const Route& route = loaded->route;
    const auto def = loadTrain(pathOf(a[1]), lib);
    if (!def) return phx::log::error("{}", def.error()), 1;
    auto nlp = voice::NLP::load(radio::contentDir() / "nlp/ko");
    auto procs = radio::loadProcedures(radio::contentDir() / "radio/procedures.ko.json");
    auto bank = radio::PhraseBank::load(radio::contentDir() / "radio/phrases.ko.json");
    if (!nlp || !procs || !bank) return phx::log::error("radio content missing"), 1;
    for (const Station& st : route.stations) nlp->addStation(radio::stationName(st.name));
    Simulation sim(route, *def);
    sim.start();
    int fails = 0;
    auto expect = [&](bool ok, std::string_view what) {
        if (!ok) ++fails;
        (ok ? phx::log::info("radio: ok   {}", what) : phx::log::error("radio: FAIL {}", what));
    };
    for (std::size_t i = 0; i < std::min<std::size_t>(3, route.stations.size()); ++i)
        phx::log::info("  station {} '{}' stop {:.0f} m mode {} | train front {:.0f} m", i, route.stations[i].name,
                       route.stations[i].stopPosition(int(def->cars.size())), int(route.stations[i].mode), sim.train->front);
    const auto sig = sim.signalAhead();
    expect(sig && sig->aspect == 0, std::format("departure signal at danger before the permission ({})", sig ? sig->aspect : -1));
    sim.time = route.stations[*sim.nextStation].departure.value_or(sim.time); // departure time
    radio::Conversation conv(*procs);
    conv.begin("departure");
    auto turn = [&](radio::Speaker who, const std::string& intent) {
        const std::string text = bank->compose(intent, radio::trainFields(sim, "101"), who);
        std::string got = intent;
        if (who == radio::Speaker::Driver) { // the player's words go through the recogniser
            const auto r = nlp->recognise(text, conv.expected(who));
            got = r.intent.value_or("");
        }
        phx::log::info("  [{}] {}  ({})", radio::speakerName(who), text, got);
        const radio::Option* o = conv.say(who, got);
        if (o) radio::applyAction(sim, o->action, std::nullopt);
        return o != nullptr;
    };
    auto ai = [&] {
        const radio::Option* o = radio::chooseAi(*conv.node(), [&](std::string_view w) { return radio::trainCondition(sim, w); });
        return o && turn(radio::Speaker::Dispatcher, o->intent);
    };
    expect(turn(radio::Speaker::Driver, "call_dispatch"), "driver calls");
    expect(ai(), "dispatcher answers");
    expect(turn(radio::Speaker::Driver, "request_departure"), "driver requests departure");
    expect(ai() && sim.dispatchState[sig->section].order == DispatchOrder::Proceed, "AI dispatcher grants: section order = proceed");
    for (int i = 0; i < 10; ++i) sim.step();
    expect(sim.sections[sig->section].currentAspect != sim.sections[sig->section].aspects.front(), "departure signal cleared");
    expect(turn(radio::Speaker::Driver, "readback_departure"), "driver reads back");
    expect(ai() && !conv.active(), "dispatcher confirms, procedure done");
    // a train ahead in the next section: the AI holds instead
    radio::Conversation c2(*procs);
    c2.begin("departure");
    sim.dispatch(sig->section, DispatchOrder::Stop);
    expect(radio::trainCondition(sim, "blocked"), "blocked when the section ahead has a stop order");
    sim.dispatch(sig->section, DispatchOrder::None);
    // the radio desk: train number, the station the train stands at, one permission per station
    {
        auto desk = radio::RadioDesk::load(route);
        expect(bool(desk), "radio desk loads");
        if (desk) {
            radio::RadioDesk& d = **desk;
            d.trainNumber = "101";
            auto last = [&] { return d.log.empty() ? std::string() : d.log.back().intent; };
            auto settle = [&] { for (int i = 0; i < 4; ++i) d.update(sim, 1.0); };
            phx::log::info("  route train number: {}", radio::routeTrainNumber(route));
            expect(radio::stoppedAt(sim).has_value(), "standing at the first stopping station");
            d.hear(sim, "관제실 여기 202열차 출발 허가 요청합니다");
            phx::log::info("  -> {}", d.log.back().text);
            expect(last() == "wrong_train" && !d.conversation().active(), "wrong train number: not acted on");
            d.hear(sim, "101열차 출발 준비 완료 출발 허가 요청합니다");
            settle();
            const bool granted = std::ranges::any_of(d.log, [](const radio::LogEntry& e) { return e.intent == "grant_departure"; });
            phx::log::info("  -> {}", d.log.back().text);
            expect(granted, "departure granted once");
            d.reply(sim, 0); // read back
            settle();
            d.hear(sim, "101열차 출발 허가 요청합니다");
            phx::log::info("  -> {}", d.log.back().text);
            expect(last() == "already_granted" && !d.conversation().active(), "a second request at the same station: already granted");
            const std::size_t lineCount = d.log.size();
            settle();
            expect(d.log.size() == lineCount, "no second permission");
            sim.train->front += 3000.0; // between stations
            sim.step();
            d.hear(sim, "101열차 출발 허가 요청합니다");
            phx::log::info("  -> {}", d.log.back().text);
            expect(last() == "not_at_station", "request between stations: refused");
        }
    }
    phx::log::info("radio: {} failures", fails);
    return fails ? 1 : 0;
}

// Synthesises a radio line: ots_check --tts "<text>" out.wav
int ttsCheck(Args a) {
    auto settings = voice::defaultTtsSettings();
    settings.cache.clear(); // measure the synthesis
    auto tts = voice::TTS::start(settings);
    if (!tts) return phx::log::error("{}", tts.error()), 1;
    for (int k = 0; k < 2; ++k) { // second run: warmed up
        auto p = (*tts)->synthesise(std::string(a[0]));
        if (!p) return phx::log::error("{}", p.error()), 1;
        const double secs = double(p->samples.size()) / p->sampleRate;
        float peak = 0;
        for (float x : p->samples) peak = std::max(peak, std::abs(x));
        phx::log::info("tts: {:.2f} s of speech at {} Hz in {:.2f} s (real-time factor {:.2f}), peak {:.2f}", secs, p->sampleRate, (*tts)->lastSeconds,
                       (*tts)->lastSeconds / secs, peak);
        if (k == 1) {
            const auto radio = voice::radioTransmission(*p, 22050);
            if (!voice::writeWav(pathOf(a[1]), radio, 22050)) return phx::log::error("cannot write {}", a[1]), 1;
            voice::PCM clean = *p;
            std::vector<std::int16_t> raw(clean.samples.size());
            for (std::size_t i = 0; i < raw.size(); ++i) raw[i] = std::int16_t(std::clamp(clean.samples[i], -1.0f, 1.0f) * 32767);
            voice::writeWav(pathOf(std::string(a[1]) + ".clean.wav"), raw, clean.sampleRate);
        }
    }
    return 0;
}

// Voice round trip: every driver phrasing is synthesised (TTS), recognised (whisper, prompted
// with the expected vocabulary) and understood (NLP) in its procedure context.
//   ots_check --voice [count per intent]   |   ots_check --stt <file.wav>
int voiceCheck(Args a) {
    auto tts = voice::TTS::start(voice::defaultTtsSettings());
    if (!tts) return phx::log::error("{}", tts.error()), 1;
    auto stt = voice::STT::start(voice::defaultSttSettings());
    if (!stt) return phx::log::error("{}", stt.error()), 1;
    auto nlp = voice::NLP::load(radio::contentDir() / "nlp/ko");
    auto procs = radio::loadProcedures(radio::contentDir() / "radio/procedures.ko.json");
    auto bank = radio::PhraseBank::load(radio::contentDir() / "radio/phrases.ko.json");
    if (!nlp || !procs || !bank) return phx::log::error("radio content missing"), 1;
    for (const char* st : {"대전", "서울", "동대구", "부산"}) nlp->addStation(st);
    const int per = a.empty() ? 2 : std::max(1, std::atoi(std::string(a[0]).c_str()));
    int total = 0, textOk = 0, intentOk = 0;
    double sttTime = 0, speech = 0;
    std::set<std::string> seen;
    for (const radio::Procedure& p : *procs)
        for (const auto& [nid, node] : p.nodes) {
            if (node.speaker != radio::Speaker::Driver) continue;
            std::vector<std::string> cands;
            for (const radio::Option& o : node.options) cands.push_back(o.intent);
            const std::string prompt = nlp->vocabularyFor(cands);
            for (const radio::Option& o : node.options)
                for (int k = 0; k < per; ++k) {
                    const std::string text = bank->compose(o.intent, {{"train", "101"}, {"station", "대전"}, {"speed", "30"}}, radio::Speaker::Driver);
                    if (!seen.insert(nid + text).second) continue;
                    auto pcm = (*tts)->synthesise(voice::speakable(text));
                    if (!pcm) continue;
                    const auto s16 = voice::resample(pcm->samples, pcm->sampleRate, 16000);
                    const voice::STTResult heard = (*stt)->recogniseNow(s16, prompt);
                    const voice::Recognition r = nlp->recognise(heard.text, cands);
                    ++total;
                    sttTime += heard.seconds, speech += double(s16.size()) / 16000.0;
                    const auto squash = [](std::string s) { std::erase_if(s, [](char c) { return std::strchr(" .,?!", c) != nullptr; }); return s; };
                    textOk += squash(heard.text) == squash(text);
                    intentOk += r.intent == o.intent;
                    (r.intent == o.intent ? phx::log::info("voice: ok   \"{}\" → \"{}\" ({:.2f} s)", text, heard.text, heard.seconds)
                                          : phx::log::error("voice: FAIL \"{}\" → \"{}\" → {} (want {})", text, heard.text, r.intent.value_or("-"), o.intent));
                }
        }
    phx::log::info("voice round trip: intents {}/{}, exact text {}/{}, recognition {:.2f} s per {:.2f} s of speech", intentOk, total, textOk, total,
                   sttTime / std::max(total, 1), speech / std::max(total, 1));
    return intentOk == total ? 0 : 1;
}

// Voice chat end to end: A's speech (synthesised) → Opus → QUIC datagrams → server relay → B's
// jitter buffer and radio filter → recogniser → NLP.
int netVoice(Args a) {
    using namespace net;
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(a[0]), lib);
    const auto def = loaded ? loadTrain(pathOf(a[1]), lib) : Unexpected("route");
    if (!loaded || !def) return phx::log::error("route / train"), 1;
    auto tts = voice::TTS::start(voice::defaultTtsSettings());
    auto stt = voice::STT::start(voice::defaultSttSettings());
    auto nlp = voice::NLP::load(radio::contentDir() / "nlp/ko");
    if (!tts || !stt || !nlp) return phx::log::error("voice components missing"), 1;
    auto id = ServerIdentity::ephemeral("ots.invalid");
    auto server = SessionServer::start(*id, {.port = 0, .bindAddress = "127.0.0.1"});
    const ServerPin pin{"127.0.0.1", (*server)->port(), "train.server", id->fingerprint(), id->echConfigList()};
    Simulation simA(loaded->route, *def), simB(loaded->route, *def);
    simA.start(), simB.start();
    Hello ha, hb;
    ha.name = "관제사", ha.role = Role::Dispatcher, hb.name = "기관사";
    auto A = std::move(*SessionClient::connect(pin, ha));
    auto B = std::move(*SessionClient::connect(pin, hb));
    VoiceMixer mixer;
    B->onVoice = [&](std::span<const u8> d) { mixer.receive(d); };
    std::vector<std::int16_t> heardPcm;
    auto pump = [&](int ms) {
        for (int i = 0; i < ms / 5; ++i) {
            (*server)->poll(0), A->poll(simA, 0), B->poll(simB, 0);
            std::vector<std::int16_t> chunk(80); // 5 ms at 16 kHz: the "loudspeaker"
            mixer.read(chunk);
            heardPcm.insert(heardPcm.end(), chunk.begin(), chunk.end());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    pump(500);
    if (!A->joined() || !B->joined()) return phx::log::error("not joined"), 1;
    int fails = 0;
    const std::vector<std::pair<std::string, std::string>> lines = {
        {"101열차, 즉시 정지하십시오.", "order_stop"}, {"101열차, 시속 30킬로 이하로 서행하십시오.", "order_slow"}, {"101열차, 출발 허가합니다.", "grant_departure"}};
    for (const auto& [text, intent] : lines) {
        heardPcm.clear();
        auto p = (*tts)->synthesise(voice::speakable(text));
        const auto s16 = voice::resample(p->samples, p->sampleRate, kVoiceRate);
        VoiceEncoder enc;
        for (std::size_t i = 0; i < s16.size(); i += 320) { // real time: 20 ms per frame
            for (const auto& d : enc.push({s16.data() + i, std::min<std::size_t>(320, s16.size() - i)}, A->playerId())) A->sendVoice(d);
            pump(20);
        }
        for (const auto& d : enc.finish(A->playerId())) A->sendVoice(d);
        pump(600);
        std::vector<float> f(heardPcm.size());
        for (std::size_t i = 0; i < f.size(); ++i) f[i] = heardPcm[i] / 32768.0f;
        const auto speech = voice::trimSilence(f, kVoiceRate);
        const auto r = (*stt)->recogniseNow(speech, nlp->vocabularyFor({"order_stop", "order_slow", "release", "grant_departure", "hold_departure"}));
        const auto rec = nlp->recognise(r.text, {"order_stop", "order_slow", "release", "grant_departure", "hold_departure"});
        const bool ok = rec.intent == intent && mixer.lastSpeaker() == A->playerId();
        fails += !ok;
        (ok ? phx::log::info("net voice: ok   \"{}\" → \"{}\" ({:.1f} s received)", text, r.text, f.size() / double(kVoiceRate))
            : phx::log::error("net voice: FAIL \"{}\" → \"{}\" → {}", text, r.text, rec.intent.value_or("-")));
        if (&text == &lines.front().first) voice::writeWav("net_voice_heard.wav", heardPcm, kVoiceRate);
    }
    phx::log::info("net voice: {} failures", fails);
    return fails ? 1 : 0;
}

int sttCheck(Args a) {
    auto stt = voice::STT::start(voice::defaultSttSettings());
    if (!stt) return phx::log::error("{}", stt.error()), 1;
    auto pcm = voice::readWav(pathOf(a[0]));
    if (!pcm) return phx::log::error("{}", pcm.error()), 1;
    const auto s16 = voice::trimSilence(voice::resample(pcm->samples, pcm->sampleRate, 16000), 16000);
    const voice::STTResult r = (*stt)->recogniseNow(s16, a.size() > 1 ? std::string(a[1]) : std::string());
    phx::log::info("stt: \"{}\" ({:.2f} s for {:.2f} s)", r.text, r.seconds, s16.size() / 16000.0);
    return 0;
}

int selftest(Args) {
    struct Ctx : FunctionContext {
        double variable(Var v, int i) const override { return v == Var::Speed ? 10.0 : (v == Var::PluginState ? i * 2.0 : 0.0); }
    } ctx;
    constexpr std::pair<std::string_view, double> kCases[] = {
        {"1+2*3", 7},        {"(1+2)*3", 9},   {"-2^0", 1},       {"if[speed > 5, 1, 2]", 1}, {"0 == 0 < 1.3", 1},
        {"pluginState[3] - 1", 5}, {"min[3, 1, 2]", 1}, {"mod[7, 3]", 1}, {"!0 & 1", 1}, {"speed * 3.6", 36}, {"-if[0==0 < 1.3, 2, 0]*0.5", -1},
    };
    int fails = 0;
    for (auto [src, want] : kCases) {
        std::string e;
        auto f = Function::compile(std::string(src), &e);
        const double got = f ? f->evaluate(ctx, 0.0) : NAN;
        if (!f || std::abs(got - want) > 1e-9) {
            ++fails;
            phx::log::error("selftest: {} = {} (want {}) {}", src, got, want, e);
        }
    }
    phx::log::info("function script selftest: {} failures", fails);
    return fails ? 1 : 0;
}

int dump(Args files) {
    ObjectLibrary lib;
    for (std::string_view file : files) {
        const ObjectId id = lib.intern(pathOf(file));
        if (!lib.load(id)) {
            phx::log::error("{}: {}", file, lib[id].error);
            continue;
        }
        const ObjectRecord& r = lib[id];
        phx::log::info("{}: {} tris, radius {:.1f}, bounds ({:.2f},{:.2f},{:.2f})-({:.2f},{:.2f},{:.2f}) {}", file, r.triangles, r.radius, r.bmin.x, r.bmin.y,
                       r.bmin.z, r.bmax.x, r.bmax.y, r.bmax.z, r.error);
        if (r.mesh)
            for (const SubMesh& p : r.mesh->parts)
                phx::log::info("  part: {} verts {} tris color {:08x} emissive {:06x} key {} blend {} wrap {} 2side {} tex '{}'", p.vertices.size(),
                               p.indices.size() / 3, p.material.color, p.material.emissive, p.material.colorKey, int(p.material.blend), int(p.material.wrap),
                               p.doubleSided, p.material.texture);
        if (r.anim)
            for (const AnimatedPart& p : r.anim->parts) {
                std::string states;
                for (ObjectId s : p.states) states += (s == kNoObject ? std::string("-") : lib[s].path.filename().string()) + " ";
                phx::log::info("  anim part pos ({:.2f},{:.2f},{:.2f}) states [{}] fn {}", p.position.x, p.position.y, p.position.z, states,
                               p.stateFn ? p.stateFn->source() : "");
            }
    }
    return 0;
}

// Loads every object of the route on all cores; logs totals and a mesh fingerprint.
void loadAllObjects(ObjectLibrary& lib) {
    ThreadPool pool(std::max(2u, std::thread::hardware_concurrency()));
    const auto t0 = std::chrono::steady_clock::now();
    std::atomic<u64> tris{0}, verts{0}, meshSum{0};
    auto load = [&](ObjectId id) {
            if (!lib.load(id)) return;
            tris += lib[id].triangles;
            if (const auto& mesh = lib[id].mesh) {
                Fingerprint fp;
                fp.add(lib[id].path.generic_string());
                for (const SubMesh& p : mesh->parts) {
                    verts += p.vertices.size();
                    fp.add(p.material.color), fp.add(p.material.emissive), fp.add(p.material.texture), fp.add(u32(p.material.blend)), fp.add(u32(p.doubleSided));
                    for (const MeshVertex& v : p.vertices) fp.add(v.pos), fp.add(v.normal), fp.add(glm::vec3(v.uv, 0.0f));
                    for (u32 i : p.indices) fp.add(i);
                }
                meshSum += fp.h; // order-independent across threads
            }
            lib.releaseMesh(id, false);
        };
    // in rounds: loading .animated files interns their state objects, which the next round loads
    for (std::size_t done = 0, n; (n = lib.size()) > done; done = n) {
        for (ObjectId id = ObjectId(done); id < n; ++id) pool.submit([&, id] { load(id); });
        pool.waitIdle();
    }
    phx::log::info("objects fingerprint {:016x}", meshSum.load());
    phx::log::info("objects: {} parsed, {} failed, {} triangles, {} vertices, {:.2f} s", lib.parseCount.load(), lib.failCount.load(), tris.load(), verts.load(),
                   seconds(t0));
}

int route(std::string_view file, bool objects) {
    ObjectLibrary lib;
    auto loaded = loadAnyRoute(pathOf(file), lib);
    if (!loaded) return phx::log::error("{}", loaded.error()), 1;
    const Route& route = loaded->route;
    const RouteLoadStats& st = loaded->stats;
    phx::log::info("route: {} files, {} expressions, {} blocks ({:.1f} km), {} placements, {} objects interned, {} unknown cmds, "
                   "{} missing objects, {:.2f} s",
                   st.files, st.expressions, route.blocks.size(), route.endPosition() / 1000.0, st.placements, lib.size(), st.unknownCommands,
                   st.missingObjects, st.parseSeconds);
    phx::log::info("stations {}, sections {}, limits {}, brightness {}, backgrounds {}, train folder '{}'", route.stations.size(), route.sections.size(),
                   route.limits.size(), route.brightness.size(), route.backgrounds.size(), route.trainFolder);
    for (const auto& [k, n] : st.unknown) phx::log::info("  unknown command {} x{}", k, n);
    for (std::size_t i = 0; i < route.stations.size(); ++i) {
        const Station& s = route.stations[i];
        phx::log::info("  sta {:2} {:<40} pos {:9.1f} arr {:7.0f} dep {:7.0f} stops {} {}", i, s.catalogName.empty() ? s.name : std::format("{} [{}]", s.name, s.catalogName), s.trackPos, s.arrival.value_or(-1.0),
                       s.departure.value_or(-1.0), s.stops.size(), s.stopsHere() ? "" : "(pass)");
    }
    { // regression fingerprint of the parsed geometry (quantised, order-sensitive)
        Fingerprint fp;
        for (const RouteBlock& b : route.blocks) fp.add(b.origin), fp.add(b.pitch), fp.add(b.curveRadius), fp.add(b.cant), fp.add(b.placementCount);
        for (const Placement& p : route.placements)
            fp.add(p.pos), fp.add(glm::vec4(p.rot.x, p.rot.y, p.rot.z, p.rot.w)), fp.add(p.trackOffset), fp.add(p.section ? i32(*p.section) : -1),
                fp.add(lib[p.object].path.generic_string());
        for (const Station& s : route.stations) fp.add(s.trackPos), fp.add(s.arrival), fp.add(s.departure), fp.add(s.stops.size());
        for (const Section& s : route.sections) fp.add(s.trackPos), fp.add(s.aspects.size());
        phx::log::info("route fingerprint {:016x}", fp.h);
    }
    const auto end = route.poseAt(route.endPosition() - 1.0);
    phx::log::info("end of track at ({:.0f}, {:.0f}, {:.0f})", end.position.x, end.position.y, end.position.z);
    // train + a short headless drive
    const auto folder = findTrainFolder(route.file, route.trainFolderHint, route.trainFolder);
    const auto loadedTrain = folder.empty() ? Expected<TrainDef>(Unexpected("folder not found")) : loadTrain(folder, lib);
    if (!loadedTrain) {
        phx::log::warn("train '{}' not loaded: {}", route.trainFolder, loadedTrain.error());
    } else {
        const TrainDef& train = *loadedTrain;
        phx::log::info("train {}: {} cars, {:.1f} m, {:.0f} t, {} power / {} brake notches, cab {}", train.name, train.cars.size(), train.length(),
                       train.totalMass() / 1000.0, train.spec.powerNotches, train.spec.brakeNotches, train.cab != kNoObject ? "3D" : "none");
        for (const auto& w : train.warnings) phx::log::warn("  {}", w);
        Simulation sim(route, train);
        sim.start();
        phx::log::info("start: front {:.1f} m, time {:02}:{:02}, next station {} ({})", sim.train->front, int(sim.time / 3600), int(sim.time / 60) % 60,
                       sim.nextStation ? int(*sim.nextStation) : -1, sim.nextStation ? route.stations[*sim.nextStation].shownName() : std::string("-"));
        sim.time = 34200; // departure
        for (int k = 0; k < 20; ++k) sim.train->command(Command::BrakeDecrease);
        sim.train->command(Command::ReverserForward);
        for (int k = 0; k < 20; ++k) sim.train->command(Command::PowerIncrease);
        for (int sec = 1; sec <= 600; ++sec) {
            sim.update(1.0);
            if (sec % 60 == 0) {
                const auto section = route.sectionAt(sim.train->front);
                phx::log::info("  t+{:3}s v={:5.1f} km/h a={:5.2f} km/h/s pos={:8.1f} limit={:.0f} signal-sec={}", sec, sim.train->speed * 3.6,
                               sim.train->acceleration * 3.6, sim.train->front, sim.speedLimit() * 3.6, section ? int(*section) : -1);
            }
        }
    }
    if (objects) loadAllObjects(lib);
    return 0;
}

struct Mode {
    std::size_t minArgs;
    std::string_view usage;
    std::function<int(Args)> run;
};

} // namespace

// --image-diff <a.png> <b.png> [min SSIM]: how alike two screenshots are (visual regression:
// tools/visual-regression.sh). Mean SSIM over 8×8 windows of luminance, and PSNR; fails (exit 1)
// below the SSIM given (default 0.97) or when the sizes differ.
int imageDiff(std::span<const std::string_view> a) {
    const auto x = loadRgbImage(std::filesystem::path(std::string(a[0]))), y = loadRgbImage(std::filesystem::path(std::string(a[1])));
    if (!x || !y) return log::error("image-diff: cannot read {} / {}", a[0], a[1]), 2;
    if (x->width != y->width || x->height != y->height) return log::error("image-diff: sizes differ ({}x{} / {}x{})", x->width, x->height, y->width, y->height), 1;
    const double minSsim = a.size() > 2 ? std::atof(std::string(a[2]).c_str()) : 0.97;
    const u32 w = x->width, h = x->height;
    auto lum = [](const RGBImage& im, u32 i, u32 j) {
        const u8* p = &im.pixels[(std::size_t(j) * im.width + i) * 3];
        return 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2];
    };
    double mse = 0.0;
    for (std::size_t k = 0; k < x->pixels.size(); ++k) mse += (double(x->pixels[k]) - y->pixels[k]) * (double(x->pixels[k]) - y->pixels[k]);
    mse /= double(x->pixels.size());
    const double psnr = mse > 0.0 ? 10.0 * std::log10(255.0 * 255.0 / mse) : 99.0;
    constexpr double c1 = (0.01 * 255) * (0.01 * 255), c2 = (0.03 * 255) * (0.03 * 255);
    double ssim = 0.0;
    u32 windows = 0;
    for (u32 j = 0; j + 8 <= h; j += 8)
        for (u32 i = 0; i + 8 <= w; i += 8) {
            double mx = 0, my = 0, vx = 0, vy = 0, cxy = 0;
            for (u32 q = 0; q < 8; ++q)
                for (u32 p = 0; p < 8; ++p) mx += lum(*x, i + p, j + q), my += lum(*y, i + p, j + q);
            mx /= 64.0, my /= 64.0;
            for (u32 q = 0; q < 8; ++q)
                for (u32 p = 0; p < 8; ++p) {
                    const double dx = lum(*x, i + p, j + q) - mx, dy = lum(*y, i + p, j + q) - my;
                    vx += dx * dx, vy += dy * dy, cxy += dx * dy;
                }
            vx /= 63.0, vy /= 63.0, cxy /= 63.0;
            ssim += ((2 * mx * my + c1) * (2 * cxy + c2)) / ((mx * mx + my * my + c1) * (vx + vy + c2));
            ++windows;
        }
    ssim /= std::max(1u, windows);
    const bool ok = ssim >= minSsim;
    log::info("image-diff: SSIM {:.4f} (min {:.3f}), PSNR {:.1f} dB: {}", ssim, minSsim, psnr, ok ? "same" : "DIFFERENT");
    return ok ? 0 : 1;
}

int main(int argc, char** argv) {
    const std::vector<std::string_view> args(argv + 1, argv + argc);
    const std::map<std::string_view, Mode> modes{
        {"--vvvf", {2, "--vvvf <preset.json> <out.wav> [top km/h]", vvvf}},
        {"--terrain", {2, "--terrain <route.csv> <terrain.json> [sample tiles]", terrainCheck}},
        {"--traffic", {3, "--traffic <route.csv> <train folder> <traffic.json> [minutes] [stay|drive|absent]", traffic}},
        {"--sounds", {1, "--sounds <train folder>", sounds}},
        {"--safety", {3, "--safety <route> <train folder> <obey|ack|ignore|redpass> [traffic.json|none] [minutes] [safety.json]", safetyRun}},
        {"--selftest", {0, "--selftest", selftest}},
        {"--image-diff", {2, "--image-diff <a.png> <b.png> [min SSIM]", imageDiff}},
        {"--net-selftest", {0, "--net-selftest", netSelftest}},
        {"--net-session", {2, "--net-session <route> <train folder>", netSession}},
        {"--net-load", {4, "--net-load <invite> <route> <train folder> <clients> [seconds] [server pid] [password|-] [first]", netLoad}},
        {"--nlp", {0, "--nlp [corpus.txt]", nlpCheck}},
        {"--radio", {2, "--radio <route> <train folder>", radioCheck}},
        {"--tts", {2, "--tts <text> <out.wav>", ttsCheck}},
        {"--voice", {0, "--voice [phrasings per intent]", voiceCheck}},
        {"--net-voice", {2, "--net-voice <route> <train folder>", netVoice}},
        {"--stt", {1, "--stt <file.wav> [prompt]", sttCheck}},
        {"--determinism", {2, "--determinism <route> <train folder>", determinism}},
        {"--roll-probe", {2, "--roll-probe <route> <train folder> [seconds]", rollProbe}},
        {"--ambience", {1, "--ambience <out.wav> [weather preset | wind m/s] [hour] [country|forest|field|town|water] [seconds] [month]", ambienceSound}},
        {"--sign-meshes", {0, "--sign-meshes: the trackside signs and the km post as meshes (made, finite, sized as the catalog)", signMeshes}},
        {"--rail-sound", {1, "--rail-sound <out.wav> [km/h] [distance m] [cars] [joint spacing m] [train folder]", railSound}},
        {"--geometry-selftest", {0, "--geometry-selftest", geometrySelftest}},
        {"--pack", {2, "--pack <package dir> <out.otspkg>", pack}},
        {"--georef", {2, "--georef <route> <terrain.json> [package dir...] [--lang ko_kr] [--tolerance 300] [--geojson out.json]", georefCheck}},
        {"--macro", {1, "--macro <package dir>... [--lang ko_kr] [--geojson out.json]", macroCheck}},
        {"--compile", {1, "--compile <world.json | package...> [--select res=pkg] [--cache dir] [--pack] [--geojson out] [--schematic out.svg [--ref line/ref]] [--lang ko_kr] [--path from to [--electric sys] [--dual] [--gauge mm] [--signalling sys] [--one-cab]]", ots::check::compileCheck}},
        {"--world-signals", {1, "--world-signals <world.json> [start] [reach m]: the switches no interlocking route sets, and those with no signal guarding them", ots::check::worldSignals}},
        {"--world-traffic", {3, "--world-traffic <world.json> <train folder> <traffic.json> [minutes] [start] [HH:MM]", ots::check::worldTraffic}},
        {"--world-route", {1, "--world-route <world.json> [out.route.json]", ots::check::worldRoute}},
        {"--world-selftest", {0, "--world-selftest [examples/world]", ots::check::worldSelftest}},
        {"--content-selftest", {0, "--content-selftest", contentSelftest}},
        {"--rail-selftest", {0, "--rail-selftest [route...]", railSelftest}},
        {"--graph", {2, "--graph <route> <train folder> [minutes] [out.txt]", graph}},
        {"--turnouts", {2, "--turnouts <native route> <train folder>", turnouts}},
        {"--blades", {2, "--blades <native route> <train folder>", blades}},
        {"--dump", {1, "--dump <object>...", dump}},
    };
    if (args.empty()) {
        std::cerr << "usage: ots_check <route.csv> [--objects]\n";
        return 1;
    }
    if (const auto it = modes.find(args[0]); it != modes.end()) {
        const Args rest = Args(args).subspan(1);
        if (rest.size() < it->second.minArgs) {
            std::cerr << "usage: ots_check " << it->second.usage << '\n';
            return 1;
        }
        ots::finishProcess(it->second.run(rest)); // the voice modes leave GPU driver threads behind
    }
    return route(args[0], args.size() > 1 && args[1] == "--objects");
}
