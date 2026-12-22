# 문서 목록

변경 이력은 [chagelog.md](chagelog.md), 진행 중인 계획은 [plan.md](plan.md)를 참조하세요.

## 쓰는 사람용: 기능과 파일 형식

| 문서 | 내용 |
|---|---|
| [route-format.md](route-format.md) | 자체 노선 형식(`*.route.json`): 선형, 역, 신호, 분기, 표시 이름, 지선 역 |
| [traffic.md](traffic.md) | 다른 열차(AI 열차, `*.traffic.json`), 운행 모드(`--service`: 운행시간표의 한 열차를 직접 운전) |
| [terrain.md](terrain.md) | 지형 생성(`*.terrain.json`) |
| [safety.md](safety.md) | 내장 열차방호장치(ATS, TVM430, ATP, `safety.json`) |
| [cab-api.md](cab-api.md) | 3D 운전실(`cab.json`) |
| [vvvf.md](vvvf.md) | VVVF 구동음 합성(`vvvf.json`) |
| [ctc.md](ctc.md) | 관제센터, 관제 지시, 걸어 다니기와 탑승 |
| [survey.md](survey.md) | GIS 측량으로 노선 만들기(`ots_survey`) |
| [osm-import.md](osm-import.md) | OSM에서 거시 선로망 패키지 만들기(`ots_osm_import`) |
| [world-compile.md](world-compile.md) | 콘텐츠 패키지 → 선로 그래프 컴파일, 캐시, 저장 호환, 경로 탐색, 연동, 배선도 |
| [world-export.md](world-export.md) | 측량한 노선 → 철도 세계 상세 패키지(`ots_world_export`) |
| [world-editor.md](world-editor.md) | 브라우저 세계 편집기(`ots_world_editor`): 역 구내 배선, 승강장, 신호기, 분기기 |
| [schema/](schema/README.md) | 콘텐츠 패키지 파일의 JSON 스키마 |

## 개발자용: 구조

| 문서 | 내용 |
|---|---|
| [architecture.md](architecture.md) | 코드 전체 구조(엔진, 시뮬레이션, 렌더링, 선로 모델, 콘텐츠, 멀티플레이, 무전, 검사 도구) |
| [ambience.md](ambience.md) | 공간 소리(바람, 비, 나뭇잎, 풀, 새, 풀벌레)와 노선 옆 `*.ambience.json`(숲·들판·도시·물가 구간) |
| [train-sound.md](train-sound.md) | 열차 폴더의 `opentrainsim.json`: 차량마다 주행음(이음매 소리)에 쓰는 하부 구조 값. 기관차·객차를 따로, 또는 전체를 같게 정함(openBVE는 읽지 않음) |
| [engine-kernel.md](engine-kernel.md) | PHX 런타임(OS형 엔진): 부트로더, OSAL, 커널, Executive, IPC, 진단(`phxctl`), 메모리(범용 힙·하드닝·메모리 디버거·프레임·객체·ECS·GPU 할당자)·GC, 통합 프로파일러, 창 시스템과 DWM, 이행 단계와 측정 |
| [railway-world-architecture-spec.md](railway-world-architecture-spec.md) | 철도 세계 구조 명세(결정 기록 D1–D30, 단계 정의, 구현 현황). 선로 모델에 관한 최종 기준 |
| [철도 세계 이전](<plans/[진행] 철도 세계 이전.md>) | 철도 세계 이전 계획과 단계별 진행 상황 |
| [signals.md](signals.md) | 한국 철도 신호와 월드 구현 대조(설계 조사 자료) |
| [../engine/README.md](../engine/README.md) | phx 엔진 |

## 위키

`docs/`의 마크다운을 MkDocs(Material 테마)로 HTML로 만들어 GitHub Pages(<https://jwyoon1220.github.io/openTrainSim/>)에 올립니다. `master`에 푸시하면 `.github/workflows/pages.yml`이 자동으로 배포합니다. 문서는 마크다운만 고치면 됩니다.

- **내 컴퓨터에서 보기:** `pip install -r tools/DocsRequirements.txt` 뒤 저장소 맨 위에서 `mkdocs serve`를 실행하고 <http://127.0.0.1:8000/openTrainSim/>을 엽니다.
- **새 문서:** `docs/`에 넣고 `mkdocs.yml`의 `nav`와 위 표에 추가합니다. 메뉴에 없는 문서나 깨진 링크가 있으면 배포가 실패합니다. `docs/plans/`의 계획은 파일 이름의 상태에 따라 메뉴에 자동으로 들어갑니다.
- **처음 한 번:** 저장소 Settings → Pages → Source를 "GitHub Actions"로 정합니다.
