#pragma once
// Generated running sound of one car (docs/architecture.md "사운드" — 주행음 합성): what a train
// passing sounds like made from its physical sources, not played from a recording.
//
//   wheel/rail every axle is simulated in time (after the railway noise models of Thompson's
//              TWINS and Pieren et al.'s auralisation): the wheel's mass pressed onto the rail by
//              its share of the car's weight through the Hertzian contact (F = C·δ^1.5, nothing
//              when the wheel lifts off), the rail on its pads, the sleeper on the ballast — a
//              two-layer track, heavily damped. What the wheel rolls over drives it: the rail's
//              roughness (fixed along the track, so every wheel meets the same), the wheel's own
//              (turning with it), and at a joint (every `jointSpacing` m) the rail ends' dip, the
//              step up onto the next rail and the gap. The sound radiates from the rail's and
//              sleeper's velocity and from the wheel's (damped) modes, excited by the contact
//              force. Rolling noise and the joints' clack come out of the same model; the rhythm
//              of a bogie's two axles and the next car's follows from where the axles are.
//   aero       turbulence: broadband noise growing with speed³ (60·log v dB), the train's ends
//              more than the middle; it dominates at high speed.
//   gear       a motor car's gear mesh: a tone at (wheel revolutions × teeth) and its second
//              harmonic, louder under traction.
//   squeal     wheels in a tight curve (under ~450 m): a high tone sliding a little, in bursts.
//   brake      shoes on the treads: rubbing noise while braking, a squeal just before it stops.
//
// What the listener hears of it — direction, distance, Doppler, reverb — is the audio system's
// (the stream rides on the car's frame); the air's absorption of high frequencies with distance
// and the car body around a listener inside it are applied here.
#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace ots {

// The stream's gain on the audio system (a train passing close by is loud; the synthesis keeps
// headroom below its soft limit and the mixer takes it up).
inline constexpr double kRailStreamGain = 2.5;

// A car's running gear as the running sound sees it (a train folder's opentrainsim.json
// "railSound", docs/train-sound.md; the defaults: a passenger car of ~57 t on two 2-axle bogies).
struct RailVehicle {
    double axleLoad = 14.3;      // t per axle (static)
    double unsprungMass = 600.0; // kg per wheel (half a wheelset, with its share of axle and gear)
    double wheelDiameter = 0.86; // m
    double axleSpacing = 2.5;    // m between neighbouring axles of a bogie
    int axlesPerBogie = 2;       // 2 or 3
    int bogies = 2;              // per car: 1-3 (a locomotive's Co-Co: 2 of 3 axles)
    double bogieDistance = 0.0;  // m between the bogies' centres (0: the car's axles in train.dat)
    bool articulated = false;    // one bogie between two cars, shared (Jacobs bogies: a KTX's coaches)
    double wheelRing = 1.0;      // × the wheels' radiation (their metallic crack at a joint)
    double wheelDamping = 0.0;   // ζ of the wheels' modes (0: the default)
    double treadRoughness = 1.0; // × the treads' roughness (cast-iron tread brakes roughen them)
    double gearTeeth = 87.0;     // wheel gear (motor cars: the mesh tone = wheel revolutions × teeth)
    double aero = 1.0;           // × its aerodynamic noise
    double level = 1.0;          // × all of it
    friend bool operator==(const RailVehicle&, const RailVehicle&) = default;
};

// Where a car's axles are (track positions, its front first): its bogies — `bogies` of them
// `bogieDistance` apart round the middle of frontAxle…rearAxle (train.dat's), or articulated, one
// at its rear end shared with the next car (the first car's front end too) — each with
// `axlesPerBogie` axles `axleSpacing` apart. The rhythm of a passing train — a bogie's axles, a
// car's bogies, the bogies of two cars' ends together — follows from these. Returns how many (≤ 8).
int railAxles(const RailVehicle& v, double carCentre, double carLength, double frontAxle, double rearAxle, bool firstCar, std::array<double, 8>& out);

struct RailNoiseInput {
    double speed = 0.0;                // m/s along the train coordinate (signed)
    std::array<double, 8> axles{};     // track positions (train coordinate) of its axles
    int axleCount = 0;
    double curveRadius = 0.0;          // m (0: straight)
    double brake = 0.0;                // 0..1: brake cylinder pressure of its maximum
    double torque = 0.0;               // 0..1: traction effort (motor cars)
    bool motor = false;
    double aero = 1.0;                 // 1 in the middle of the train, more at its ends
    double distance = 10.0;            // to the listener (m)
    double interior = 0.0;             // 1: the listener is inside this car, 0: outside
    double jointSpacing = 25.0;        // m between rail joints (0: continuously welded, none)
    double level = 1.0;                // overall gain
    RailVehicle vehicle;               // its running gear
};

class RailNoiseSynth {
public:
    RailNoiseSynth(int sampleRate, std::uint32_t seed);
    // The car now (once per frame, under the audio system's lock).
    void set(const RailNoiseInput& in);
    // Stream callback (the audio thread): the next samples, mono 16 bit.
    void render(std::span<std::int16_t> out);

    [[nodiscard]] long joints() const { return joints_; } // strikes so far (tests)

private:
    struct Axle { // one wheel on its rail: positions down (m), velocities
        double xw = 0, vw = 0, xr = 0, vr = 0, xs = 0, vs = 0;
        double force = 0;      // contact force (N)
        double load = 0;       // its static load (N)
        double wheelArc = 0;   // distance rolled (the wheel's own roughness turns with it)
        bool settled = false;
    };
    struct Resonator { // a two-pole resonance excited by impulses: a decaying sine
        float a1 = 0, a2 = 0, b0 = 0, y1 = 0, y2 = 0;
        void tune(double hz, double decaySeconds, double fs);
        float step(float x) {
            const float y = b0 * x + a1 * y1 - a2 * y2;
            y2 = y1, y1 = y;
            return y;
        }
    };
    struct Svf { // state-variable filter (band and low pass)
        float low = 0, band = 0;
        void step(float x, float f, float q) {
            low += f * band;
            const float high = x - low - q * band;
            band += f * high;
        }
    };
    float noise();
    void settle(Axle& a, double x, double direction, int wheel) const;
    void configureWheels(const RailVehicle& v);
    double railProfile(double x, double direction) const; // the rail head's height at x (m, up)
    double wheelProfile(const Axle& a, int wheel) const;
    void stepAxle(Axle& a, double profile, double h);

    int fs_;
    std::uint32_t rng_, seed_;
    RailNoiseInput in_{}, target_{};
    std::array<double, 8> pos_{};      // the axles, integrated per sample
    std::array<long long, 8> joint_{}; // the joint each axle is past
    bool positioned_ = false;
    // smoothed controls (per sample)
    double speed_ = 0.0, brake_ = 0.0, torque_ = 0.0, distance_ = 10.0, interior_ = 0.0;
    // sources
    std::array<Axle, 8> axle_{};
    std::array<std::vector<float>, 8> tread_; // each wheel's tread profile around its circumference
    std::array<Resonator, 10> wheelModes_; // the wheels' modes (damped)
    std::array<float, 10> wheelWeight_{};  // their radiation
    std::array<double, 10> modeDetune_{};  // this car's wheels' own (fixed)
    std::array<float, 7> ringEnv_{}, ringDecay_{}, ringF_{}, ringWeight_{}; // the rail's ring: band envelopes
    std::array<Svf, 7> ringBand_{};
    float jointKick_ = 0.0f; // a joint struck this sample (its ring's start)
    RailVehicle wheels_;                   // the running gear the wheels are configured for
    double lastForce_ = 0.0;
    bool forceKnown_ = false;
    float railHp1_ = 0, railHp2_ = 0, railIn1_ = 0, railIn2_ = 0; // the rail's radiation (high-passed velocity)
    float sleeperLp_ = 0, sleeperHp_ = 0, sleeperIn_ = 0;
    Svf aeroBand_, aeroLow_, brakeBand_;
    double wheelPhase_ = 0.0, gearPhase_ = 0.0, squealPhase_ = 0.0, vibratoPhase_ = 0.0, brakePhase_ = 0.0;
    double squealHz_ = 3600.0;
    float squealGate_ = 0.0f, squealTarget_ = 0.0f;
    int squealTimer_ = 0;
    // the listener's side
    float air_ = 0.0f, body_ = 0.0f;
    long joints_ = 0;
};

} // namespace ots

