#!/bin/sh
# Visual regression (docs/architecture.md "개발 도구"): renders fixed scenes of the example content
# (no HUD, MSAA, no frame generation, small window) and compares each with its reference in
# tests/visual/ by SSIM (ots_check --image-diff). `--update` makes the renders the references.
#
#   tools/visual-regression.sh [--update] [build dir]
set -u
UPDATE=0
if [ "${1:-}" = "--update" ]; then UPDATE=1; shift; fi
BUILD=${1:-build}
REF=tests/visual
OUT=$(mktemp -d)
cat > "$OUT/vr.cfg" <<CFG
[display]
width = 640
height = 360
[render]
aa = msaa4
frameGeneration = 0
CFG
export OTS_NO_HUD=1 OTS_WEATHER_INSTANT=1
fail=0
# name | min SSIM | environment | arguments
run() {
    name=$1; min=$2; envs=$3; shift 3
    env $envs "$BUILD/openTrainSim" "$@" --config "$OUT/vr.cfg" --frames 90 --screenshot "$OUT/$name.png" >"$OUT/$name.log" 2>&1
    if [ ! -f "$OUT/$name.png" ]; then echo "FAIL $name: no image (see $OUT/$name.log)"; fail=1; return; fi
    if [ $UPDATE = 1 ]; then mkdir -p "$REF"; cp "$OUT/$name.png" "$REF/$name.png"; echo "updated $name"; return; fi
    if [ ! -f "$REF/$name.png" ]; then echo "SKIP $name: no reference (run with --update)"; return; fi
    if "$BUILD/ots_check" --image-diff "$REF/$name.png" "$OUT/$name.png" "$min" 2>&1 | tail -1; then :; else fail=1; fi
}
NATIVE="examples/routes/safety-test.route.json --train examples/trains/test-emu --camera cab:-0.45,-0.12"
run native-day   0.97 "OTS_START_TRACK=1388" $NATIVE --time 12:00
run native-dusk  0.97 "OTS_START_TRACK=1388" $NATIVE --time 17:20
run native-night 0.97 "OTS_START_TRACK=1388" $NATIVE --time 22:00
run native-rain  0.85 "OTS_START_TRACK=1388" $NATIVE --time 12:00 --weather rain
run native-snow  0.85 "OTS_START_TRACK=1388" $NATIVE --time 12:00 --weather snow
run world-alpha  0.97 "" examples/world/ExampleWorld.world.json --world-start zz.example.station.alpha --train examples/trains/test-emu --time 12:00
echo "renders: $OUT"
exit $fail
