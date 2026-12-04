# OSM 가져오기 (`ots_osm_import`)

OpenStreetMap 추출 자료로 거시 선로망 패키지(`macro.json`, `lines.json`)를 만듭니다. 명세 D23(`docs/railway-world-architecture-spec.md` §17)의 B6 도구입니다.

```
./build/ots_osm_import <osm.json>... --out <디렉터리> --country <국가> --ns <namespace> --package <이름>
                       [--version 0.1.0] [--railways rail,narrow_gauge] [--service] [--snap 200] [--merge 500]
                       [--locale ko_kr] [--previous <디렉터리>] [--fresh]
```

예: 저장소의 병점–서울 추출로 견본 `examples/world/GyeongbuOSM`을 다시 만들고 검사하기

```
./build/ots_osm_import examples/routes/gyeongbu-byeongjeom-seoul/osm.json --out examples/world/GyeongbuOSM \
    --country kr --ns national --package gyeongbu_osm
./build/ots_check --macro examples/world/GyeongbuOSM --geojson gyeongbu.geojson
```

## 입력
Overpass API의 JSON 출력입니다. 여러 파일을 주면 합칩니다. way에는 `nodes`(노드 번호)와 `geometry`(`out geom`)가 있거나, 노드 좌표가 같은 파일에 있어야 합니다. 노드 번호가 없으면 좌표(1e-7°)로 선로를 잇습니다.

다음 Overpass 질의로 영역 하나를 받을 수 있습니다(`{{bbox}}` 자리에 영역).

```
[out:json][timeout:600];
( way["railway"~"^(rail|narrow_gauge|subway|light_rail)$"]({{bbox}});
  node["railway"~"^(station|halt|junction|yard)$"]({{bbox}});
  relation["route"="railway"]({{bbox}}); );
out geom;
```

국가 규모 결과는 `data/`에 둡니다(커밋하지 않음). 저장소에는 작은 견본만 둡니다.

## 만드는 방법
1. **선로:** `railway`가 `--railways`(기본 `rail,narrow_gauge`)인 way입니다. `service=yard|siding|spur`는 `--service`를 줄 때만 넣습니다. 건넘선은 늘 넣습니다.
2. **시설:** `railway=station|halt`(→ `station`), `junction`, `yard` 노드입니다. 면(way)이면 중심점을 씁니다.
   - 포함한 선로가 `--snap` m 안에 없으면 뺍니다.
   - 빠진 철도 체계(지하철, 노면전차 등)의 선로가 포함한 선로보다 20 m 넘게 가까우면 그 체계의 역으로 보고 뺍니다. 그래야 본선 옆 지하철역이 본선 시설이 되지 않습니다.
   - 이름(`name`)과 종류가 같고 `--merge` m 안에 있는 노드는 하나로 합칩니다. OSM은 한 역을 운영자·노선마다 다른 노드로 적는 일이 많습니다. 위치는 노드들의 평균입니다.
   - 시설은 가장 가까운 선로에서 40 m 안(그리고 `--snap` 안)의 모든 선로에 붙습니다.
   - `accuracyM`은 이 위치에서 붙은 선로 점까지의 최대 거리 + 10 m입니다. 연결 길이는 선로 위 점 사이에서 재므로, 검증(연결 길이 ≥ 측지 거리 − 오차)이 이 값을 씁니다.
3. **연결:** 각 시설에서 선로를 따라 최단 거리로 퍼져, 다른 시설을 지나지 않고 닿는 시설과 잇습니다. `lengthM`은 그 선로 거리(WGS84 측지 거리의 합)입니다.
   - 넓은 역은 가까운 선로에만 붙으므로, 먼 선로로 역을 지나가는 연결이 생길 수 있습니다. a–b가 a–c, c–b와 길이가 거의 같으면(합이 1.01 × a–b + 2 × c의 `accuracyM` 이하) a–b를 뺍니다. 긴 것부터 뺍니다.
   - c에 서지 않는 우회선은 a–c나 c–b 중 하나가 없으므로 남습니다.
   - 연결은 "알려진 연결"입니다. 열차가 다닐 수 있다는 뜻은 아닙니다(명세 §7.1).
4. **노선:**
   - `route=railway` relation이 있으면 그것을 씁니다. 없으면 선로 way의 `name`을 씁니다. `안산선;수인선`처럼 여러 이름이면 각 노선에 넣습니다.
   - 연결 경로의 절반 이상이 그 노선의 선로이면 그 연결은 노선에 속합니다. 노선의 시설 목록은 그 연결들 중 가장 긴 사슬입니다.
   - 종류: 선로의 `usage=branch`가 `main`보다 많으면 `branch`입니다. 지선의 부모는 지선 끝 시설에서 만나는 본선입니다.
   - 두 노선이 같은 시설을 지나면 양쪽에 `connections`를 적습니다.
5. **이름:**
   - 주소 이름은 `name:en`을 소문자 ASCII로 바꾼 것입니다. 없으면 `name:ko-Latn`, 그것도 없으면 `n<OSM 노드 번호>`입니다.
   - 겹치면 `_2`, `_3`을 붙입니다.
   - 표시 이름은 `lang/<--locale>.json`(`name:<언어>` 또는 `name`)과 `lang/en_us.json`(`name:en`)에 적습니다.

## 정체성과 다시 가져오기
명세 §4.2에 따라 OSM ID로 정체성을 만들지 않습니다.
- 새 자원에는 무작위 UUID(v4)와 이름을 줍니다.
- `provenance.json`에 자원마다 출처를 적습니다.
  - 시설: OSM 노드 목록
  - 연결: 양 끝 시설의 첫 노드
  - 노선: relation 번호, 또는 `way-name/<이름>`
- 다시 가져올 때는 출력 디렉터리의 `provenance.json`(그리고 `--previous`로 준 패키지의 것)에서 같은 출처의 이름과 UUID를 다시 씁니다.
  - 출처가 정확히 같지 않아도 노드 하나가 겹치면 같은 시설로 봅니다. 역에 노드가 늘거나 줄어도 이름이 유지됩니다.
- `--fresh`는 출력 디렉터리의 대응표를 무시합니다.
- 같은 입력과 같은 대응표면 출력이 바이트 단위로 같습니다. CI가 견본을 다시 만들어 비교합니다.

## 출력의 한계
- 모든 시설과 연결은 `"verification": "unverified"`입니다.
- `existence`는 태그로 정합니다(`construction` → `under_construction`, `proposed` → `planned`, 나머지 `existing`).
- 높이는 알 수 없어 0입니다(타원체고). 거시 선로망 검증은 높이를 쓰지 않습니다.
- `traversal`(상세 선로 edge 목록)과 포트는 만들지 않습니다. 상세 선로는 `ots_world_export`가 만듭니다(`docs/world-export.md`).
- `--reference <노선>=<기준>`이면 그 노선이 거리정 기준(km)을 선언합니다(`lines.json`의 `references`). 상세 패키지의 `references.json`이 그 기준을 씁니다.
- 노선이 갈라지면(지선을 같은 이름으로 적은 경우) 가장 긴 사슬만 노선 목록에 들어갑니다. 나머지 연결은 `macro.json`에 남습니다.

## 라이선스
OpenStreetMap 자료는 © OpenStreetMap contributors, ODbL 1.0입니다. 만든 파일은 모두 첫 줄에 이 고지를 적습니다. 배포하려면 ODbL을 따라야 합니다(`THIRD_PARTY_NOTICES.md`).
