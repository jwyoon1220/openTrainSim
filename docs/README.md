# 문서 목록

## 쓰는 사람용: 기능과 파일 형식

| 문서 | 내용 |
|---|---|
| [route-format.md](route-format.md) | 자체 노선 형식(`*.route.json`): 선형, 역, 신호, 분기, 표시 이름, 지선 역 |
| [traffic.md](traffic.md) | 다른 열차(AI 열차, `*.traffic.json`) |
| [terrain.md](terrain.md) | 지형 생성(`*.terrain.json`) |
| [safety.md](safety.md) | 내장 열차방호장치(ATS, TVM430, ATP, `safety.json`) |
| [cab-api.md](cab-api.md) | 3D 운전실(`cab.json`) |
| [vvvf.md](vvvf.md) | VVVF 구동음 합성(`vvvf.json`) |
| [ctc.md](ctc.md) | 관제센터, 관제 지시, 걸어 다니기와 탑승 |
| [survey.md](survey.md) | GIS 측량으로 노선 만들기(`ots_survey`) |
| [osm-import.md](osm-import.md) | OSM에서 거시 선로망 패키지 만들기(`ots_osm_import`) |
| [world-compile.md](world-compile.md) | 콘텐츠 패키지 → 선로 그래프 컴파일, 캐시, 저장 호환, 경로 탐색, 연동, 배선도 |
| [schema/](schema/README.md) | 콘텐츠 패키지 파일의 JSON 스키마 |

## 개발자용: 구조

| 문서 | 내용 |
|---|---|
| [architecture.md](architecture.md) | 코드 전체 구조(엔진, 시뮬레이션, 렌더링, 선로 모델, 콘텐츠, 멀티플레이, 무전, 검사 도구) |
| [railway-world-architecture-spec.md](railway-world-architecture-spec.md) | 철도 세계 구조 명세(결정 기록 D1–D30, 단계 정의, 구현 현황). 선로 모델에 관한 최종 기준 |
| [railway-world-plan.md](railway-world-plan.md) | 철도 세계 이전 계획과 단계별 진행 상황 |
| [../engine/README.md](../engine/README.md) | phx 엔진 |
