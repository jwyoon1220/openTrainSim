#!/bin/sh
# Baseline measurements before (and after) an architectural change (docs/engine-kernel.md
# "기준선"): every self-test, the determinism check, the visual regression, and N benchmark runs
# of one fixed scene with their raw frame times. Everything goes into one directory with the
# machine description, so two baselines can be compared.
#
#   tools/Baseline.sh [build dir] [out dir] [runs]
#
# Exit code: 0 when every check passed (the benchmark itself is a measurement, not a check).
set -u
BUILD=${1:-build}
OUT=${2:-baseline-$(date +%Y%m%d-%H%M%S)}
RUNS=${3:-5}
mkdir -p "$OUT"
fail=0
log() { echo "$1" | tee -a "$OUT/summary.txt"; }

# the machine and the build
{
    echo "date: $(date -Iseconds)"
    echo "commit: $(git rev-parse HEAD 2>/dev/null) $(git status --porcelain 2>/dev/null | wc -l) changed files"
    echo "kernel: $(uname -srm)"
    echo "cpu: $(grep -m1 'model name' /proc/cpuinfo 2>/dev/null | cut -d: -f2)"
    echo "gpu: $(command -v vulkaninfo >/dev/null && vulkaninfo --summary 2>/dev/null | grep -m2 -E 'deviceName|driverInfo' | tr -s ' ' | tr '\n' ';')"
    echo "power: $(cat /sys/firmware/acpi/platform_profile 2>/dev/null || echo unknown)"
    echo "build type: $(grep -m1 CMAKE_BUILD_TYPE "$BUILD/CMakeCache.txt" 2>/dev/null | cut -d= -f2)"
    echo "caches: $(du -sh "${XDG_CACHE_HOME:-$HOME/.cache}/openTrainSim" 2>/dev/null | cut -f1) (not cleared: warm)"
} > "$OUT/machine.txt"

check() { # name, command...
    name=$1; shift
    "$@" >"$OUT/$name.log" 2>&1
    code=$?
    if [ $code -eq 0 ]; then log "PASS $name"; else log "FAIL $name (exit $code, $OUT/$name.log)"; fail=1; fi
}
check ctest ctest --test-dir "$BUILD" --output-on-failure
for t in selftest geometry-selftest content-selftest rail-selftest world-selftest net-selftest; do
    check "$t" "$BUILD/ots_check" "--$t"
done
check determinism "$BUILD/ots_check" --determinism examples/routes/safety-test.route.json examples/trains/test-emu
check visual-regression tools/visual-regression.sh "$BUILD"

# benchmark: the same scene, RUNS times, without vsync (a hidden or occluded window is throttled by
# the compositor with it: 20 fps, measuring nothing); 600 frames, the first 200 are warm-up (FrameBenchmark)
cat > "$OUT/bench.cfg" <<CFG
[display]
width = 1600
height = 900
vsync = 0
[render]
frameGeneration = 0
CFG
i=1
while [ $i -le "$RUNS" ]; do
    OTS_NO_HUD=1 OTS_START_TRACK=1388 OTS_FRAME_LOG="$OUT/frames-$i.txt" "$BUILD/openTrainSim" examples/routes/safety-test.route.json \
        --train examples/trains/test-emu --time 12:00 --config "$OUT/bench.cfg" --frames 600 >"$OUT/bench-$i.log" 2>&1
    code=$?
    line=$(grep -m1 'Benchmark: ' "$OUT/bench-$i.log" | sed 's/^.*Benchmark: //')
    first=$(grep -m1 'First frame:' "$OUT/bench-$i.log" | sed 's/^.*First frame: //')
    if [ $code -ne 0 ] || [ -z "$line" ]; then log "bench $i: FAILED (exit $code)"; fail=1; else log "bench $i: $line | first frame $first"; fi
    i=$((i + 1))
done
# the spread of the averages: whether a 2 % change could be told apart at all
python3 -I - "$OUT" "$RUNS" <<'PY' | tee -a "$OUT/summary.txt"
import sys, statistics, os
out, runs = sys.argv[1], int(sys.argv[2])
avgs, lows = [], []
for i in range(1, runs + 1):
    f = os.path.join(out, f"frames-{i}.txt")
    if not os.path.exists(f): continue
    v = sorted(float(x) for x in open(f) if x.strip())
    if not v: continue
    avgs.append(sum(v) / len(v)); lows.append(1000.0 / v[min(len(v) - 1, int(len(v) * 0.99))])
if len(avgs) >= 2:
    m, s = statistics.mean(avgs), statistics.stdev(avgs)
    print(f"frame time avg {m:.3f} ms, stdev {s:.3f} ms ({100*s/m:.1f} %), 1% low mean {statistics.mean(lows):.1f} fps over {len(avgs)} runs")
    print("2 % changes: " + ("distinguishable" if 2 * s / m < 0.02 else "NOT distinguishable with this spread (more runs, or 'undecided')"))
else:
    print("too few benchmark runs for a spread")
PY
log "results: $OUT"
exit $fail
