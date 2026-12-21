#include "audio/RailNoise.hpp"

#include <algorithm>
#include <cmath>

namespace ots {

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kRefSpeed = 27.7777778; // 100 km/h

// ---- the wheel/rail model (vertical, one wheel per axle; SI units, down positive)
constexpr double kHertz = 9.4e10;     // N/m^1.5: contact constant (wheel R 0.43 m, rail head R 0.3 m)
constexpr double kRailMass = 60.0;    // kg: the rail's mass moving with the contact (a sleeper bay and its neighbours)
constexpr double kPadStiff = 250e6, kPadDamp = 1.13e5;     // rail pad (its damping fitted: below, the contact resonance rang as a peak near 800 Hz)
constexpr double kSleeperMass = 125.0;                      // half a sleeper
constexpr double kBallastStiff = 80e6, kBallastDamp = 7.0e4; // ballast
constexpr double kTreadStep = 0.002;  // m: the wheel tread table's resolution
constexpr double kResync = 20.0, kDriftTau = 1.0; // m: farther than this from the game's axles, taken as they are; else s to drift there
constexpr int kSubsteps = 2;          // per sample (64 kHz): the contact resonance is ~1 kHz, stiffer in an impact
// a joint: the rail ends dip, the receiving rail sits a little higher, the gap
constexpr double kDipDepth = 0.08e-3, kDipLength = 0.5;    // m (fitted: recordings of jointed lines)
constexpr double kStep = 0.08e-3, kRamp = 0.15;            // m: rails up to this much above or below their neighbours, the ends worn into a ramp this long
constexpr double kWheelZeta = 0.02;                          // the wheels' modes (opentrainsim.json wheelDamping)
// the gap (8 mm) as the wheel feels it: averaged over the contact patch (~12 mm long), a shallow,
// wider dip — the bare gap's edges would jolt the wheel just as hard at walking pace
constexpr double kGap = 0.020, kGapDrop = 0.02e-3;
// roughness: octaves of wavelength, amplitude (rms-ish, m): ~6 dB per octave (rail and tread)
constexpr std::array<std::pair<double, double>, 5> kRough{{{0.32, 20e-6}, {0.16, 10e-6}, {0.08, 5e-6}, {0.04, 2.6e-6}, {0.02, 1.2e-6}}}; // (an older line's rail)
// radiation gains (pressure units at the stream's level)
constexpr double kRailRadiation = 4.0, kSleeperRadiation = 3.11, kWheelRadiation = 1.06e-6;
// The rail's ring: a struck rail is a long bar — bending waves run along it and radiate from tens of
// metres while they decay (a few dB per metre), each frequency at its own speed, so what follows a
// strike is a dense metallic tail, not a tone. Bands of noise whose envelopes the contact force's
// jolts charge, each decaying on its own.
// Fitted to how the joints of five recordings fall off after a strike (1-4 kHz: about −5 dB at
// 10 ms, −7 at 20, −9 at 40, −11 at 70) together with their spectrum.
constexpr double kRingGain = 1.5e-6, kRingTau = 0.070, kRingTilt = 1.0;
constexpr double kJointKick = 1.0e5; // the ring a joint strike starts (a typical axle at 100 km/h)
constexpr std::array<double, 7> kRingHz{600.0, 850.0, 1200.0, 1700.0, 2400.0, 3400.0, 4800.0};

// spectral shaping, fitted (1/3-octave bands) against recordings: two of a KTX passing Osong at
// 300 km/h (2.2 dB rms off their mean), one of a Mugunghwa through the Jeolla line at ~120 km/h
// (3.0 dB), and the joint impacts of five recordings of jointed Korean lines (4.8 dB, their
// prominence over the running noise 11 dB as theirs) — the track's and the wheels' at once.
constexpr double kAeroLowHz = 133.0, kAeroLow = 0.090, kAeroLowQ = 0.61;
constexpr double kAeroMidHz = 1800.0, kAeroMid = 0.0136, kAeroMidQ = 0.55;
// curve squeal and brake squeal, simulated (see SquealWheel). The leading wheel's modes: the axial
// ones of a ~0.86 m wheel as ratios of the one that squeals (Thompson's sequence of nodal diameters)
// and a dense set of higher (radial, one-nodal-circle) ones in 3-14 kHz. The squealing mode's
// damping is the wheel's own (ζ 3·10⁻⁴); the rest are less mobile at the contact and damped more.
constexpr std::array<double, 16> kSquealRatio{0.4, 1.0, 1.75, 2.55, 3.38, 4.22, 5.07, 5.93, 6.8, 7.68, 8.56, 9.45, 10.3, 11.2, 12.1, 13.0};
constexpr double kSquealModeLo = 700.0, kSquealModeHi = 1100.0; // Hz: the squealing mode (each car's wheels; the recording: 700, 1070)
constexpr double kSquealMass = 40.0;      // kg: its modal mass at the contact (the others 150-800)
constexpr double kSquealZeta = 3e-4;
constexpr double kRadiationHz = 4000.0;   // a wheel's axial modes radiate poorly below this (as f⁴: many nodal diameters, their sides cancel)
// the tread on the rail: lateral creep force against creepage, saturating (Kalker) then falling with
// the slip — the negative slope that feeds the squeal. Below the saturation creepage the contact
// damps the wheel (no squeal). The leading axle's angle of attack: its semi-wheelbase / R less what
// the wheels' conicity steers away (they roll round a curve wider than ~kFreeCurving freely); it
// passes the saturation near R 400 m.
constexpr double kFreeCurving = 600.0; // m
// the friction's own roughness: the asperities in the patch catch and let go — a broadband
// fluctuation of the friction (±5 %, up to ~6 kHz: what the patch's micro-slips pass) that
// roughens the limit cycle into a screech (one clean line sounds like a dentist's drill); the
// flange rubbing the gauge face: a small random force on the modes
constexpr double kAsperity = 0.05, kAsperityHz = 6000.0, kFlangeRub = 0.0015;
// the rail: the same contact force shakes it sideways too. Its lateral mobility is smooth (no
// sharp modes: waves run away along it) and its radiation rises with frequency, so what it gives is
// broadband — the continuous screech under the wheel's lines (the recording: every band from
// 315 Hz to 16 kHz, rising ~3 dB per octave, the lines only ~9 dB over it)
constexpr double kSlideRoughness = 0.6, kSlideRoughnessHz = 9000.0;
constexpr double kRailLateral = 1e-4, kRailLateralHp = 2000.0;
constexpr double kMuStatic = 0.45, kMuKinetic = 0.30, kCreepSat = 5e-4, kCreepFall = 0.006;
// the brake shoe (cast iron) on the tread: its friction rises steeply as the sliding slows (below
// ~3 m/s it outgrows the wheel's damping: it squeals just before the stop)
constexpr double kShoeMu = 0.25, kShoeMuLow = 0.30, kShoeFall = 0.8, kShoeForce = 20e3; // m/s; N at full cylinder pressure
constexpr double kShoeModeLo = 2200.0, kShoeModeHi = 3600.0; // Hz: the radial mode it makes squeal
constexpr double kRadialRadiation = 0.02; // radial modes radiate from the tread only
// what reaches the listener: the wheel's surface acceleration (×this), and the ground's reflection
// (ballast: half), its path through the turbulent air wandering a little
constexpr double kSquealGain = 0.09, kGroundReflection = 0.5, kWheelHeight = 0.45, kEarHeight = 1.6, kSoundSpeed = 343.0;
constexpr double kRailHp = 125.0, kOutLp = 10000.0, kRollGain = 0.73, kSleeperLpHz = 1400.0;

// a number in [0, 1) for an integer (each joint, each wheel its own)
inline double hashUnit(std::int64_t k, std::uint32_t seed) {
    std::uint32_t h = std::uint32_t(k) * 0x9E3779B1u ^ std::uint32_t(k >> 32) * 0x85EBCA77u ^ seed;
    h ^= h >> 15, h *= 0x2C1B3C6Du, h ^= h >> 12, h *= 0x297A2D39u, h ^= h >> 15;
    return double(h) / 4294967296.0;
}

// smooth value noise in [-1, 1] along a line (deterministic: the same x, the same value)
inline double valueNoise(double x, std::uint32_t seed) {
    const double fl = std::floor(x);
    const auto i = std::int64_t(fl);
    auto hash = [seed](std::int64_t k) {
        std::uint32_t h = std::uint32_t(k) * 0x9E3779B1u ^ std::uint32_t(k >> 32) * 0x85EBCA77u ^ seed;
        h ^= h >> 15, h *= 0x2C1B3C6Du, h ^= h >> 12, h *= 0x297A2D39u, h ^= h >> 15;
        return double(h) * (2.0 / 4294967295.0) - 1.0;
    };
    const double t = x - fl, u = t * t * (3.0 - 2.0 * t);
    return hash(i) + (hash(i + 1) - hash(i)) * u;
}
} // namespace

void RailNoiseSynth::Resonator::tune(double hz, double decaySeconds, double fs) {
    const double w = 2.0 * kPi * hz / fs;
    const double r = std::exp(-1.0 / (decaySeconds * fs));
    a1 = float(2.0 * r * std::cos(w)), a2 = float(r * r);
    b0 = float(std::sin(w));
}

RailNoiseSynth::RailNoiseSynth(int sampleRate, std::uint32_t seed) : fs_(sampleRate), rng_(seed | 1u), seed_(seed) {
    { // this car's leading wheel: axial modes (the tread's lateral force), radial ones (the shoe's)
        const double f = kSquealModeLo + (kSquealModeHi - kSquealModeLo) * (0.5 + 0.5 * double(noise()));
        const double fr = kShoeModeLo + (kShoeModeHi - kShoeModeLo) * (0.5 + 0.5 * double(noise()));
        const double dt = 1.0 / fs_;
        for (int m = 0; m < kSquealModes; ++m) {
            const bool axial = m < kAxialModes;
            const bool own = m == 1 || m == kAxialModes; // the one each contact makes squeal
            const double u = std::abs(double(noise()));
            double hz;
            if (m < int(kSquealRatio.size())) hz = f * kSquealRatio[std::size_t(m)] * (1.0 + 0.02 * double(noise()));
            else if (m == kAxialModes) hz = fr;
            else hz = 3000.0 + 11000.0 * (0.5 + 0.5 * double(noise()));
            const double mass = own ? kSquealMass : m < int(kSquealRatio.size()) ? 300.0 + 500.0 * u : 400.0 + 500.0 * u;
            const double zeta = own ? kSquealZeta : 1.5e-3 + 1.5e-3 * std::abs(double(noise()));
            // (the step, semi-implicit Euler, rings a mode at 2/dt·asin(ω·dt/2): ω set so that it
            // rings at hz — unwarped, a 14 kHz mode would ring at 18.5 kHz)
            const double w = 2.0 / dt * std::sin(kPi * hz * dt);
            const double q = std::pow(hz / kRadiationHz, 4.0);
            squeal_.w2[std::size_t(m)] = w * w, squeal_.damp[std::size_t(m)] = 2.0 * zeta * w;
            squeal_.invMass[std::size_t(m)] = 1.0 / mass;
            squeal_.rad[std::size_t(m)] = (axial ? 1.0 : kRadialRadiation) * q / (1.0 + q);
            (axial ? squeal_.ymAxial : squeal_.ymRadial) += dt / mass;
        }
    }
    for (double& d : modeDetune_) d = 1.0 + 0.05 * double(noise()); // (each car's wheels a little different)
    for (std::size_t b = 0; b < ringEnv_.size(); ++b) {
        const double tau = kRingTau * std::pow(600.0 / kRingHz[b], 0.25); // (a high band dies a little sooner)
        ringDecay_[b] = float(std::exp(-1.0 / (tau * fs_)));
        ringF_[b] = float(2.0 * std::sin(kPi * kRingHz[b] / fs_));
        ringWeight_[b] = float(std::pow(600.0 / kRingHz[b], kRingTilt)); // (the tail mostly 0.6-2 kHz, as recorded)
    }
    configureWheels(RailVehicle{});
}

// The wheels' modes and treads for a running gear (again when it changes: a set() with another
// diameter or damping).
void RailNoiseSynth::configureWheels(const RailVehicle& v) {
    wheels_ = v;
    // many modes, spread over 0.9-6.6 kHz for a 0.86 m wheel (a wheel has dozens: axial, radial,
    // their circumferential orders; a smaller wheel's are higher), each briefly: a dense, short
    // ring is a metallic crack, a few long ones a bell
    constexpr std::array<double, 10> hz{960.0, 1300.0, 1750.0, 2200.0, 2750.0, 3300.0, 3950.0, 4700.0, 5600.0, 6600.0};
    const double scale = 0.86 / v.wheelDiameter, zeta = v.wheelDamping > 0.0 ? v.wheelDamping : kWheelZeta;
    for (std::size_t i = 0; i < wheelModes_.size(); ++i) {
        const double f = std::min(0.45 * fs_, hz[i] * scale * modeDetune_[i]);
        wheelModes_[i].tune(f, 1.0 / (2.0 * kPi * f * zeta), fs_);
        wheelWeight_[i] = float(f / 2000.0); // (a wheel radiates better the higher the mode)
    }
    // each wheel's tread: its circumference in 2 mm steps (blended across the seam so the tread
    // has none), the same octaves as the rail's
    const double circ = kPi * v.wheelDiameter;
    const std::size_t n = std::size_t(circ / kTreadStep) + 1;
    for (std::size_t w = 0; w < tread_.size(); ++w) {
        tread_[w].resize(n);
        for (std::size_t k = 0; k < n; ++k) {
            const double u = double(k) * kTreadStep;
            double h = 0.0;
            for (const auto& [lambda, amp] : kRough)
                h += 0.7 * amp * (valueNoise(u / lambda, 0x51ED270Bu + std::uint32_t(w) + seed_) * (1.0 - u / circ) + valueNoise((u - circ) / lambda, 0x51ED270Bu + std::uint32_t(w) + seed_) * (u / circ));
            tread_[w][k] = float(h);
        }
    }
}

float RailNoiseSynth::noise() { // xorshift32, uniform in [-1, 1)
    rng_ ^= rng_ << 13, rng_ ^= rng_ >> 17, rng_ ^= rng_ << 5;
    return float(int32_t(rng_)) * (1.0f / 2147483648.0f);
}

void RailNoiseSynth::set(const RailNoiseInput& in) {
    target_ = in;
    if (in.vehicle.wheelDiameter != wheels_.wheelDiameter || in.vehicle.wheelDamping != wheels_.wheelDamping) configureWheels(in.vehicle);
    const int n = std::clamp(in.axleCount, 0, int(pos_.size()));
    for (int i = 0; i < n; ++i) {
        const double s = in.jointSpacing > 0.0 ? in.jointSpacing : 1e9;
        // far from where the integration has it (a jump, the first frame): taken as it is;
        // near: the integration's own position stays and drifts towards it, sample by sample
        // (the synthesis runs ~50 ms ahead of the game: stepping it back to the game's position
        // every frame jumped the wheels over the rail's profile, a crackle like sand ground in a
        // mortar)
        aim_[std::size_t(i)] = in.axles[std::size_t(i)];
        if (!positioned_ || i >= in_.axleCount || std::abs(in.axles[std::size_t(i)] - pos_[std::size_t(i)]) > kResync) {
            pos_[std::size_t(i)] = in.axles[std::size_t(i)];
            joint_[std::size_t(i)] = (long long)std::floor(pos_[std::size_t(i)] / s);
        }
    }
    positioned_ = n > 0;
    in_ = in;
}

// static equilibrium under the wheel load, on the profile where it stands (no start transient)
void RailNoiseSynth::settle(Axle& a, double x, double direction, int wheel) const {
    a.load = 0.5 * in_.vehicle.axleLoad * 9806.65 * (0.9 + 0.2 * hashUnit(wheel, seed_)); // (half an axle's, each wheel a little differently loaded)
    a.xs = a.load / kBallastStiff;
    a.xr = a.xs + a.load / kPadStiff;
    a.xw = a.xr - railProfile(x, direction) - wheelProfile(a, wheel) + std::pow(a.load / kHertz, 2.0 / 3.0);
    a.vw = a.vr = a.vs = 0.0;
    a.force = a.load;
    a.settled = true;
}

// The rail head's height (up, m) under a wheel at track position x, travelling `direction`:
// its roughness, and at a joint the ends' dip, the step onto the next rail and the gap.
double RailNoiseSynth::railProfile(double x, double direction) const {
    double h = 0.0;
    for (const auto& [lambda, amp] : kRough) h += amp * valueNoise(x / lambda, 0xA511E9B3u); // (the same rail for every car)
    if (in_.jointSpacing > 0.0) {
        const double d = x - in_.jointSpacing * std::floor(x / in_.jointSpacing + 0.5); // from the nearest joint
        const double ad = std::abs(d);
        // every joint its own: how far its ends have sunk, over what length, how wide its gap is
        const auto joint = (std::int64_t)std::floor(x / in_.jointSpacing + 0.5);
        const double depth = kDipDepth * (0.4 + 1.2 * hashUnit(joint, 0xD1B54A32u));
        const double length = kDipLength * (0.7 + 0.6 * hashUnit(joint, 0x94D049BBu));
        const double gapDrop = kGapDrop * (0.3 + 1.4 * hashUnit(joint, 0x632BE59Bu));
        if (ad < length) h -= depth * (1.0 - ad / length) * (1.0 - ad / length);
        // each rail lies a little higher or lower than its neighbours (fixed per rail): the step
        // between two is at their joint, worn into a short ramp over the ends
        auto railHeight = [](long long k) { return kStep * valueNoise(double(k) + 0.5, 0x7A11C0DEu); }; // (±kStep)
        const long long k = (long long)std::floor(x / in_.jointSpacing + 0.5); // the joint nearest: between rail k−1 and rail k
        const double t = std::clamp(d / kRamp + 0.5, 0.0, 1.0), blend = t * t * (3.0 - 2.0 * t);
        h += railHeight(k - 1) + (railHeight(k) - railHeight(k - 1)) * blend;
        (void)direction;
        if (ad < 0.5 * kGap) { // the wheel's curvature spans the gap: its centre drops smoothly
            const double c = std::cos(kPi * ad / kGap);
            h -= gapDrop * c * c;
        }
    }
    return h;
}

// The wheel's tread roughness (turning with it: its circumference repeats), from its table.
double RailNoiseSynth::wheelProfile(const Axle& a, int wheel) const {
    const std::vector<float>& t = tread_[std::size_t(wheel)];
    const double u = std::fmod(a.wheelArc, kTreadStep * double(t.size() - 1)) / kTreadStep;
    const std::size_t i = std::size_t(u);
    const double f = u - double(i);
    return in_.vehicle.treadRoughness * (t[i] + (t[std::min(i + 1, t.size() - 1)] - t[i]) * f);
}

// One substep of the wheel, the rail and the sleeper under it (semi-implicit Euler).
void RailNoiseSynth::stepAxle(Axle& a, double profile, double h) {
    // compression: the wheel's bottom below the rail head (both "down" positive); the rail head
    // is up by the profile (the rail's and the wheel's together, read once per sample)
    const double delta = a.xw - (a.xr - profile);
    const double f = delta > 0.0 ? kHertz * delta * std::sqrt(delta) : 0.0; // (lifted off: no force)
    const double pad = kPadStiff * (a.xr - a.xs) + kPadDamp * (a.vr - a.vs);
    const double ballast = kBallastStiff * a.xs + kBallastDamp * a.vs;
    a.vw += h * (a.load - f) / in_.vehicle.unsprungMass;
    a.vr += h * (f - pad) / kRailMass;
    a.vs += h * (pad - ballast) / kSleeperMass;
    a.xw += h * a.vw, a.xr += h * a.vr, a.xs += h * a.vs;
    a.force = f;
}

void RailNoiseSynth::render(std::span<std::int16_t> out) {
    const double dt = 1.0 / fs_;
    const int axles = positioned_ ? std::clamp(in_.axleCount, 0, int(pos_.size())) : 0;
    // per-sample smoothing towards this frame's values (no zipper noise)
    const double k = 1.0 - std::exp(-dt / 0.05);
    for (std::int16_t& sample : out) {
        speed_ += (target_.speed - speed_) * k, brake_ += (target_.brake - brake_) * k, torque_ += (target_.torque - torque_) * k;
        distance_ += (target_.distance - distance_) * k, interior_ += (target_.interior - interior_) * k;
        const double v = std::abs(speed_);
        const double rel = v / kRefSpeed;

        // the wheels on the rails: each axle's wheel, rail and sleeper in time, driven by what it
        // rolls over (the profile is read where the axle is now)
        const double dir = speed_ >= 0.0 ? 1.0 : -1.0;
        double railVel = 0.0, sleeperVel = 0.0, forceSum = 0.0;
        const double h = dt / kSubsteps;
        for (int i = 0; i < axles; ++i) {
            Axle& ax = axle_[std::size_t(i)];
            double& p = pos_[std::size_t(i)];
            if (!ax.settled) settle(ax, p, dir, i);
            // what it rolls over, at the middle of this sample (it moves 2.6 mm a sample at 300 km/h:
            // far below the shortest roughness wavelength, 2 cm)
            const double profile = railProfile(p + 0.5 * speed_ * dt, dir) + wheelProfile(ax, i);
            for (int k = 0; k < kSubsteps; ++k) stepAxle(ax, profile, h);
            // on at its speed, drifting towards where the game has it (at most 2 % of its speed or 5 cm/s: a pitch nobody hears)
            aim_[std::size_t(i)] += target_.speed * dt;
            const double drift = std::clamp((aim_[std::size_t(i)] - p) / kDriftTau, -(0.02 * v + 0.05), 0.02 * v + 0.05);
            p += (speed_ + drift) * dt;
            ax.wheelArc += v * dt;
            railVel += ax.vr, sleeperVel += ax.vs, forceSum += ax.force;
            if (in_.jointSpacing > 0.0) { // (counted: tests)
                const long long j = (long long)std::floor(p / in_.jointSpacing);
                if (j != joint_[std::size_t(i)]) {
                    // the strike rings the rail out (at the joint, exactly when the axle crosses
                    // it): how hard grows with speed, the joint's state (how far its ends sank) and
                    // the axle (its load, its unsprung mass)
                    const long long crossed = std::max(j, joint_[std::size_t(i)]);
                    const double severity = 0.4 + 1.2 * hashUnit(crossed, 0xD1B54A32u); // (as railProfile's dip of that joint)
                    const RailVehicle& rv = in_.vehicle;
                    jointKick_ += float(kJointKick * std::pow(v / kRefSpeed, 1.1) * severity * (rv.axleLoad / 14.3) * std::sqrt(rv.unsprungMass / 600.0));
                    joint_[std::size_t(i)] = j, ++joints_;
                }
            }
        }
        // radiation: the rail's velocity (its efficiency rises to ~400 Hz: high-passed twice),
        // the sleepers' (the low thump), the wheels' modes excited by the force's change
        const float rv = float(railVel);
        const float hpa = float(std::exp(-2.0 * kPi * kRailHp * dt));
        railHp1_ = hpa * (railHp1_ + rv - railIn1_), railIn1_ = rv;
        railHp2_ = hpa * (railHp2_ + railHp1_ - railIn2_), railIn2_ = railHp1_;
        const float sv = float(sleeperVel);
        sleeperHp_ = float(std::exp(-2.0 * kPi * 50.0 * dt)) * (sleeperHp_ + sv - sleeperIn_), sleeperIn_ = sv;
        sleeperLp_ += (sleeperHp_ - sleeperLp_) * float(1.0 - std::exp(-2.0 * kPi * kSleeperLpHz * dt));
        if (!forceKnown_) lastForce_ = forceSum, forceKnown_ = true; // (the static load is no change)
        const float df = float(forceSum - lastForce_);
        lastForce_ = forceSum;
        float wheel = 0.0f;
        for (std::size_t m = 0; m < wheelModes_.size(); ++m) wheel += wheelWeight_[m] * wheelModes_[m].step(df);
        // the rail's ring: each band's envelope charged by the jolt, decaying (higher bands a
        // little faster), filled with its own noise
        // (rolling's small jolts, always there, are its running level; only a strike above it
        // rings the rail out loud — what rolling makes of it is in the rail's radiation above)
        float ring = 0.0f;
        const float jolt = jointKick_; // (only the joints' strikes: periodic, where the joints are)
        jointKick_ = 0.0f;
        for (std::size_t b = 0; b < ringEnv_.size(); ++b) {
            ringEnv_[b] = ringEnv_[b] * ringDecay_[b] + jolt;
            ringBand_[b].step(noise(), ringF_[b], 0.5f);
            ring += ringWeight_[b] * ringEnv_[b] * ringBand_[b].band;
        }
        const float rails = float(kRailRadiation) * railHp2_ + float(kSleeperRadiation) * sleeperLp_ + float(kWheelRadiation * in_.vehicle.wheelRing) * wheel + float(kRingGain * in_.vehicle.wheelRing) * ring;
        const float n = noise();

        // aerodynamic: broad noise, speed³ in amplitude
        // aerodynamic: broad noise, speed³ in amplitude — a low part (the pantograph, the bogies'
        // cavities, the flow round the body: strongest near 250-300 Hz, as recorded beside a KTX at
        // 300 km/h) and a wide middle part
        aeroBand_.step(n, float(2.0 * std::sin(kPi * kAeroMidHz / fs_)), float(1.0 / kAeroMidQ) * 0.5f);
        aeroLow_.step(noise(), float(2.0 * std::sin(kPi * kAeroLowHz / fs_)), float(1.0 / kAeroLowQ) * 0.5f);
        const float aero = float(std::pow(rel, 3.0) * in_.aero * in_.vehicle.aero) * (float(kAeroMid) * aeroBand_.band + float(kAeroLow) * aeroLow_.band);

        // gear mesh of a motor car
        float gear = 0.0f;
        if (in_.motor && v > 0.5) {
            const double hz = v / (kPi * in_.vehicle.wheelDiameter) * in_.vehicle.gearTeeth;
            gearPhase_ += hz * dt;
            gearPhase_ -= std::floor(gearPhase_);
            const double g = (0.010 + 0.035 * torque_) * std::min(1.0, v / 12.0);
            gear = float(g * (std::sin(2.0 * kPi * gearPhase_) + 0.35 * std::sin(4.0 * kPi * gearPhase_)));
        }

        const double radius = std::abs(in_.curveRadius);

        // brakes: the shoes rubbing the treads
        float brake = 0.0f;
        if (brake_ > 0.05 && v > 0.2) {
            brakeBand_.step(n, float(2.0 * std::sin(kPi * 2600.0 / fs_)), 0.8f);
            brake = float(0.03 * brake_ * std::min(1.0, v / 4.0)) * brakeBand_.band;
        }

        // squeal: the leading wheel's modes and its friction, in time (see SquealWheel)
        const float squeal = float(stepSqueal(radius, v, axles, dt));

        double s = (float(kRollGain) * rails + aero + gear + brake) * in_.level * in_.vehicle.level;
        // the air takes the high frequencies with distance; the car body around a listener inside
        const double airHz = std::min(kOutLp, 16000.0 / (1.0 + distance_ / 60.0));
        air_ += (float(s) - air_) * float(1.0 - std::exp(-2.0 * kPi * airHz * dt));
        // (the curve's screech reaches higher than the rolling noise's 10 kHz top: up to 16 kHz close by)
        const double curveHz = std::min(0.45 * fs_, 16000.0 / (1.0 + distance_ / 60.0));
        airCurve_ += (float(squeal * in_.level * in_.vehicle.level) - airCurve_) * float(1.0 - std::exp(-2.0 * kPi * curveHz * dt));
        s = air_ + airCurve_;
        if (interior_ > 0.001) {
            body_ += (float(s) - body_) * float(1.0 - std::exp(-2.0 * kPi * 650.0 * dt));
            s = s * (1.0 - interior_) + body_ * 0.45 * interior_;
        }
        s = std::tanh(s * 1.4) / 1.4; // (a soft limit, no wrap-around)
        sample = std::int16_t(std::lround(std::clamp(s, -1.0, 1.0) * 32000.0));
    }
}

// One sample of the leading wheel: its modes, driven by the friction of the tread on the rail
// (lateral creep: the angle of attack in a curve) and of the brake shoe on the tread. The contact
// force is solved implicitly (the friction law and the modes' response to it at once), so it can
// stick and slip without the step blowing up. Returns the pressure it radiates (after the ground's
// reflection).
double RailNoiseSynth::stepSqueal(double radius, double v, int axles, double dt) {
    SquealWheel& w = squeal_;
    travel_ += v * dt;
    const bool curve = radius > 1.0 && radius < 600.0 && v > 0.5;
    const bool shoe = brake_ > 0.05 && v > 0.05;
    if (!curve && !shoe && w.energy < 1e-12) return 0.0;
    // the leading axle (the train's direction) and its contact force: the vertical model's — the
    // load the rail's roughness and sleepers modulate
    const int lead = speed_ >= 0.0 || axles == 0 ? 0 : axles - 1;
    const double load = axles > 0 ? std::max(0.0, axle_[std::size_t(lead)].force) : 0.5 * in_.vehicle.axleLoad * 9806.65;
    // the rail's surface along the track: patches where it is dry (leaves, moisture and lubrication
    // elsewhere: the falling friction weakens), the wheelset's lateral wandering (its angle of
    // attack), the third body's short-scale variation
    const double dry = std::clamp(0.55 + 0.9 * valueNoise(travel_ / 9.0, seed_ ^ 0x5A17u), 0.0, 1.0);
    const double psi = curve ? 0.5 * in_.vehicle.axleSpacing * std::max(0.0, 1.0 / radius - 1.0 / kFreeCurving) * (1.0 + 0.25 * valueNoise(travel_ / 14.0, seed_ ^ 0x77Du)) : 0.0;
    const float kc = float(std::min(1.0, v * dt / 0.2));
    contact_ += (1.7f * noise() - contact_) * kc, contact2_ += (contact_ - contact2_) * kc;
    asperity_ += (1.7f * noise() - asperity_) * float(1.0 - std::exp(-2.0 * kPi * kAsperityHz * dt));
    const double mu = (1.0 + 0.1 * double(contact2_)) * (1.0 + kAsperity * double(asperity_));
    const double V = std::max(v, 0.5);
    const double fall = (kMuStatic - kMuKinetic) * dry;
    const double shoeN = shoe ? kShoeForce * brake_ : 0.0;
    // the modes without the contacts this sample, and each contact point's velocity
    double velAxial = 0.0, velRadial = 0.0;
    for (int m = 0; m < kSquealModes; ++m) {
        const std::size_t i = std::size_t(m);
        w.v[i] -= dt * (w.damp[i] * w.v[i] + w.w2[i] * w.x[i]);
        (m < kAxialModes ? velAxial : velRadial) += w.v[i];
    }
    // each contact's force F: the friction at the slip that F leaves (Newton, kept inside a bracket:
    // the residual F - friction(F) rises with F)
    auto solve = [](auto&& residual, double start, double bound) {
        double lo = -bound, hi = bound, F = std::clamp(start, lo, hi);
        for (int it = 0; it < 12; ++it) {
            const double r = residual(F);
            if (std::abs(r) < 0.5) break;
            (r > 0.0 ? hi : lo) = F;
            const double d = residual(F + 1.0) - r;
            double next = d > 1e-9 ? F - r / d : 0.5 * (lo + hi);
            if (!(next > lo && next < hi)) next = 0.5 * (lo + hi);
            F = next;
        }
        return F;
    };
    double F = 0.0, Fs = 0.0;
    if (curve) { // the tread: lateral creep at the angle of attack
        F = solve([&](double f) {
            const double g = (V * psi - (velAxial + w.ymAxial * f)) / V;
            return f - load * mu * std::tanh(g / kCreepSat) * (kMuKinetic + fall * std::exp(-std::abs(g) / kCreepFall));
        }, w.force, 2.0 * load * kMuStatic + 1.0);
    }
    if (shoeN > 0.0) { // the shoe: sliding at the train's speed
        Fs = solve([&](double f) {
            const double slip = v - (velRadial + w.ymRadial * f);
            return f - shoeN * std::tanh(slip / 1e-3) * (kShoeMu + kShoeMuLow * std::exp(-std::abs(slip) / kShoeFall));
        }, w.shoeForce, 2.0 * shoeN * (kShoeMu + kShoeMuLow) + 1.0);
    }
    w.force = F, w.shoeForce = Fs;
    // the flange rubbing the gauge face (the modes ring in its noise)
    const double rub = curve ? kFlangeRub * load * std::clamp((600.0 - radius) / 450.0, 0.0, 1.0) * double(noise()) : 0.0;
    double p = 0.0, energy = 0.0;
    for (int m = 0; m < kSquealModes; ++m) {
        const std::size_t i = std::size_t(m);
        w.v[i] += dt * (m < kAxialModes ? F + rub : Fs) * w.invMass[i];
        w.x[i] += dt * w.v[i];
        p += w.rad[i] * w.v[i];
        energy += w.v[i] * w.v[i];
    }
    w.energy = energy;
    // the sound: the surface's acceleration; then the ground's reflection, its path a little longer
    // (wheel and ear heights over the listener's distance) and wandering with the air's turbulence
    // the rail's lateral response to the contact's broadband force (the stick-slip's harmonics go
    // into the wheel: through the rail they stood as fixed whining lines at 1.6-3 kHz): its velocity (the force over a
    // smooth mobility), radiating with an efficiency that rises ~6 dB per octave to kRailLateralHp
    // what drives it: the sliding's roughness noise — the surfaces'
    // asperities striking as they slide across each other (lateral slip at Vψ): broadband, in
    // proportion to the friction and how fast it slides (Akay's roughness noise)
    const double slide = curve ? std::min(1.0, V * psi / 0.05) : 0.0;
    roughness_ += (double(noise()) - roughness_) * (1.0 - std::exp(-2.0 * kPi * kSlideRoughnessHz * dt)); // (an asperity's strike lasts ~15 µs)
    const double fluct = rub + kSlideRoughness * load * kMuKinetic * slide * roughness_;
    const double ra = std::exp(-2.0 * kPi * kRailLateralHp * dt);
    railLatHp_ = ra * (railLatHp_ + fluct - railLatIn_), railLatIn_ = fluct;
    const double direct = ((p - w.lastP) / dt * 1e-3 + kRailLateral * railLatHp_) * kSquealGain;
    w.lastP = p;
    echo_[std::size_t(echoAt_)] = float(direct);
    turbulence_ += (double(noise()) * 1.7 - turbulence_) * dt * 12.0;
    const double r = std::max(distance_, 1.0);
    const double extra = std::sqrt(r * r + (kWheelHeight + kEarHeight) * (kWheelHeight + kEarHeight)) - std::sqrt(r * r + (kEarHeight - kWheelHeight) * (kEarHeight - kWheelHeight));
    const double delay = std::clamp(extra / kSoundSpeed * (1.0 + 0.08 * turbulence_) * fs_, 1.0, double(echo_.size() - 2));
    const double at = double(echoAt_) - delay + double(echo_.size());
    const int i0 = int(at) % int(echo_.size());
    const double fr = at - std::floor(at);
    const double reflected = (1.0 - fr) * echo_[std::size_t(i0)] + fr * echo_[std::size_t((i0 + 1) % int(echo_.size()))];
    echoAt_ = (echoAt_ + 1) % int(echo_.size());
    return (direct + kGroundReflection * reflected) * std::min(1.0, v / 2.0 + double(shoe));
}

int railAxles(const RailVehicle& v, double carCentre, double carLength, double frontAxle, double rearAxle, bool firstCar, std::array<double, 8>& out) {
    std::array<double, 3> bogie{};
    int n = 0;
    if (v.articulated) { // between the cars: its rear end's (the first car's front end too)
        if (firstCar) bogie[std::size_t(n++)] = carCentre + 0.5 * carLength;
        bogie[std::size_t(n++)] = carCentre - 0.5 * carLength;
    } else {
        const double mid = 0.5 * (frontAxle + rearAxle);
        const double d = v.bogieDistance > 0.0 ? v.bogieDistance : frontAxle - rearAxle;
        const int count = std::clamp(v.bogies, 1, 3);
        if (count == 1) bogie[std::size_t(n++)] = mid;
        else if (count == 2) bogie[std::size_t(n++)] = mid + 0.5 * d, bogie[std::size_t(n++)] = mid - 0.5 * d;
        else bogie[std::size_t(n++)] = mid + 0.5 * d, bogie[std::size_t(n++)] = mid, bogie[std::size_t(n++)] = mid - 0.5 * d;
    }
    int count = 0;
    for (int b = 0; b < n; ++b) {
        if (v.axlesPerBogie == 3) {
            for (const double o : {v.axleSpacing, 0.0, -v.axleSpacing})
                if (count < int(out.size())) out[std::size_t(count++)] = bogie[std::size_t(b)] + o;
        } else {
            for (const double o : {0.5 * v.axleSpacing, -0.5 * v.axleSpacing})
                if (count < int(out.size())) out[std::size_t(count++)] = bogie[std::size_t(b)] + o;
        }
    }
    return count;
}

} // namespace ots
