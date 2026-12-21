#!/bin/sh
# 경부선 장거리 스트리밍 회귀 시험. 저장소 루트에서 실행하며 Vulkan 화면과 DEM이 필요합니다.
set -eu
build=${1:-build}
out=$(mktemp -d "$build/RouteStreaming.XXXXXX")
echo "실행 기록 $out"
cat >"$out/Settings.cfg" <<'CFG'
[display]
width = 1280
height = 720
vsync = 1
[render]
viewDistance = 32000
aa = msaa4
frameGeneration = 0
CFG
route=examples/routes/GyeongbuBusanSeoul/GyeongbuBusanSeoul.route.json
failed=0
for pos in 5000 245000 400000; do
    log=$out/$pos.log
    echo "시작 거리 $pos m"
    if ! OTS_MESH_REPORT=1 OTS_NO_HUD=1 OTS_START_TRACK=$pos "$build/openTrainSim" "$route" \
        --train examples/trains/test-emu --autopilot --timefactor 8 --time 12:00 \
        --config "$out/Settings.cfg" --frames 1200 --screenshot "$out/$pos.png" >"$log" 2>&1; then
        tail -20 "$log"
        failed=1
        continue
    fi
    grep -E 'Initial streaming|Benchmark: MSAA|Benchmark: CPU stages' "$log" || true
    if grep -E 'geometry heap full|Loading: no progress|still alive at shutdown| ERR\]' "$log" ||
       ! grep -q 'Initial streaming done .* (0 objects, 0 textures left' "$log" ||
       ! grep -q 'Benchmark: MSAA' "$log" || ! test -s "$out/$pos.png"; then
        echo "실패 $log"
        failed=1
    fi
done
exit "$failed"
