// The generated running sound (audio/RailNoise): the joints struck exactly as the axles cross
// them, nothing at a standstill, the level growing with speed, never clipping or NaN.
#include "audio/RailNoise.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

using namespace ots;

static int failures = 0;
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        if (!(x)) std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x), ++failures;                         \
    } while (false)

namespace {
struct Run {
    long joints;
    double rms, peak;
};
// a car (4 axles) running at v for `seconds`, its axles fed in once per 1/60 s as the game does
Run run(double v, double seconds, double spacing, double radius = 0.0) {
    constexpr int fs = 32000;
    RailNoiseSynth s(fs, 1234);
    std::vector<std::int16_t> buf(fs / 60);
    double front = 3.0, sum = 0.0, peak = 0.0;
    long n = 0;
    for (int f = 0; f < int(seconds * 60.0); ++f) {
        RailNoiseInput in;
        in.speed = v, in.axleCount = 4, in.curveRadius = radius, in.jointSpacing = spacing, in.distance = 10.0;
        in.axles = {front, front - 2.5, front - 14.0, front - 16.5};
        s.set(in);
        s.render(buf);
        for (const std::int16_t x : buf) sum += double(x) * x, peak = std::max(peak, std::abs(double(x))), ++n;
        front += v / 60.0;
    }
    return {s.joints(), std::sqrt(sum / double(n)) / 32000.0, peak / 32000.0};
}
} // namespace

int main() {
    // 20 m/s for 10 s: 200 m, a joint every 25 m → each of the 4 axles strikes 8
    const Run r = run(20.0, 10.0, 25.0);
    CHECK(r.joints >= 31 && r.joints <= 33);
    // welded rail: none
    CHECK(run(20.0, 5.0, 0.0).joints == 0);
    // standing: silent
    const Run still = run(0.0, 2.0, 25.0);
    CHECK(still.joints == 0 && still.peak < 0.002);
    // louder with speed (rolling ~30·log v dB: 15 → 30 m/s ≈ +9 dB; the joints too)
    const Run slow = run(15.0, 6.0, 25.0), fast = run(30.0, 6.0, 25.0), veryFast = run(83.0, 3.0, 25.0);
    CHECK(fast.rms > slow.rms * 1.8 && veryFast.rms > fast.rms * 2.0);
    // never past full scale, never NaN (the soft limit), squeal in a tight curve included
    const Run curve = run(10.0, 6.0, 25.0, 180.0);
    CHECK(curve.rms > run(10.0, 6.0, 25.0).rms);
    for (const Run& x : {r, slow, fast, veryFast, curve}) CHECK(std::isfinite(x.rms) && x.peak <= 1.0);
    std::printf("rail noise: %s (joints %ld, rms 15 / 30 / 83 m/s: %.3f / %.3f / %.3f)\n", failures ? "FAILED" : "ok", r.joints, slow.rms, fast.rms, veryFast.rms);
    return failures ? 1 : 0;
}
