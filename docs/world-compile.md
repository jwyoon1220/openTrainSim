# 세계 컴파일 (`rail::Compiler`)

콘텐츠 패키지의 시설·구간 상세 파일을 하나의 선로 그래프(`rail::RailSnapshot`)로 만드는 과정입니다. 명세 `docs/railway-world-architecture-spec.md`의 C1–C5 단계입니다.

```
./build/ots_check --compile examples/world/ExampleWorld.world.json
./build/ots_check --compile <세계.world.json | 패키지...> [--select <자원>=<패키지>] [--cache <디렉터리>]
                  [--geojson out.json] [--schematic out.svg [--ref <노선 주소>/<기준>]] [--lang ko_kr]
                  [--path <edge 주소>@<m>[:backward] <edge 주소>@<m> [--electric ac25k] [--dual] [--gauge 1435] [--signalling ats] [--one-cab]]
./build/ots_check --world-selftest [examples/world]
```

예제는 `examples/world/ExampleWorld.world.json`입니다. 가상 국가 `zz`의 거시 선로망(`ExampleMacro`)에 상세 선로 두 패키지가 붙습니다.
- `ExampleDetail`: 알파역(신호·폐색·진로·승강장), 알파–브라보 구간, 브라보역
- `ExampleDetailAlt`: 브라보역의 다른 구현. 대피선이 남쪽에 있고, 비전철이며 한 방향만 다닙니다.

## 세계 설정

```jsonc
{ "format": "ots-world", "formatVersion": 1,
  "packages": ["ExampleMacro", "ExampleDetail", "ExampleDetailAlt"],   // 이 파일 기준 상대 경로, 또는 .otspkg
  "select": { "zz.example.station.bravo": "zz.example.package.detail" },
  "scenarios": [] }
```

- 패키지 순서는 매니페스트의 의존 관계로 정합니다(B1).
- `select`는 구현이 둘 이상인 시설에서 하나를 고릅니다(명세 §5.4).
- `scenarios`에 적은 시나리오 패키지를 그 순서로 적용합니다. 아래 [시나리오](#시나리오)를 보세요.
- `drive`가 있으면 게임이 그 세계를 달립니다. 아래 [세계 달리기](#세계-달리기)를 보세요.

## 세계 달리기

`drive`를 적은 세계 파일은 노선처럼 엽니다. 메뉴의 노선 목록에도 "(컴파일된 세계)"로 나옵니다.

```
./build/openTrainSim examples/world/ExampleWorld.world.json
./build/ots_check --world-route examples/world/ExampleWorld.world.json 경로.route.json   # 만든 노선을 보고 검사
```

```jsonc
"drive": {
  "name": "예제 세계 alpha → bravo",
  "from": "zz.example.station.alpha:edge.e1@10",     // edge 주소@m, 거꾸로 달리면 끝에 :backward
  "to": "zz.example.station.bravo:edge.e6@90",
  "train": "../trains/test-emu",                      // 이 파일 기준
  "startTime": "08:00",
  "utcOffset": 0,                                     // 시계의 시간대(시): 하늘의 해·별 위치
  "geoidHeight": 25.5,                                // 그곳의 지오이드고(m): 지형이 레일 표고를 씀(선택)
  "locale": "ko_kr",
  "vehicle": { "electrification": ["ac25k"], "signalling": ["ats"], "gauge": 1435, "dualMode": false },
  "environment": { "sunAzimuth": 150, "sunElevation": 40 }   // 해 방위는 지도 기준(북 0°, 시계 방향)
}
```

**처리 순서:**
1. 세계를 컴파일합니다. 사용자 캐시 디렉터리(`~/.cache/openTrainSim/world`, Windows `%LOCALAPPDATA%\openTrainSim\cache\world`)의 `.otscache`를 씁니다.
2. `from`에서 `to`까지 경로를 찾습니다(`PathFinder`, §7.4 호환성). 운전실 하나로 달리므로 역전하는 경로는 쓰지 않습니다. `vehicle.signalling`을 빼면 세계에 있는 신호 체계를 모두 갖춘 것으로 봅니다.
3. 경로를 자체 노선(`docs/route-format.md`)으로 옮깁니다.
   - 평면: edge의 직선·원곡선·clothoid가 그대로 `curves`가 됩니다(clothoid는 그 길이의 `transition`). 거꾸로 지나는 edge는 곡선 방향을 뒤집습니다.
   - 종단: 구배는 `grades`, 종곡선은 그 길이와 구배차로 `verticalRadius`가 됩니다.
   - 캔트: 상세 형상에 캔트가 있으면 그 값을, 없으면 설계기준 값을 씁니다.
   - 속도 제한과 열차방호장치: edge 속성의 `maxSpeedKmh`와 `signalling`에서 가져옵니다.
   - 역: 경로가 20 m 이상 지나는 시설의 승강장이 역이 됩니다. 시설마다 첫 승강장 하나이고, 열차 앞은 승강장 끝 10 m 앞에 섭니다. 문 방향은 승강장 쪽(진행 방향 기준)입니다. 이름은 패키지 언어 파일에서 가져옵니다. 경로 끝 50 m 안에서 끝나는 승강장은 종착역입니다.
   - 신호: 진행 방향을 향한 장내·출발·폐색 신호를 그 자리에 두고, 반대쪽을 향한 것은 역방향 신호(`signals.reverse`)가 됩니다(입환 신호는 뺍니다). 출발 신호는 바로 뒤 역의 출발을 붙잡습니다. 역에서 신호를 자동으로 만들지 않습니다(`"signals": {"stations": false}`).
   - 옆 선로: 경로에서 60 m 안에 있고 경로 방향과 30° 안으로 나란한 edge(측선, 루프의 다른 쪽, 복선의 다른 선로)를 측량 평행 선로(`tracks[].profile`, rail 0에서의 옆 거리)로 옮깁니다. 한 edge가 다른 edge의 가장 곧은 연속이면(양쪽에서 서로) 한 선로로 잇습니다.
   - 분기기: 옆 선로가 다른 선로(rail 0이나 다른 옆 선로)에서 갈라지거나 합류하는 노드에 자체 노선 편개 분기기(`single`, 대향/배향)를 둡니다. 리드 반경은 그곳 60 m 안의 가장 급한 곡선, 번수는 √(R / 2G)입니다. 옆 선로는 자체 노선 분기기가 끝나는 곳에서 시작해 곧바로 이어집니다. 전체가 분기 구간인 edge(두 선로 사이 건넘선)는 `crossover`가 됩니다. 옆 선로의 승강장은 `platforms`로 그립니다(정차하지 않음).
4. 그 노선을 자체 노선처럼 만듭니다. 그 뒤로는 HUD, CTC, AI, 보안장치, 멀티플레이 모두 rail 0으로 다룹니다.

**정확도:** `--world-selftest`가 만든 노선의 rail 0을 컴파일된 선로와 25 m마다 비교합니다. 블록은 정확한 방향 변화만큼 돌지만 블록 하나가 원호 하나라서, 블록 중간에서 시작하는 곡선은 최대 L²·Δk/8(25 m 블록, R 300 m에서 0.26 m)만큼 옆으로 어긋납니다. 이 어긋남은 선로를 따라 커지지 않습니다. 예제에서 직선 6.3 km는 9 mm, S자 곡선은 0.37 m, 역방향 5.3 km는 0.31 m입니다. 높이 차는 0입니다.

**옆 선로의 정확도:** 옆 거리는 컴파일된 선로를 rail 0에 투영한 값이라 rail 0과의 관계는 그대로입니다. 분기 구간만 자체 노선 분기기 치수로 그려서, 세계의 분기선 형상과 다를 수 있습니다(예제: 세계 S자 73.5 m, 자체 노선 분기기 75.2 m). 전철기는 `K`와 CTC로 바꿀 수 있고, 처음 위치는 정위(rail 0 방향)입니다.

**지선:** 옮긴 선로(경로, 옆 선로)에서 갈라지는 나머지 edge는 가장 곧은 연속끼리 사슬로 묶어 자체 노선의 다른 선로(`lines`)로 옮깁니다. 갈라지는 점(선로와 옆 거리)과 방향에서 시작해 세계의 선형 그대로 가고, 다른 옮긴 선로에 닿으면 거기서 끝납니다. 두 단계(지선의 지선)까지, 사슬 하나는 20 km까지입니다. 제한 속도는 사슬 edge의 가장 낮은 값이고, 사슬 위 시설의 승강장은 그 선로의 역(`line`)이 됩니다. 옆 선로가 되려다 못 된 edge(경로 옆에서 끝나는 분기선 등)도 지선으로 갑니다. 예: 30° 갈라져 600 m 가는 지선의 끝이 세계 위치와 0.01 m.

**분기기 종류:** 같은 곳에서 서로 반대로 기운 건넘선 두 개는 시저스 크로스오버(`scissors`)가 됩니다. 양개 분기기는 편개(`single`)로 근사합니다.

**연동 진로의 점유:** 진로가 지나는 선로(진입 신호부터, rail 0과 옆 선로)를 함께 옮겨, CTC에서 진로를 설정할 때 그 위에 열차가 있으면 거부합니다.

**지형:** 세계 파일 옆에 `<이름>.terrain.json`(예: `ExampleWorld.world.json` → `ExampleWorld.terrain.json`)을 두면 지형을 만듭니다(`docs/terrain.md`). `anchors`는 적지 않아도 됩니다. 만든 노선이 지도 위치를 알고 있어서(`Route::mapAnchors`: 경로의 측지 좌표, 250 m마다) 그것을 기준점으로 씁니다. 기준점 구간 축척은 1.000입니다. 세계의 높이는 타원체고라 그대로는 레일 표고가 아닙니다. `drive.geoidHeight`(그곳의 지오이드고 N, m)를 주면 기준점에 레일 표고(타원체고 − N)를 넣어 지형이 그 높이를 씁니다(명세 D26: 노선마다 상수 근사). 없으면 높이 맞춤은 DEM 중앙값 방식 그대로입니다.

**연동 진로:** 세계의 진로(`interlocking.json`) 중 전철기가 모두 옮겨진 분기기이거나 경로가 정한 위치 그대로인 것이 `Route::interlocking`이 됩니다. 전철기는 분기기 선단 위치로, 진입 신호는 rail 0 위 위치로 맞춥니다(진행 방향을 향하지 않는 신호에서 시작하는 진로는 진입 신호 없이 전철기만). 경합 목록은 세계의 것을 씁니다. CTC 진로 제어반에서 설정·해정합니다(`docs/ctc.md`). 예제: 알파의 진로 5개, dep1은 알파 출발 신호에서 시작, dep2는 490 m 전철기 반위.

**하늘:** 해·달·별의 위치를 경로의 위도·경도와 진행 방위로 계산합니다. 시간대는 `drive.utcOffset`(시, 없으면 설정 파일의 `[sky] utcOffset`)입니다. 예제 세계는 경도 0°라 `0`입니다.

**멀티플레이:** 세계 파일로 접속하면 `Hello::routeHash`는 파일 해시가 아니라 컴파일된 세계의 `infraHash`, `drive`의 출발·도착·차량, 변환기 버전으로 만든 값입니다. 패키지를 다른 경로에 두었거나 `drive.name`·언어 파일이 달라도 같은 세계·같은 경로면 접속됩니다. 서버도 `ots_server --route <세계.world.json>`으로 같은 값을 계산합니다.

**아직 안 되는 것:**
- 옮긴 선로와 이어지지 않는 선로, 지선의 지선의 지선(세 단계 이상)은 옮기지 않습니다.
- 옆 선로의 높이는 rail 0을 따릅니다.
- 양개 분기기와 옆 선로끼리 갈라지는 복잡한 구내는 편개·건넘선·시저스로만 옮깁니다.
- 렌더러는 노선 좌표(rail 0 시작이 원점)로 그립니다. 세계 전체를 ECEF/파티션 ENU로 그리는 일은 파티션 스트리밍과 함께 합니다.

## 시나리오

시나리오는 `type: "scenario"` 패키지이고 `scenario.json`에 변경 목록을 둡니다(명세 §12, 스키마 `docs/schema/Scenario.schema.json`). 세계 설정의 `packages`에 패키지를 넣고 `scenarios`에 그 주소를 적으면, 모든 시설·구간을 읽은 뒤 적은 순서로 적용합니다.

```jsonc
{ "changes": [
  { "op": "attributes", "target": "zz.example.section.alpha_bravo:edge.e1", "set": { "maxSpeedKmh": 30 } },  // 서행
  { "op": "disable", "target": "zz.example.station.bravo:edge.e4" },                                         // 운휴: 선로는 남고 진입 불가
  { "op": "geometry", "target": "zz.example.station.alpha:edge.e3",
    "geometry": { "start": [-2883, 0, 10], "azimuth": 90, "horizontal": [ … ] } }                          // 선형 교체
] }
```

- 대상은 edge 주소, 또는 시설·구간 주소(그 edge 전부)입니다.
- `attributes`: `attributes.json`과 같은 필드를 덮어씁니다.
- `disable`: 그 edge로 드나드는 천이를 없앱니다. 선로는 그려지지만 양 끝이 차막이가 되고 경로 탐색은 지나지 않습니다.
- `geometry`: edge 선형을 바꿉니다. `start`와 `azimuth`를 주어야 하고, 양 끝이 원래 자리(5 cm)에 있어야 합니다(만나는 edge는 그대로이므로).
- 두 시나리오가 같은 대상의 같은 필드를 바꾸면 나중 것이 이기고 경고합니다. 시나리오가 아닌 패키지를 적으면 오류입니다.
- 결과는 `infraHash`에 들어가므로 시나리오가 다르면 멀티플레이 일치 값과 캐시가 달라집니다.

## 상세 파일 (명세 §5.2)

```
facilities/<디렉터리>/facility.json      (구간은 sections/<디렉터리>/section.json)
                      ports.json topology.json geometry.json signals.json blocks.json
                      interlocking.json platforms.json attributes.json references.json
connections.json                         패키지 간 포트 연결
migrations.json                          영속 키 이전 (§13)
```

스키마는 `docs/schema/`에 있습니다. 파일 안의 이름(`e1`, `n2`, `w1`)은 그 시설 안의 로컬 이름입니다. 컴파일하면 `<시설 주소>:edge.e1`처럼 전체 주소가 되고, 이것이 저장·시나리오·다른 패키지가 쓰는 영속 키입니다.

### facility.json / section.json

```jsonc
{ "id": "zz.example.station.alpha", "uuid": "…",          // 정규 UUID (거시 선로망과 같아야 함)
  "frame": { "origin": [0.01, 0.035, 10.0] },              // 평면 좌표의 원점 [위도, 경도, 타원체고]
  "completeness": { "topology": "detailed", "geometry": "approximate" },
  "verification": "unverified", "existence": "fictional" }
```

- **평면 좌표(D28):** 원점 중심의 타원체 횡메르카토르(`k0 = 1`)이고, 높이는 타원체고입니다. 접평면(ENU)은 5 km 밖에서 타원체 위로 2 m 떠서 경계 포트 높이 검사(5 cm)를 맞출 수 없습니다. 횡메르카토르는 지구 곡면을 따르고, 축척 오차는 중심에서 10 km일 때 1.2e-6입니다.
- **완성도:** 적은 값을 씁니다. 적지 않았으면 파일이 있는 구성 요소는 `approximate`, 없는 것은 `none`입니다. 파일이 없는데 `none`이 아닌 값을 적으면 경고합니다.
- **확장 패키지:** `extends`로 구성 요소만 더하는 패키지는 이 파일에 `id`만 적습니다.

### topology.json

```jsonc
{ "edges": [ { "id": "e1", "from": "n1", "to": "n2" }, … ],
  "switches": [ { "id": "w1", "toe": "e1.end", "normal": "e2.start", "reverse": "e3.start" },   // 분기기 줄임
                { "id": "s1", "states": 2 } ],                                                 // 일반 전철기
  "transitions": [ { "from": "a.end", "to": "c.start", "when": { "s1": 0 } } ] }
```

- 노드는 edge가 언급할 때 생깁니다.
- **분기기 줄임:** 천이 네 개를 만듭니다. 대향(toe → normal/reverse)은 상태 조건 0/1이 붙고, 배향(normal/reverse → toe)은 조건이 없습니다.
- 더블슬립이나 3방향 분기기는 `transitions`로 직접 적습니다.
- `when`과 진로 `switches`의 상태는 그 전철기에 있는 상태(0 … `states`−1의 정수)여야 합니다. 아니면 오류입니다.
- 천이를 적지 않은 노드에 edge 끝이 정확히 둘이면 양방향 직진 천이를 만듭니다. 셋 이상인데 천이가 없으면 오류입니다.

### geometry.json

```jsonc
{ "edges": {
  "e1": { "start": [-3183.0, 0.0, 10.0], "azimuth": 90.0, "horizontal": [ { "type": "straight", "length": 300 } ] },
  "e3": { "horizontal": [ { "type": "arc", "length": 36.765349, "radius": -300 }, { "type": "arc", "length": 36.765349, "radius": 300 } ] },
  "s":  { "start": […], "azimuth": 90, "horizontal": [ { "type": "clothoid", "length": 60, "radius0": 0, "radius1": 800 } ],
          "vertical": [ { "length": 200, "permille0": 0, "permille1": 5 }, { "length": 1000, "permille": 5 } ],
          "cant": [ [0, 0], [60, 105] ] } } }
```

- 반경이 양수이면 오른쪽으로 굽습니다. 0은 직선입니다.
- 길이는 평면 길이(D21)입니다. edge 길이는 레일을 따라 잰 길이입니다.
- 종단 요소가 없으면 시작 높이로 평탄합니다. 캔트는 `[평면 거리 m, mm]`입니다.
- **`start`를 빼면** 앞서 적은 edge 가운데 그 edge의 시작 노드에서 끝나거나 시작하는 것의 위치와 방위를 이어받습니다. 분기기의 두 갈래는 선단의 위치와 방위를 함께 씁니다.
- **노드 검사:** 한 노드에 닿는 edge 끝은 서로 5 cm 안(수평·수직)에 있어야 합니다(오류). 천이에서 0.1° 넘게 꺾이면 경고합니다.

### ports.json, connections.json

```jsonc
{ "ports": [ { "name": "east", "at": "e6.end" } ] }
{ "connections": [ { "a": "zz.example.station.alpha:port.east", "b": "zz.example.section.alpha_bravo:port.west" } ] }
```

- 경계 포트는 자기 노드의 유일한 edge 끝이어야 합니다.
- 연결은 이름으로만 합니다. 좌표가 가까워도 저절로 잇지 않습니다(명세 §7.2).
- 연결 검사(명세 §7.3, ECEF로 계산)는 모두 오류입니다.
  - 수평 거리 0.05 m 이하, 수직 차 0.05 m 이하
  - 마주 보는 접선의 각도 차 0.1° 이하
  - 공통 궤간이 있음
  - 허용 진행 방향이 이음매를 넘어 이어짐
- 전철화 방식이나 신호 체계가 다르면 경고입니다.
- 연결하지 않은 포트는 차막이로 남고, 경고로 알립니다.

### attributes.json

```jsonc
{ "default": { "gauge": 1435, "electrification": "ac25k", "signalling": "ats", "maxSpeedKmh": 100, "axleLoadT": 22 },
  "edges": { "e4": { "electrification": "", "direction": "forward", "maxHeightM": 4.8, "maxWidthM": 3.4 } } }
```

`gauge`는 `[1067, 1435]`처럼 두 궤간도 됩니다. `electrification: ""`은 비전철입니다. `direction`은 `both`, `forward`, `backward`입니다.

### signals.json, platforms.json, blocks.json, interlocking.json

```jsonc
{ "signals": [ { "id": "home", "edge": "e6", "offset": 250, "facing": "backward", "kind": "home", "aspects": 3 } ] }
{ "platforms": [ { "id": "p1", "edge": "e2", "from": 20, "to": 180, "side": "left" } ] }
{ "blocks": [ { "id": "b3", "edges": ["e3", "e4", "e5"] } ] }
{ "routes": [ { "id": "arr1", "entry": "home", "exit": "shunt", "path": ["e6", "e2"], "switches": { "w1": 0 } } ] }   // exit, switches는 선택
```

- **진로:**
  - 첫 edge는 진입 신호기의 edge이고, 방향은 그 신호기의 `facing`입니다.
  - 컴파일러가 위상을 따라 `path`를 걸으며 지나는 전철기의 상태를 구합니다. 배향으로 지나는 전철기도 맞는 쪽으로 넣어 쇄정합니다.
  - `switches`는 경로 밖 전철기(측방 방호)이거나 확인용입니다. 경로가 요구하는 상태와 다르면 오류입니다.
  - 진로끼리는 edge를 함께 쓰거나 한 전철기를 다른 상태로 요구하면 경합합니다. 경합 목록은 컴파일러가 만듭니다.
- **검사:**
  - 오류: 정의되지 않은 참조, 중복 이름, edge 범위를 벗어난 offset, 한 edge가 두 폐색에 속함
  - 경고: 쓰이지 않는 전철기, 진로에 쓰이지 않는 신호기, 폐색에 없는 edge

### references.json (노선 LRS, 명세 §9.2)

```jsonc
{ "references": [ { "line": "zz.example.line.main", "ref": "main",
    "intervals": [ { "edge": "e2", "c0": 0.3, "c1": 0.5, "track": "1" },
                   { "edge": "e6", "lo": 50, "hi": 100, "c0": 6.416, "c1": 6.466 } ],
    "equations": [ { "edge": "e6", "offset": 50, "before": 6.316, "after": 6.416 } ] } ] }
```

- 기준은 `lines.json`이 선언합니다: `"references": [ { "id": "main", "unit": "km", "origin": "…" } ]`.
- 구간은 겹칠 수 있습니다(상하선, 이정 방정식 전후, 루프).
- **역질의는 목록을 반환합니다.** `track` 거르개나 직전 위치 힌트(`near`)가 있으면 하나를 고릅니다.
- 방정식이 있는 점에서는 앞 구간이 `before`로 끝나고 뒷 구간이 `after`로 시작해야 합니다.

## 대체 구현과 확장 (명세 §5.4)

- 시설의 정규 주소와 UUID는 거시 데이터를 소유한 패키지(`provides`)가 정합니다.
- 상세 구현 패키지는 `implements`에 자원과 구성 요소를 적습니다. 적지 않은 구성 요소 파일이 있으면 오류입니다.
- **구현(`topology.json`이 있는 디렉터리)의 수에 따라:**
  - 하나면 그것을 씁니다.
  - 둘 이상이면 세계 설정의 `select`가 없을 때 오류입니다. 조용한 우선순위는 없습니다.
  - 모든 구현은 경계 포트 이름 집합이 같아야 합니다.
- `extends` 패키지는 구성 요소만 더합니다(예: 다른 회사가 만든 신호). 한 구성 요소를 두 패키지가 주면 오류입니다.
- 다른 시설의 선로가 같은 곳을 지나면 공간 중복을 경고합니다.
  - 먼저 약 100 m 격자로 다른 부분의 선로 가까이 가는 edge만 고르고, 그 edge만 2 m 간격으로 약 1 m 격자에 놓습니다.
  - 높이 차가 3 m 넘으면(입체 교차) 겹침이 아닙니다.
  - 공유 칸이 셋 이상(약 6 m)일 때만 경고합니다. 평면 교차처럼 한두 칸 스치는 것은 경고하지 않습니다.

## 거시–미시 검증 (C2)

`verifyMacro`가 상세가 있는 시설마다 기준점을 정합니다. 기준점은 자기 선로 위에서 거시 위치에 가장 가까운 점입니다.

**연결마다 판정:**
- `confirmed`
  - 선로가 다른 시설을 지나지 않고 두 기준점을 잇습니다.
  - 그 거리가 `lengthM`과 맞습니다(허용 1 m + 두 시설의 정확도 + 2 %).
- `mismatch`: 길이 다름, 또는 길이 없음. 오류입니다.
- `unverified`: 한쪽이라도 상세가 없습니다.

**`MacroRoutingGraph`:**
- `confirmed` 연결만 열차 경로에 씁니다. 길이는 선로 길이입니다.
- 미검증 연결이 섞인 경로는 "추정"으로 표시하고, 열차를 놓거나 움직이는 데 쓰지 않습니다.

노선의 `traversal`도 검사합니다(명세 §9.1).
- edge가 있어야 하고, 앞뒤 edge가 위상으로 이어져야 합니다.
- 접속 포트는 traversal의 첫 edge나 끝 edge에 있어야 합니다.
- 상대 노선이 접속 시설을 지나지 않으면 경고입니다.

## 캐시와 해시 (C3, 명세 §6)

- **파일:** `--cache <디렉터리>`는 `<입력 해시>.otscache`를 읽거나, 컴파일해서 씁니다. 임시 파일에 쓴 뒤 이름을 바꿉니다.
  - 컴파일 경고는 옆의 `<입력 해시>.warnings.txt`(한 줄에 하나)에 두고, 캐시에서 읽을 때 다시 보고합니다. 캐시를 쓰든 안 쓰든 같은 경고가 나옵니다.
- **형식:** 명세 §6.2 그대로입니다.
  - 헤더, 구역 표, 64바이트 정렬, 리틀엔디언, 문자열 blob + 오프셋 표
  - 위상은 빌더를 거쳐 다시 만들어 한 번 더 검사합니다.
- **읽기 검사:** 오프셋, 크기, 개수, 인덱스를 모두 확인합니다. 내용 해시(`infraHash`)가 맞지 않거나 컴파일러 버전이 다르면 거부하고 다시 컴파일합니다.
- **결정성:** 같은 입력은 바이트 단위로 같은 캐시가 됩니다(`--world-selftest`가 검사).

| 해시 | 입력 | 쓰임 |
|---|---|---|
| `infraHash` | 컴파일 결과 전체(위상, 형상, 속성, 신호, 진로, LRS, 고른 구현) | 멀티플레이 일치, 저장 호환 |
| 입력 해시 | `lang/`·`assets/`와 현지화 패키지를 뺀 모든 패키지 파일, 선택, 시나리오, 컴파일러 | 캐시 파일 이름 |
| `localeHash` | `lang/` | 표시만. 현지화 패키지를 더해도 `infraHash`와 캐시는 그대로 |
| `assetHash` | `assets/` | 렌더 캐시 |

## 저장 데이터 (C3, 명세 §13)

`rail::writeSave`/`readSave`가 저장 파일을 읽고 씁니다(`"format": "ots-save"`).
- 세계 설정 사본과 `infraHash`를 적습니다.
- 열차 위치(edge 주소 + offset + 방향), 전철기 상태, 설정된 진로를 모두 영속 키로 적습니다.

`resolveSave`의 로드 절차:
1. `infraHash`가 같으면 그대로 풉니다.
2. 다르면 패키지들의 `migrations.json`을 따라 키를 옮깁니다.
   - `to` + `shift`: 이름 바꿈
   - `split`: 옛 offset으로 나눈 edge
3. 풀리지 않는 키나 범위를 벗어난 offset이 하나라도 있으면 목록과 함께 로드를 거부합니다.

`unmigratedKeys(이전, 새)`는 마이그레이션 없이 사라진 키를 나열합니다(패키지 갱신 경고).

## 경로 탐색 (C5, 명세 §7.4)

`rail::findPath`는 `(edge, 방향)` 상태로 탐색하고, 차량 호환성을 탐색 중 거르개로 씁니다.

| 조건 | 판정 |
|---|---|
| 궤간 | 차량 궤간이 edge 궤간 중 하나 |
| 전철화 | 전기차는 받는 방식으로 전철화된 edge만. 비전철은 거부, 복합 동력(`dualMode`)은 허용 |
| 진행 방향 | edge의 `direction` |
| 축중·높이·폭 | edge 한계 ≥ 차량 값. 한계가 없으면 경고 후 허용, `strict`면 거부 |
| 신호 체계 | 차량이 싣지 않은 체계의 edge는 거부. 무신호 edge는 허용(D18) |
| 역전 | 양쪽 운전실 차량만. edge 끝을 지나 되돌아오는 이동이며 비용(기본 600 m)이 붙음 |

결과에는 지나는 edge, 설정할 전철기 상태, 역전 횟수가 들어갑니다. 한계 미상 경고는 결과 경로가 지나는 edge의 것만 담습니다(탐색 중 들른 edge는 빼고).

## 연동 (C5)

`rail::Interlocking`이 컴파일된 진로를 설정하고 해정합니다.

**설정할 때 거부하는 경우:**
- 경합 진로가 이미 설정됨
- 진로 위 edge가 점유됨
- 필요한 전철기가 다른 진로에 반대로 쇄정됨

설정하면 전철기를 돌리고 쇄정하며, 진입 신호기가 진행을 현시합니다. 쇄정된 전철기는 손으로 돌릴 수 없습니다.

## CTC 배선도 (C5)

`rail::layoutSchematic`은 선로를 표시반용 배선도로 펼칩니다.
- **가로 위치:** 노선 기준의 이정입니다. 이정이 없는 edge는 이웃 edge에서 이어 구하고, 기준이 없으면 선로 주축을 따라 잰 거리입니다.
- **줄:** 긴 edge부터 놓습니다. 직진으로 이어지는 이웃(조건 없음 또는 상태 0)의 줄을 이어받고, 그 줄이 차 있으면 가까운 빈 줄로 갑니다. 분기기 갈래는 대각선으로 그립니다.

`--schematic out.svg`로 SVG를 씁니다(신호기·승강장 포함).

## 기존 노선과의 연결

**이름 (C4):**
- 노선 형식(`docs/route-format.md`)의 `"packages"`와 역의 `"address"`를 주면, HUD·CTC·무전의 역 이름을 패키지 언어 파일에서 가져옵니다.
- 언어는 `openTrainSim --lang en_us`로 고릅니다.
- `--georef`는 주소가 있는 역을 이름 대신 주소로 대조합니다.

**지선 역 (C4):**
- 노선 형식의 역에 `"line"`을 주면 그 선로의 역이 됩니다(`Route::branchStations`).
- 열차가 그 선로에 있을 때 다음 역, 정차, 출발을 판정하고 HUD에 보입니다. 승강장 모형은 아직 그리지 않습니다.

## 아직 하지 않은 것

- **게임 연결:** 게임은 세계의 한 경로와 그 옆 선로를 `Route`로 옮겨 달립니다([세계 달리기](#세계-달리기)). 세계 전체(경로 밖 선로, 여러 열차의 서로 다른 경로)를 달리려면 렌더링·열차 이동을 `RailSnapshot`으로 옮겨야 하며, 파티션 스트리밍과 함께 다룹니다(명세 §15 "연기"). 세계 파일로 접속할 때 `Hello::routeHash`는 이미 `infraHash`와 경로에서 만듭니다.
- **시나리오:** `add`(선로 추가), `lines`(노선 소속 변경), `names`(이름 키 변경)는 아직 컴파일하지 않습니다(오류로 알림).
