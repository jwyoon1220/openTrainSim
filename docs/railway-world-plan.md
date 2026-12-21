# 철도 세계 이전 계획

> 단계 정의: `docs/railway-world-architecture-spec.md` §15. 구현 현황 상세: 같은 문서 §18.
> 이 문서의 "선로망"은 철도 선로 그래프입니다(멀티플레이 통신과 무관).

## 한눈에

| 트랙 | 상태 | 요약 |
|---|---|---|
| A 기존 노선을 선로 그래프 위로 | 완료 | 위상·열차 좌표·경로 투영, A7 독립 형상·좌표(기존 노선 범위) |
| B 콘텐츠 패키지 기반 | 완료(B6 데이터 제외) | 주소, 패키지, 거시 선로망, 현지화, ZIP, OSM 가져오기 도구 |
| C 세계 컴파일 | 완료(라이브러리·검사 도구) | 컴파일러, 거시–미시 검증, 캐시·저장, LRS·이름, 경로 탐색·연동·배선도 |
| D 세계 주행 | 완료(D1–D7) | 세계의 경로와 옆 선로를 게임에서 달리기, 지형·멀티플레이 연결. 세계 전체는 파티션 스트리밍과 함께 |

## 트랙 A — 완료

| 단계 | 상태 | 내용 |
|---|---|---|
| A0 | 완료 | `ots_check --graph` 회귀 기록, 시험선 `examples/routes/GraphTest.route.json`(건넘선·지선·삼각선·루프선) |
| A1 | 완료 | `rail::Topology`(포트 + 천이 + AND 조건), `LegacyRouteAdapter`, `ots_check --rail-selftest` |
| A2 | 완료 | `TrainSim::positionAt` / `leadPosition`, 선로변 객체의 edge 위치 사본 |
| A3 | 완료 | 역·신호·보안장치·관제·AI·카메라·HUD가 edge에서 계산한 rail 0 거리(`routePosition`, `routeHeading`, `routeExtent`) 사용 |
| A4 | 완료 | 경로 투영: 보안장치·플러그인·HUD가 전철기 진로를 따라 지나가는 선로들의 신호를 봄, 지선 위 열차 충돌 판정 |
| A5 | 완료 | `rebase()` 제거, 열차 좌표가 끊기지 않음 |
| A6 | 완료 | 열차 상태 데이터그램에 선로 위치 확장 태그, 원격 열차가 지선·루프 위에서도 정확(프로토콜 v2 호환) |
| A7 | 완료(기존 노선 범위) | 아래 참조 |
| 기존 결함 | 수정 | 퇴화 edge(실제로 없는 전철기), 접속부 쇄정 거리 0, `clamp` 미정의 동작, Codex 리뷰 6건 |

**A7 독립 형상·좌표:**
- 기반: `rail::Frame`(WGS84·ECEF·ENU·엔진 축, 타원체 횡메르카토르), `rail::Alignment`(clothoid, 종곡선, D21). 새 형식 edge의 `Alignment`는 C1에서 연결.
- 지형 지도와 측량 도구가 같은 타원체 횡메르카토르를 씀. 기존 지형과의 차이는 옛 구형 근사의 오차 크기(선로 위 0.24 m)이고, 그만큼 더 정확해짐(기준점 하나인 지형: 3 km에서 1 mm 미만).
- `ots_check --georef`: 노선의 선로 그래프 형상 → 측지 좌표 → B6 시설과 대조(CI).
- 넘김: 렌더러 ECEF/파티션 ENU 계층은 파티션 스트리밍(연기)과 함께.

## 트랙 B — 완료(B6 데이터 제외)

시뮬레이션 코드와 독립이라 A와 나란히 진행했습니다.

| 단계 | 상태 | 내용 |
|---|---|---|
| B0 | 완료 | `docs/schema/*.schema.json`(편집기·문서용), 공식 검증은 C++ 로더(명세 D22) |
| B1 | 완료 | `src/content/`: 주소 파서, `DirSource`, 매니페스트, 의존 해석 (`--content-selftest`) |
| B2 | 완료 | `ots_check --macro`: 상세 선로 없이 시설·연결만으로 거시 선로망과 노선 검증 |
| B3 | 완료 | `--macro … --geojson 파일`로 거시 선로망을 GIS 도구에서 확인 |
| B4 | 완료 | `i18n::Catalog`(언어 파일, 대체 순서), `--macro --lang` |
| B5 | 완료 | `ZipSource`(tinyexr 동봉 miniz를 `ots_miniz`로 분리) + ZIP 보안 검사, `--pack` |
| B6 | 도구 완료 | 한국·북한·일본 거시 선로망 데이터: `ots_osm_import`(`docs/osm-import.md`), 견본 `examples/world/GyeongbuOSM`. 남은 것: 국가 규모 Overpass 추출로 `data/`에 생성(D23) |

## 트랙 C 세계 컴파일 — 완료 (`docs/world-compile.md`)

| 단계 | 상태 | 내용 |
|---|---|---|
| C1 | 완료 | `rail::Compiler`: 시설·구간 상세 파일 → `RailSnapshot`(위상, edge 형상 `Alignment`, 속성, 신호, 진로), 경계 포트 연결(§7.3), 대체 구현 선택·확장. 예제 `examples/world/ExampleWorld.world.json` |
| C2 | 완료 | 거시–미시 검증(연결 `confirmed`/`mismatch`/`unverified`), `MacroRoutingGraph`, 노선 `traversal` 검사 |
| C3 | 완료 | `.otscache`(결정적, 전 범위 검사), `infraHash`/`localeHash`/`assetHash`/입력 해시, 저장 데이터 + `migrations.json` |
| C4 | 완료 | 노선 LRS(상하선·방정식, 목록 역질의), 역 이름을 패키지 카탈로그에서(HUD·CTC·무전, `--lang`), 지선 역 정차 |
| C5 | 완료(라이브러리) | 경로 탐색(§7.4 호환성, 역전), 연동(진로·경합·쇄정), CTC 배선도 배치(SVG) |

검사: `ots_check --compile <세계>`, `--world-selftest`.

## 트랙 D 세계 주행 (`docs/world-compile.md` "세계 달리기")

| 단계 | 상태 | 내용 |
|---|---|---|
| D1 | 완료 | 세계 파일의 `drive`(출발·도착 선로 위치) → 경로 탐색 → 자체 노선 → `Route`. 선형, 속도 제한, 보안장치, 승강장(역), 신호가 세계에서 옴. `openTrainSim <세계.world.json>`, 메뉴, `ots_check --world-route`. rail 0과 컴파일된 선로 차이: 직선 9 mm, 곡선 0.4 m 이하(쌓이지 않음). 자체 노선의 곡률 결함 둘도 고침 |
| D2 | 완료 | 경로 옆 선로(측선, 루프 다른 쪽, 복선)를 측량 평행 선로·분기기·건넘선으로. 전철기를 바꿔 옆 선로로 들어감 |
| D3 | 완료 | 지형이 경로의 측지 좌표를 기준점으로 씀(`anchors` 불필요). 멀티플레이 `routeHash` = `infraHash` + 경로(패키지 위치와 무관), 서버도 세계 파일을 받음. 렌더러: 지구 곡률, 하늘 위치·시간대를 경로에서 |

| D4 | 완료 | 세계의 연동 진로를 CTC 진로 제어반에서 설정·해정: 경합 진로 거부, 전철기 전환·쇄정, 진입 신호 출발 허가 |

| D5 | 완료 | AI 열차의 대피·추월: `traffic.json`의 `sidings` 역(운행시간표는 `stations`의 `"siding": true`)에서 대피선으로 들어가 뒤 열차를 먼저 보냄. 예제 `examples/world/Overtake` |

| D6 | 완료 | 반대 방향 AI 열차와 단선 교행(구간 허가, 신호 정지), 스스로 대피(뒤의 빠른 열차, 본선 점유, 교행 대기), 세계의 역방향 신호. 예제 `Crossing.traffic.json` |

| D7 | 완료 | 지선(`lines`), 연동 진로 점유 검사, 교행역 수용량(교착 방지), 복선 하행선 운행, 시저스, 시나리오(속성·비활성화·형상), 지오이드 상수, 메소 시뮬레이션. 예제 `examples/world/DoubleTrack` |

## 트랙 E 세계 런타임 (`docs/world-compile.md` "세계 모드")

| 단계 | 상태 | 내용 |
|---|---|---|
| E1 | 완료 | 열차가 컴파일된 선로를 직접 따라감(`TrackFollower`, `WorldFollower`) |
| E2 | 완료 | 파티션 스트리밍 그리기(`WorldScene`), 세계 모드 진입(`--world-start`) |
| E3 | 완료 | 세계 신호·폐색·진로 진입 신호, HUD 다음 신호, `K` 전철기 |
| E4 | 완료 | AI 열차(경로, 단선 교행, 다른 길), `--world-traffic` |
| E5 | 완료 | 보안장치 지상 정보 완료(세계 신호·edge 최고 속도·신호 체계 구역 → ATS/TVM/ATP·플러그인). 세계 관제반 완료(`WorldControl`, `WorldBoard`: 배선도, 진로 설정·해정·자동 해정, 전철기 쇄정). 웹 관제반(`net/HTTPServer`, `ctc/CTCWeb`, 세계·노선 둘 다). 원격 열차 세계 위치(데이터그램 태그 2). 저장·불러오기(`WorldSave`, Ctrl+S/L, `--load`). 지형(`WorldTerrain`, 터널·라이닝·갱문 포함). 골격·형상 분리 캐시(`openCacheLazy`). |

남은 것(트랙 D): 시나리오의 추가·노선 소속·이름 키.

**연기:** 파티션 스트리밍(+ 세계 전체 주행).

## 결정 기록
명세 §17의 D21–D30에 정리했습니다(선형 길이, 패키지 JSON, 실제 데이터 출처, 파일 이름, OSM 예제, 지오이드, openBVE 꺾임, 상세 평면 좌표, 분기기 줄임과 진로, 지선 역).

## 남은 작은 문제
- 원격 열차의 운전실 방향(`heading`)은 보내지 않음(차량 표시 방향에만 영향).
- Windows CI 결과를 아직 확인하지 않음(워크플로에는 `--world-selftest`, `--compile` 등이 들어 있음).

## 회귀 확인 방법
선로 그래프나 열차 위치 코드를 바꾸기 전에 기록을 떠 두고, 바꾼 뒤 같은 빌드 환경에서 비교합니다.
- `ots_check --graph examples/routes/GraphTest.route.json examples/trains/test-emu 14 기록.txt`
- `ots_check --rail-selftest [노선...]`, `--net-selftest`, `--turnouts`, `--determinism`
- `ots_check --world-selftest`, `--compile examples/world/ExampleWorld.world.json --cache 디렉터리`, `--world-route examples/world/ExampleWorld.world.json`
- `ots_check --safety examples/routes/safety-test.route.json examples/trains/test-emu <obey|ack|ignore|redpass>`, `--traffic …`
