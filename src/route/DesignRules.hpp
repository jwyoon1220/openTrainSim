#pragma once
// Korean railway track design rules: 「철도의 건설기준에 관한 규정」 as applied in the national
// rail design code KR C-14020 「궤도 선형 및 배선」 (Rev.3, 2017-07-25). Native routes fill in
// every value a route file leaves out from here, and the loader checks the alignment against
// the limits (docs/route-format.md). Speeds km/h, lengths m, cant / slack mm unless noted.
#include <string>

namespace ots::rules {

// Track bed: ballast (자갈도상) or concrete slab (콘크리트도상).
enum class Bed { Ballast, Slab };

// ---- curves (KR C-14020 3.3, 3.4)
// Maximum applied cant and cant deficiency. 「규정」 제7조 values; the code's minimum radius
// table reproduces them: ballast 160 / 80, slab 180 / 120.
double maxCant(Bed bed);
double maxCantDeficiency(Bed bed);
double maxExcessCant(); // 110
// Minimum radius of a main track curve (3.3 (2) table, interpolated).
double minRadius(double kmh, Bed bed);
// Equilibrium cant 11.8·V²/R.
double equilibriumCant(double radius, double kmh);
// Applied cant for the design speed: as close to equilibrium as the maximum cant and the
// excess cant of a slow train (half the design speed) allow, in 10 mm steps; 20 mm or less is
// not applied (3.4 (1), (2), (6) ④⑤).
double designCant(double radius, double kmh, Bed bed);

// ---- transition curves (3.5)
// Curves sharper than this need a transition curve towards a straight (3.5 (1)).
double transitionRadius(double kmh);
// Limit of the change of cant deficiency without a transition curve (3.5 (3)).
double deficiencyChangeLimit(double kmh);
// Transition length: max(C1·ΔC, C2·ΔCd), multipliers by speed (3.5 (6)), rounded up to 5 m.
double transitionLength(double cantChange, double deficiencyChange, double kmh);
// Without a transition curve the cant runs out on the straight over at least 0.6·ΔC m (3.4 (4) ②).
double cantRampLength(double cantChange);

// ---- slack (3.9): R ≤ 300 m: 2400/R − S′ (S′ = 0), at most 30 mm.
double slack(double radius);

// ---- clearance and track centres (3.10, 3.11)
// Widening of the structure gauge on a curve: 50000/R mm (EMU lines 24000/R).
double clearanceWidening(double radius, bool emu = false);
// Minimum track centre distance outside stations by design speed; in stations 4.3.
double minTrackSpacing(double kmh);
inline constexpr double kStationTrackSpacing = 4.3;

// ---- gradients and vertical curves (3.7, 3.8)
double maxGradient(double kmh);           // ‰, main track
inline constexpr double kStationGradient = 2.0; // ‰, at platforms
double curveGradientCompensation(double radius); // ‰: 700/R
double verticalCurveThreshold(double kmh); // ‰ grade change that needs a vertical curve
double verticalRadius(double kmh);        // minimum vertical curve radius
// Minimum length of a straight or a circular curve: 0.5·V (3.6).
double minElementLength(double kmh);

// ---- turnouts (해설 3, 15: 60 kg PC sleeper turnouts)
// Crossing angle of number N: N = 1 / (2·tan(θ/2)).
double crossingAngle(double number);
// Lead radius 2·G·N².
double turnoutRadius(double number, double gauge);
// Front (joint → intersection point) and back (intersection point → heel) lengths: table for
// N 8 / 10 / 12 / 15, else R·tan(θ/2) + 0.14 and 1.72·N.
double turnoutFront(double number, double gauge);
double turnoutBack(double number);
inline constexpr double kFoulingSpacing = 4.0; // fouling point: track centres 4 m apart (6.4)
inline constexpr double kTurnoutMaxGradient = 15.0; // ‰ (해설 3, 2 (10))

// ---- platforms (해설 3, 5)
inline constexpr double kPlatformMinRadius = 600.0;
double platformHeight(bool high, Bed bed); // above rail: 1.135 / 1.150 high, 0.5 low (m)
double platformEdge(Bed bed, bool emu);    // track centre → platform edge on a straight (m)

[[nodiscard]] Bed parseBed(const std::string& s);

} // namespace ots::rules
