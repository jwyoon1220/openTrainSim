# GIS 측량으로 노선 만들기 (ots_survey)

실제 철도 노선을 공개 지도 자료로 측량해서 자체 노선 형식(`*.route.json`)과 지형(`*.terrain.json`)으로 바꾸는 도구입니다. 선로 중심선, 승강장, 역 위치는 [OpenStreetMap](https://www.openstreetmap.org)에서, 표고는 [Terrain Tiles](https://registry.opendata.aws/terrain-tiles/)(DEM)에서 가져옵니다. 도구는 C++(`tools/Survey.cpp`)이고, 설정은 JSON입니다.

```
cmake --build build --target ots_survey
./build/ots_survey examples/routes/gyeongbu-sema-hwaseo/survey.json
./build/openTrainSim examples/routes/gyeongbu-sema-hwaseo/gyeongbu-sema-hwaseo.route.json --train <열차 폴더>
```

DEM 타일은 처음 실행할 때 `curl`로 받아 캐시합니다(`docs/terrain.md`와 같은 캐시).

## 예제: 경부선 세마 ~ 화서

`examples/routes/gyeongbu-sema-hwaseo/`

| 파일 | 내용 |
|---|---|
| `survey.json` | 측량 설정(어느 OSM way가 어느 선로인지, 역, 시각표) |
| `osm.json` | OSM 자료(Overpass 발췌, ODbL) |
| `gyeongbu-sema-hwaseo.route.json` | 만들어진 노선(12.7 km, 세마·병점·세류·수원·화서 5개 역) |
| `gyeongbu-sema-hwaseo.terrain.json` | 만들어진 지형 설정(500 m마다 위치·표고 기준점) |

구간은 수도권 1호선이 달리는 **4선**(복복선)입니다. 기준선(레일 0)은 모든 역에서 승강장이 붙는 완행 상행선이고, 급행 상행·급행 하행·완행 하행이 옆 선로(`tracks[].profile`)로 들어갑니다. 수원역 구내에서는 승강장선으로 갈라져 선로가 최대 65 m까지 벌어집니다. 건넘선, 측선, 기지선은 아직 넣지 않았습니다(아래 한계).

## 처리 순서

1. **선로 연결.** `survey.json`에 적은 OSM way 목록을 끝에서 끝으로 이어 하나의 중심선으로 만듭니다(남→북). 좌표는 기준선 범위의 가운데를 원점으로 하는 WGS84 횡메르카토르(`rail::TransverseMercator`, Krüger 급수)로 평면에 옮깁니다. 이 평면은 측량 안에서만 쓰고, 지도 위치는 지형 설정의 기준점(위도·경도)으로 내보냅니다.
2. **평면 선형.** 기준선을 5 m 간격으로 다시 찍고, 앞뒤 ±90 m 현의 방위각을 구해 구간선형으로 맞춥니다(동적계획법). 구간 하나가 직선 또는 원곡선이고, 곡선 반경을 반올림해 `curves[]`로 냅니다. 곡선이 끝날 때의 방위는 뒤따르는 직선의 평균 방위에 맞춰, 12 km 동안 오차가 쌓이지 않게 합니다.
3. **완화곡선.** 곡선과 직선 사이는 설계기준(KR C-14020 3.5)의 길이로 완화곡선을 넣습니다. 경계에 중심을 두므로 방위 계산은 그대로입니다. 원곡선이 구간의 절반 아래로 줄지 않게 길이를 제한합니다.
4. **맞춤 품질.** 만든 선형을 다시 적분해서 측량한 중심선과의 거리(평균·최대)를 로그로 알려 줍니다. 경부선 세마~화서는 평균 3.3 m, 최대 11 m입니다.
5. **나머지 선로.** 기준선 25 m마다 법선 방향으로 다른 선로까지의 옆 거리를 재고, 중앙값·이동평균으로 OSM 손선 잡음(약 ±1 m)을 줄입니다. 인접 선로 간격은 설계 최소값(4.0 m, 정거장 근처 4.3 m)에 여유를 둔 값 이상으로 하고, 점을 단순화해(오차 4 cm 이내) `profile`로 냅니다.
6. **승강장.** 역마다 승강장 way의 꼭짓점을 기준선에 투영해서 측(좌/우), 길이, 폭, 연단 거리를 구하고 `stations[]`를 만듭니다. `at`(열차 앞이 서는 자리)은 승강장 북단 − 10 m입니다.
7. **표고와 구배.** 기준선 25 m마다 DEM 지반고를 읽고, 1 km 중앙값과 500 m 평균으로 레일 높이를 추정합니다. 승강장은 기준에 맞게 평탄하게(앞뒤 100 m) 하고 600 m에 걸쳐 지형에 잇습니다. 그 위에 구배를 구간선형으로 맞춥니다(최대 10‰, 구배가 급하면 벌점, 승강장은 구간을 끊음). 종곡선과 완화곡선이 겹치면 구배 변화점을 옮깁니다.
8. **속도 제한과 교량.** 기준선 way의 `maxspeed`로 `speedLimits`를 만듭니다. OSM이 `bridge=yes`로 표시한 구간은 지형 `zones`의 `bridge`(골짜기를 그대로 둠)로 넣되, **레일이 실제 지반고보다 1.5 m 이상 높은 곳만** 남깁니다. `bridge` 구간은 지형이 노반을 깎지 않으므로, 지반고가 레일에 닿는 곳(고가 옆 언덕, 도로 둑)을 넣으면 땅이 선로를 덮습니다. 경부선 예제에서는 OSM 교량 6곳이 모두 그랬고(지반고가 레일보다 최대 7.3 m 높음), 3곳만 남았습니다.
9. **지형.** 기준선 500 m마다 실제 위도·경도와 레일 표고를 기준점으로 적습니다. 지형 모듈이 기준점 사이를 닮음변환으로 이어서 노선을 지도에 맞춥니다(경부선 예제는 구간마다 축척 1.001~1.002, 회전 43°로 일정합니다).

## 예제: 경부선 병점 ~ 서울

`examples/routes/gyeongbu-byeongjeom-seoul/` — 49.2 km, 기준선은 **급행 상행**(무궁화·새마을이 달리는 선)이고 지상 서울역 11번선에서 끝납니다.

- 선로: 급행 상·하행, 완행 상·하행, 경인 상·하행(구로~노량진) 6선. 완행선은 금정~금천구청에서 급행선 양쪽에 있고, 영등포~노량진에서 급행선을 넘어 반대쪽으로 갑니다(실제는 입체교차, 여기서는 평면).
- 건넘선 49개(OSM `service=crossover`)가 분기기로 들어가 전철기 102개가 됩니다. 시저스 크로스오버도 알아봅니다.
- 승강장: 정차역(수원·안양·영등포·서울)은 기준선 승강장, 나머지 20개 역은 OSM 승강장을 가장 가까운 선로 옆에 그립니다(완행역, 섬식 승강장 포함, 74개).
- 시각표: 무궁화 정차 패턴(수원 → 안양 → 영등포 → 서울). 열차는 수원에서 출발합니다(병점에는 급행선 승강장이 없음).

```
./build/ots_survey examples/routes/gyeongbu-byeongjeom-seoul/survey.json
./build/openTrainSim examples/routes/gyeongbu-byeongjeom-seoul/gyeongbu-byeongjeom-seoul.route.json --train <열차 폴더>
```

## 설정 (survey.json)

| 키 | 뜻 |
|---|---|
| `name` | 노선 이름 |
| `osm` | OSM 자료 파일(JSON) |
| `output` | 만들 파일의 이름(`<output>.route.json`, `<output>.terrain.json`) |
| `lineSpeed` | 선로 속도(km/h): 캔트·완화곡선 계산과 `designSpeed` |
| `reference.ways` | 기준선(레일 0)을 이루는 OSM way ID. 순서와 방향은 상관없고 하나로 이어져야 합니다 |
| `tracks[]` | 옆 선로: `name`, `ways` |
| `stations[]` | `name`, `platforms`(기준선에 붙은 승강장 way ID), `terminal`, `stop`(`false`: 승강장은 그리되 통과). `platforms`가 비면 OSM 역 노드 위치의 통과역이 됩니다 |
| `crossovers` | `false`면 건넘선을 넣지 않습니다(기본 `true`) |
| `crossoverNumber` | 건넘선 번수(기본 12). OSM 건넘선은 실제 분기기보다 짧게 그려지는 일이 많아 길이로 추정하지 않고, 이 번수의 건넘선을 OSM 건넘선 가운데에 놓습니다 |
| `startMargin` / `endMargin` | 첫 승강장 남단 앞 / 마지막 승강장 북단 뒤 여유(m) |
| `timetable` | `start`, `averageKmh`, `dwellSeconds`: 시각표는 합성입니다 |
| `alignment` | `window`(방위각 현 반폭, m), `penalty`(구간 수 벌점), `minStraightRadius`(이보다 완만하면 직선) |
| `dem` | `zoom`(타일 확대 수준), `width`(지형 반폭, m) |

## OSM 자료 받기

Overpass API(예: `https://maps.mail.ru/osm/tools/overpass/api/interpreter`)에 아래 질의 세 개를 보내 나온 `elements`를 합칩니다. 범위는 노선을 감싸는 상자입니다.

```
[out:json][timeout:90];way["railway"~"^(rail|abandoned|disused|construction)$"](37.170,126.965,37.305,127.065);out geom tags;
[out:json][timeout:90];(way["railway"="platform"](…);way["public_transport"="platform"]["train"="yes"](…);way["railway"="platform_edge"](…););out geom tags;
[out:json][timeout:60];node["railway"="station"]["name"~"^(세마|병점|세류|수원|화서)$"](…);out body;
```

OSM의 철도는 선로마다 way가 이어져 있고 `name=경부선`, `maxspeed`, `bridge` 태그가 있습니다. 한 선로의 way ID를 찾으려면 Overpass 터보나 OSM 웹의 "쿼리 기능"으로 선로를 눌러 보세요. 같은 선로가 한 줄로 이어지는지(끝이 두 곳만 남는지)는 도구가 확인하고, 아니면 오류로 알려 줍니다.

## 정확도와 한계

- **평면 선형**: OSM 중심선은 사람이 그린 선이라 ±1~2 m 오차가 있고, 곡선 반경과 완화곡선 길이는 거기서 추정한 값입니다. 실제 선로 대장의 값이 아닙니다.
- **구배**: DEM 지반고를 평활화한 근사입니다. 지반고는 제방과 땅깎기를 담지 못하므로 실제 종단면도와 다릅니다. 승강장은 설계기준에 맞게 평탄하게 둡니다.
- **시각표**: 합성입니다(평균 속도와 정차 시간).
- **승강장**: 기준선 쪽 승강장만 만듭니다. 섬식 승강장은 한쪽 면만 기준선에 붙습니다. 옆 선로의 승강장은 없습니다.
- **건넘선:** OSM `service=crossover` way의 양 끝이 측량한 두 선로(1.5 m 안) 위에 있으면 분기기(`turnouts[]`, `crossover` / `scissors`)가 됩니다. 이름은 OSM 전철기 노드의 번호(`railway:switch:ref`, `ref`)입니다. 다음 건넘선은 빠집니다: 측량하지 않은 선로(측선·기지선)로 가는 것, 선로가 벌어지는 곳이라 끝이 선로에 10 cm 안으로 닿지 않는 것, 다른 분기기와 전철기 자리가 겹치는 것.
- **구내선·측선의 분기:** `tracks[]`의 선로가 다른 측량 선로 위에서 시작하거나 끝나면(OSM 좌표 1.5 m 안) 그 자리에 편개 분기기(대향 / 배향 합류)를 둡니다. 번수는 승강장선 10번, 그 밖은 `yardTurnoutNumber`(기본 8). 선로는 분기선 끝부터 시작합니다.
- **구내 선로:** 병점~서울 예제에는 서울 승강장선 12, 수원 9, 구로 4, 영등포 9, 용산 11개가 들어 있습니다(분기 29, 건넘선 58, 신호 폐색 389).
- **다른 선로의 승강장:** 노선 최상위 `platforms[]`(`from`, `to`, `track` 오프셋, `side`, `width`)로 그립니다. 정차는 기준선 역에서만 됩니다.
- **신호:** OSM에 한국 신호기 노드가 없어서, 자동폐색(800 m)과 정차역 출발신호를 규칙으로 놓습니다. 신호와 폐색은 기준선에만 있습니다.
- **수원역 구내**: 승강장선으로 갈라지는 4선만 있고, 구내 측선과 선로 배선은 없습니다.
- **교량과 터널**: 교량 구간은 골짜기를 그대로 둘 뿐 교량 구조물은 그리지 않습니다. 레일 높이가 지반고 평활화값이라 OSM 교량 대부분은 `bridge`로 쓰지 않고 지형이 깎게 둡니다(실제 고가 아래 골짜기는 메워집니다). 이 구간에는 터널이 없습니다.
- 설계기준 검사(`design rule:` 경고)가 생성한 노선에 대해 돌아갑니다. 실제 선형이므로 일부 경고는 현실의 상황일 수 있습니다.

## 출처와 라이선스

선로 중심선, 승강장, 역 위치는 © OpenStreetMap contributors이고 [Open Database License(ODbL)](https://opendatacommons.org/licenses/odbl/)입니다. `osm.json`과 그것에서 만든 노선 파일은 이 라이선스(출처 표시, 동일 조건 변경 허락)를 따릅니다. 표고는 AWS Open Data [Terrain Tiles](https://registry.opendata.aws/terrain-tiles/)입니다(`docs/terrain.md`).
