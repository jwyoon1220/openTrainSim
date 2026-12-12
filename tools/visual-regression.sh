#!/bin/sh
# Visual regression (docs/architecture.md "개발 도구"): renders fixed scenes of the example content
# (no HUD, MSAA, no frame generation, small window) and compares each with its reference in
# tests/visual/ by SSIM (ots_check --image-diff).
#
#   tools/visual-regression.sh [--update | --allow-missing] [build dir]
#
# Exit code 0 only when every scene rendered (the game exited 0 with an image) and matched its
# reference. A missing reference fails, unless --allow-missing, which reports the run as
# INCOMPLETE (exit 2: not a pass). --update writes the renders as the new references (exit 3: a
# new baseline to review, never a pass).
set -u
MODE=check
case "${1:-}" in
--update) MODE=update; shift ;;
--allow-missing) MODE=allow; shift ;;
esac
BUILD=${1:-build}
REF=${OTS_VR_REF:-tests/visual} # (OTS_VR_REF: another reference set, e.g. to test this script)
OUT=$(mktemp -d)
cat > "$OUT/vr.cfg" <<CFG
[display]
width = 640
height = 360
[render]
aa = msaa4
frameGeneration = 0
CFG
export OTS_NO_HUD=1 OTS_WEATHER_INSTANT=1 OTS_NO_EXTERNAL_ASSETS=1 # (the same pictures with or without tools/FetchAssets.sh)
failed=0 missing=0 passed=0 updated=0
summary=""
note() { summary="$summary
$1"; echo "$1"; }
# name | min SSIM | environment | arguments
run() {
    name=$1; min=$2; envs=$3; shift 3
    rm -f "$OUT/$name.png"
    env $envs "$BUILD/openTrainSim" "$@" --config "$OUT/vr.cfg" --frames 90 --screenshot "$OUT/$name.png" >"$OUT/$name.log" 2>&1
    code=$?
    if [ $code -ne 0 ] || [ ! -f "$OUT/$name.png" ]; then note "FAIL    $name: render failed (exit $code, see $OUT/$name.log)"; failed=$((failed + 1)); return; fi
    if [ $MODE = update ]; then mkdir -p "$REF"; cp "$OUT/$name.png" "$REF/$name.png"; note "UPDATED $name (review it before relying on it)"; updated=$((updated + 1)); return; fi
    if [ ! -f "$REF/$name.png" ]; then
        if [ $MODE = allow ]; then note "MISSING $name: no reference"; missing=$((missing + 1)); else note "FAIL    $name: no reference (--update makes one, --allow-missing skips)"; failed=$((failed + 1)); fi
        return
    fi
    result=$("$BUILD/ots_check" --image-diff "$REF/$name.png" "$OUT/$name.png" "$min" 2>&1)
    code=$?
    line=$(printf '%s\n' "$result" | tail -1 | sed 's/^.*image-diff: //')
    if [ $code -eq 0 ]; then note "PASS    $name: $line"; passed=$((passed + 1)); else note "FAIL    $name: $line"; failed=$((failed + 1)); fi
}
NATIVE="examples/routes/safety-test.route.json --train examples/trains/test-emu --camera cab:-0.45,-0.12"
run native-day   0.97 "OTS_START_TRACK=1388" $NATIVE --time 12:00
run native-dusk  0.97 "OTS_START_TRACK=1388" $NATIVE --time 17:20
run native-night 0.97 "OTS_START_TRACK=1388" $NATIVE --time 22:00
run native-rain  0.85 "OTS_START_TRACK=1388" $NATIVE --time 12:00 --weather rain
run native-snow  0.85 "OTS_START_TRACK=1388" $NATIVE --time 12:00 --weather snow
run world-alpha  0.97 "" examples/world/ExampleWorld.world.json --world-start zz.example.station.alpha --train examples/trains/test-emu --time 12:00
echo "renders: $OUT"
echo "summary: $passed passed, $failed failed, $missing missing, $updated updated"
[ $failed -gt 0 ] && exit 1
[ $MODE = update ] && exit 3
[ $missing -gt 0 ] && exit 2
exit 0
