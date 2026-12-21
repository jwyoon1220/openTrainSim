# openTrainSim 철도 세계 구조 명세 v1.1

> 이 문서의 "선로망"은 철도 선로 그래프를 뜻하며 멀티플레이 통신(`src/net/`)과 관계없습니다.
> 1차·2차 구조 검토와 그 검토 의견을 정리한 결과입니다(검토 문서는 이 명세로 대체되어 삭제했습니다).
> 범위 제외: 게임 내 명령 체계.
> v1.1(2026-12-03): Claude·Codex 기술 검증 토론(`tools/DebateArena/DebateRecords/`) 합의를 반영했습니다. 바뀐 곳은 §1의 D8·D13·D16·D17·D20, §3.5, §4.3, §5.5, §7.1, §7.2, §7.3, §8.3, §15, §17, §18입니다.

용어: **확정**은 구현 기준이며 바꾸려면 이 문서를 개정합니다. **잠정**은 첫 구현으로 검증한 뒤 확정합니다. **미정**은 결정이 아직 없습니다.

---

## 1. 결정 요약

| # | 항목 | 결정 | 상태 |
|---|---|---|---|
| D1 | 거시/미시 분리 | `MacroNetwork`(저작) · `MicroGraph`(저작→컴파일, 이동의 유일한 권위) · `MacroRoutingGraph`(파생) | 확정 |
| D2 | 주소 | `<country>.<namespace>.<type>.<name>[:<subtype>.<subname>][@<offset>]` | 확정 |
| D3 | namespace | 발행 영역. `national`은 공식 기준 데이터 예약어 | 확정 |
| D4 | country | 불변 등록 영역. 현재 관할이 아님 | 확정 |
| D5 | 같은 시설의 대체 구현 | 시설 주소는 하나, 상세 구현 패키지는 세계 설정에서 하나만 선택(§5.4) | 확정 |
| D6 | UUID | **저작 단계에서만** 부여. 런타임·저장 시점 부여 금지(§4) | 확정 |
| D7 | 미시 객체 영속 키 | `(부모 UUID, subtype, subname)`. 개별 UUID는 선택 | 확정 |
| D8 | 런타임 핸들 | 새 코드에만 타입 핸들(`u32`). `Train`·`World` 전환과 `worldRevision`·pinning은 연기(§4.3) | 확정 |
| D9 | 저작 파일 | 구성 요소별 분리 유지. 무결성은 컴파일러가 검증(§5.2) | 확정 |
| D10 | 노선 접속 | `connections[]`(노선 + 접속 시설). `connects`는 파생 | 확정 |
| D11 | 확장자 | 배포 `.otspkg`(ZIP, 종류는 매니페스트), 캐시 `.otscache` | 확정 |
| D12 | 해시 분리 | 기반시설 / 현지화 / 에셋 해시 분리(§6.4) | 확정 |
| D13 | 천이 표현 | 포트 기준 천이 테이블 + AND 조건 목록. 인라인 마스크는 동등성이 증명된 최적화로만(§7.2) | 확정 |
| D14 | 좌표 축 | ENU → 엔진 `(x, y, z) = (E, U, N)`. 물리적으로 올바르며 행렬식 −1은 정상(§8) | 확정 |
| D15 | 구현 순서 | 트랙 A(시뮬레이션) · 트랙 B(콘텐츠) 병행(§11) | 확정 |
| D16 | ZIP 해제 | 이미 빌드되는 tinyexr 동봉 miniz를 `ots_miniz` 타깃으로 분리해 재사용(새 의존성 없음) | 확정 |
| D17 | 지오이드 | 상수 근사 또는 모델을 명시. 상수 근사는 필드 5개 필수, datum 혼합은 거부. 모델 후보 EGM2008, 권한 미확인 데이터는 저장소 제외(§8.3) | 확정 |
| D18 | 무신호 구간 | 기본 운행 불가. 시나리오가 명시적으로 허용 | 확정 |
| D19 | 메소 시뮬레이션·파티션 스트리밍 | 연기 | 확정 |
| D20 | 통신 프로토콜 v2 지원 종료 | 불필요: A6의 선로 위치는 열차 상태 데이터그램의 확장 태그로 실어 v2와 호환(§18 A6) | 확정 |

---

## 2. 개념 구분 (확정)

| 개념 | 정의 | 혼동 금지 |
|---|---|---|
| 물리 위상 (`MicroGraph`) | 선로 node / edge / 천이 | 노선, 시설 |
| 거시 선로망 (`MacroNetwork`) | 시설과 시설 간 연결의 저작 데이터 | 이동 가능성 |
| 거시 경로 그래프 (`MacroRoutingGraph`) | 미시에서 파생한 포트 간 요약 | 저작 데이터 |
| 노선 (`Line`) | 소속 시설, 접속, 물리 경로, LRS를 가진 논리 자원 | 그래프, 주소 부모 |
| 시설 (`Facility`) | 역, 조차장, 분기점 등 | 파티션, 패키지 |
| 주소 | 사람이 읽는 논리 이름 | 파일 경로, 표시 이름 |
| UUID | 주소 변경과 무관한 정체성 | 주소 |
| 런타임 핸들 | 컴파일된 세계 안의 배열 인덱스 | 영속 식별 |
| 패키지 | 배포 단위 | 시설, 노선, 파티션, 지리 타일 |
| 파티션 | 런타임 로딩 단위 | 패키지, 시설 |
| 좌표 프레임 | ECEF / ENU / legacy 평면 | 파티션 |
| 표시 이름 | 현지화 문자열 | 식별자 |
| 시나리오 | 컴파일 시 적용하는 변경 집합 | 런타임 상태 |

국경은 그래프 경계가 아니며, 거시 연결이 있다고 해서 미시 이동이 가능한 것도 아닙니다.

---

## 3. 주소 (확정)

### 3.1 문법
```abnf
address  = primary [ ":" detail ] [ "@" offset ]
primary  = country "." ns "." type "." name
detail   = subtype "." subname
country  = 2LOWER                         ; ISO 3166-1 alpha-2 소문자, 또는 xx(국가 무관), zz(가상)
ns       = ident
type     = ident
name     = ident
subtype  = ident
subname  = (LOWER / DIGIT) *62(LOWER / DIGIT / "_")
ident    = LOWER *62(LOWER / DIGIT / "_")
offset   = 1*DIGIT [ "." 1*3DIGIT ]       ; m, mm 단위까지
```
- 전체 길이 255자 이하. 대문자, 공백, 앞뒤 공백은 **거부**합니다(자동 변환 없음).
- `_`로 시작하는 이름은 내부 예약입니다.
- 현지화 변형 키는 `#variant`(§9)를 쓰며, 주소 문법에는 `#`이 없습니다.

### 3.2 type (닫힌 핵심 + 등록 확장)
핵심: `network line station yard junction signal_station signal_post depot terminal section operator control_area scenario frame standard package`
- 패키지가 `types.json`으로 추가 종류를 등록할 수 있지만, 엔진은 추가 종류를 일반 시설로만 다룹니다.
- 세부 subtype(닫힘): `node edge port switch signal block route platform stop balise limit track`
- 운행 계통(`service`)은 기반시설 주소에서 제외합니다. 시간표를 설계할 때 별도로 정합니다.

### 3.3 namespace
- `national`: openTrainSim 공식 기준 데이터 전용입니다.
- 제3자는 자기 발행 영역을 씁니다(`kr.hanrail.*`, `kr.community.*`). 등록 절차는 **미정**이지만 컴파일러는 같은 정규 주소의 중복 정의를 오류로 처리합니다.
- 도시철도, 산업선 같은 분류는 namespace가 아니라 속성입니다.

### 3.4 세부 객체
- 세부 객체는 항상 저작상 부모(시설 또는 구간)를 가집니다. 부모는 **소유**만 뜻하며 물리 범위를 제한하지 않습니다.
- 역 사이 선로의 부모는 `section` 자원입니다.

### 3.5 위치 참조 `@`
- 단위는 m, 기준은 edge 정방향(`from → to`)의 물리 호장이고 범위는 `[0, length]`입니다. 범위를 벗어나면 오류입니다.
- 정밀도는 정수 mm이고 최댓값은 `999999999.999`입니다. 정규 형식은 소수부 뒤쪽 0을 지우고, 소수부가 0이면 점도 지웁니다(`125.500` → `125.5`, `10.000` → `10`).
- 이정은 `@`로 쓰지 않고 `LinePosition`으로만 표현합니다.
- 방향은 별도 필드(`"dir": "forward" | "backward"`)로 둡니다.
- 위치 참조는 값이며 정체성이 아닙니다.

### 3.6 별칭
- 자원 정의의 `aliases[]`를 씁니다. 해석 순서는 별칭 → 정규 주소 → UUID입니다.
- 별칭이 다른 자원의 정규 주소와 겹치면 오류이고, 별칭 사용은 경고입니다.

### 3.7 선택자
- 필드 단위 `*`만 허용합니다(`kr.national.station.*`, `*.*.yard.*`, `kr.national.station.guro:signal.*`).
- 정렬된 주소 표의 범위 질의와 필드별 보조 색인으로 처리합니다. CIDR식 표기는 도입하지 않습니다.
- **노선 소속 질의는 선택자가 아니라** `Line` 소속 색인과 그 역색인(시설 → 노선)으로 합니다.

---

## 4. 식별과 핸들 (확정)

### 4.1 세 층
```text
저작      kr.national.station.guro:edge.e001
영속      (UUID(kr.national.station.guro), edge, e001)
런타임    EdgeHandle{1024}
```

### 4.2 UUID 정책
- UUID는 **저작 도구가 자원을 처음 만들 때** 생성해 패키지 파일에 기록합니다. 런타임, 컴파일러, 저장 시점에는 UUID를 만들지 않습니다. 그래야 원본 패키지가 불변으로 남고, 같은 입력에서 모든 참가자가 같은 결과를 얻습니다.
- 4필드 주소 자원은 UUID가 **필수**입니다. UUID가 없으면 컴파일 오류이고, 저작 도구에 채워 넣는 기능을 둡니다.
- 미시 객체는 `(부모 UUID, subtype, subname)`이 영속 키입니다. 분할이나 병합처럼 독립 정체성이 필요한 객체에는 저작자가 `uuid`를 명시할 수 있습니다(선택).
- 이름 변경, 분할, 병합은 `migrations.json`에 기록합니다: `{ "from": "edge.e001", "to": [{ "key": "edge.e001a", "range": [0, 120.0] }, { "key": "edge.e001b", "range": [120.0, 340.5], "offset": -120.0 }] }`
- OSM 같은 외부 ID로 정체성을 파생하지 않습니다. 가져오기 도구는 `provenance.json`(객체 → 출처 ID 목록)을 저장하고, 다시 가져올 때 이 대응표로 기존 이름을 재사용합니다.

### 4.3 런타임 핸들
- 컴파일된 세계 전역 `u32`이며 `0xFFFFFFFF`는 무효 값입니다.
- **상한 검사:** 종류별 개수가 `0xFFFFFFFE`를 넘으면 컴파일 오류입니다. 개수가 2²⁸을 넘으면 경고하며, 이것이 `{partition, local}` 핸들로 바꿀 검토 시점입니다.
- **위상 골격 상주:** node, edge, port, 천이는 모두 상주시킵니다. 형상, 선로변, 메시는 파티션 단위로 로드합니다.
- **A1 범위:** 새 타입 핸들과 legacy 대응표만 도입합니다. `Train`·`World`는 핸들로 옮기지 않습니다. 아래 미로드 접근, 오래된 핸들 검출, pinning은 후속 요구사항이며 파티션 로딩을 구현할 때 필수가 됩니다.
- **미로드 접근:** 형상이나 선로변 데이터를 조회하면 `Loaded | NotLoaded` 결과를 받습니다. 미로드 상태에서 값을 추정하지 않습니다. 열차의 경로 투영 범위는 고정(pin)되어 언로드되지 않습니다.
- **오래된 핸들:** 핸들을 들고 있는 런타임 객체는 `worldRevision`을 함께 저장합니다. 리비전이 다르면 영속 키로 다시 해석합니다. 세대 핸들은 동적 객체(열차, 진로 예약)에만 씁니다.
- 핸들 타입은 불투명 strong typedef로 두어 나중에 교체할 수 있게 합니다.

---

## 5. 콘텐츠 패키지

### 5.1 패키지 구조 (확정)
```text
<package>/                      (디렉터리 또는 .otspkg ZIP: 내용 동일)
├── manifest.json               필수
├── macro.json                  거시 시설·연결
├── lines.json                  노선
├── facilities/<name>/          시설 상세
├── sections/<name>/            구간 상세
├── connections.json            패키지 간 포트 연결
├── scenario.json               시나리오 패키지
├── migrations.json
├── provenance.json
├── types.json
├── lang/<locale>.json
└── assets/
```

### 5.2 시설·구간 상세 파일 (확정: 분리)
```text
facilities/guro/
├── facility.json      필수: 주소, UUID, 완성도, 프레임
├── ports.json         경계 포트
├── topology.json      node, edge, 천이
├── geometry.json      edge별 선형
├── signals.json
├── blocks.json
├── interlocking.json
├── platforms.json
├── attributes.json
├── references.json    LRS 대응
├── signs.json         표지, 절연구간
└── objects.json       노선의 모델 배치(assets/의 스크린도어·표시반·번호판 등)
```
- 선형과 신호·연동을 서로 다른 제작자가 맡을 수 있도록 구성 요소마다 파일을 나눕니다.
- 파일 간 참조는 같은 시설 안에서는 로컬 이름(`"e001"`), 밖으로는 전체 주소를 씁니다.
- **컴파일러 검증:** 정의되지 않은 참조, 중복 이름, 참조되지 않은 객체(경고), `geometry` 없는 `topology` edge, 범위를 벗어난 `@offset`.
- 파일이 없으면 그 구성 요소의 완성도는 `none`입니다(§10).
- 분리는 저작 형식에만 해당합니다. 캐시와 런타임은 컴파일된 통합 표를 씁니다.

### 5.3 매니페스트 (필수 필드 확정, 나머지 잠정)
```json
{
  "format": "ots-package",
  "formatVersion": 1,
  "id": "kr.national.package.guro_infra",
  "version": "1.0.0",
  "type": "infrastructure",
  "defaultLocale": "ko_kr",
  "provides": ["kr.national.station.guro"],
  "extends": [{ "resource": "kr.national.station.seoul", "components": ["platforms"] }],
  "implements": [],
  "requires": [{ "id": "kr.national.package.korea_macro", "version": ">=1.0.0 <2.0.0" }],
  "schema": { "topology": 1, "geometry": 1, "signals": 1 }
}
```
- `type`: `world | macro | infrastructure | signaling | terrain | scenery | localization | rolling_stock | scenario`
- `provides`: 이 패키지가 정의(소유)하는 자원입니다. 같은 자원을 두 패키지가 `provides`하면 오류입니다.
- `extends`: 다른 패키지가 소유한 자원에 **구성 요소 단위로** 추가합니다. 같은 자원의 같은 구성 요소를 두 패키지가 제공하면 오류입니다.
- `implements`: 대체 구현을 선언합니다(§5.4).
- 버전 제약은 `=`, `>=`, `<`만 씁니다.
- 의존 해석: Kahn 위상 정렬로 하며 순환은 오류입니다. 동률은 패키지 ID 사전순으로 깨서 결정적 순서를 보장합니다. 누락된 의존이 있으면 그 패키지와 그것에 의존하는 패키지를 모두 로드하지 않고 보고합니다(부분 로드 없음).

### 5.4 같은 시설의 대체 구현 (확정)
- 시설의 정규 주소(예: `kr.national.station.guro`)와 UUID는 하나이고, 거시 데이터를 소유한 패키지가 정의합니다.
- 상세 구현 패키지는 `"implements": [{ "resource": "kr.national.station.guro", "components": ["ports", "topology", "geometry", "signals", "blocks", "interlocking", "platforms"] }]`로 선언합니다.
- 세계 설정(`world.json`)이 시설마다 구현 하나를 고릅니다: `"select": { "kr.national.station.guro": "kr.hanrail.package.guro_detail" }`
- 선택이 없고 구현이 둘 이상이면 컴파일 오류입니다(조용한 우선순위 없음). 구현이 하나면 자동으로 선택됩니다.
- 대체 구현은 원 시설의 **경계 포트 이름 집합을 유지해야** 다른 패키지의 `connections.json`이 깨지지 않습니다. 컴파일러가 이를 검사합니다.
- 다른 발행자가 별개의 시설을 새로 만드는 경우(자기 namespace)는 대체 구현이 아니며, 물리 그래프에 함께 들어갑니다. 같은 장소에 두 시설이 겹치면 공간 중복 경고를 냅니다.

### 5.5 ZIP 보안 (확정)
- 엔트리 경로 정규화: 절대 경로, `..`, 드라이브 문자, 백슬래시, NUL이 있으면 거부합니다.
- 대소문자를 무시하고 비교해 같은 경로가 있으면 거부합니다(대소문자를 구분하지 않는 파일시스템 대비).
- 압축 폭탄 대비: 엔트리 해제 크기 512 MiB, 패키지 총 해제 4 GiB, 엔트리 65,535개, 압축률 200:1(해제 크기 1 MiB를 넘는 엔트리에만)을 상한으로 둡니다. 중앙 디렉터리 값을 믿지 않고, 읽을 때마다 실제 해제량이 그 엔트리가 선언한 크기를 넘지 않는지와 CRC를 검사합니다. 선언 크기의 합이 총 한도 안이므로 같은 파일을 여러 번 읽어도 한도에 걸리지 않습니다.
- 한 번에 메모리로 읽는 양에는 위 상한과 별도인 읽기 예산을 둡니다(호출자가 지정).
- miniz의 ZIP64·CRC 처리와 상한 검사는 B5에서 악성 입력으로 시험합니다.
- 압축 방식은 stored와 deflate만 허용합니다. 암호화 엔트리, 심볼릭 링크, 다중 디스크는 거부합니다.
- 해제는 메모리로 하거나 캐시 디렉터리에 합니다. 패키지 밖으로는 쓰지 않습니다.
- 패키지에서 실행 코드를 로드하지 않습니다(기존 원칙: 스크립트 런타임 없음).

### 5.6 콘텐츠 원본 추상화 (확정)
`content::Source`는 `list()`와 `read(path) → Bytes` 두 연산만 가지며, 구현은 `DirSource`, `ZipSource`, `BuiltinSource`입니다. 별도 VFS 프레임워크는 두지 않습니다. 시뮬레이션 틱 안에서는 호출하지 않습니다.

---

## 6. 컴파일과 캐시

### 6.1 파이프라인 (확정)
```text
Source → PackageSet(의존 해석) → AddressTable → rail::Compiler
   ├ Macro 검증              ├ Micro 위상·천이       ├ 형상
   ├ 경계 포트 연결·검증     ├ LRS                    ├ 시나리오 병합
   ├ 대체 구현 선택          └ MacroRoutingGraph 파생
→ .otscache → rail::RailSnapshot → rail::World
```
legacy 노선은 `LegacyRouteAdapter`가 "경계 포트 없는 단일 패키지"로 컴파일 입력을 만듭니다.

### 6.2 캐시 형식 (잠정)
```text
Header  { char magic[8] = "OTSCACHE"; u32 version; u32 endianTag = 0x01020304;
          u64 compilerHash; u64 infraHash; u32 sectionCount; u32 reserved; }
Section { u32 kind; u32 align; u64 offset; u64 size; u64 count; }[sectionCount]
Data    64바이트 정렬, 고정 폭 정수와 IEEE double, 포인터 없음, 문자열은 blob + u32 오프셋 표
```
- 로드할 때 모든 오프셋, 크기, 개수, 인덱스 범위를 검사합니다. 기존 `src/render/TextureCache.cpp`처럼 임시 파일에 쓴 뒤 rename합니다.
- 리틀엔디언만 지원하며, 엔디언이 다르면 다시 컴파일합니다.
- 런타임은 `std::span<const T>`로 접근합니다.

### 6.3 결정성 (확정)
같은 입력(패키지 내용, 선택, 시나리오, 컴파일러 버전)에서는 바이트 단위로 같은 캐시가 나와야 합니다. 해시 맵 순회 순서, 스레드 완료 순서, 시각, 경로 문자열에 결과가 의존하지 않게 합니다.

### 6.4 해시 분리 (확정)
| 해시 | 입력 | 쓰임 |
|---|---|---|
| `infraHash` | 위상, 형상, 신호, 속성, LRS, 시나리오, 대체 구현 선택 | 캐시 키, **멀티플레이 일치 조건**, 저장 호환 |
| `localeHash` | `lang/` 전체 | 표시 캐시만. 멀티플레이 일치 조건 아님 |
| `assetHash` | 모델, 텍스처, 소리 | 렌더 캐시. 멀티플레이에서는 경고만 |

현지화 패키지를 추가하거나 바꿔도 `infraHash`는 바뀌지 않습니다. 기존 `Hello::routeHash`(`src/net/Protocol.hpp`)는 세계 파일로 접속할 때 `infraHash` + `drive`(출발·도착·차량) + 변환기 버전의 해시입니다(D3).

---

## 7. 선로 그래프

### 7.1 거시 (확정)
- `macro.json`: 시설(`id`, `uuid`, `type`, `position{frame, lla}`, 속성)과 연결(`id`, `a`, `b`, 선택 `portA/portB`, 선택 `lengthM`, 선택 `detail`)
- **거시 단독 검증(미시 없이):** 정의되지 않은 시설 참조, 중복, 자기 루프, 좌표 범위, `lengthM < 측지 거리 − 허용오차` 위반(오류, 허용오차 = 1 m + 두 시설 좌표의 선언 오차 합), `lengthM > 측지 거리 × 3`(경고), 연결되지 않은 시설(경고), 국가 코드 형식.
- 미시가 있으면 `validation ∈ {unverified, confirmed, mismatch}`을 채웁니다.
- `MacroRoutingGraph`는 미시 경로가 있는 포트 쌍만 담습니다. 미시가 없는 구간의 경로는 **추정**으로 표시하며, 추정 경로로는 열차를 배치하거나 이동시키지 않습니다.

### 7.2 미시 천이 (확정)
```cpp
struct Port { EdgeHandle edge; EdgeEnd end; };          // 노드에 닿는 edge 끝
struct Transition {
    PortHandle from, to;                                 // 같은 노드의 진입 포트 → 진출 포트
    u32 firstCond; u32 condCount;                        // SwitchCond 범위 (모두 AND)
    u32 speedLimit;                                      // 속성 표 인덱스 (없으면 무효값)
};
struct SwitchCond { SwitchHandle sw; u8 state; };
```
- 노드마다 천이 목록을 둡니다. 진입 포트 하나와 현재 전철기 상태에서 **조건이 모두 맞는 천이가 정확히 하나**면 그 출구로 진행합니다. 활성 천이가 없으면 진행할 수 없고(차막이, 반대로 놓인 대향 분기), **둘 이상이면 컴파일 오류**입니다. 컴파일러는 전철기 상태 조합을 전수 검사해 이를 확인합니다.
- 조건의 전철기와 상태는 유효해야 하며, 한 천이 안에서 같은 전철기에 서로 다른 상태를 요구하면 오류입니다. 인덱스 폭은 `u32`이고 생성 전에 개수를 검사합니다.
- 일반 분기기는 천이 두 개(정위·반위 각각 조건 1개), 배향 진입은 조건 없는 천이 하나가 됩니다. 더블슬립 같은 경우만 조건이 둘 이상입니다.
- 인라인 비트마스크는 위 테이블과 동등하다고 증명된 노드에만 쓰는 최적화입니다. 기본 표현이 아닙니다.
- **legacy 대체 동작은 테이블에 넣지 않습니다.** 현재 `TrackNetwork::next`(`src/bve/TrackNetwork.cpp`)는 상태가 없으면 `initial`을, 범위를 벗어나면 마지막 선택지를 씁니다. legacy 어댑터는 `Simulation::switchPositions`를 새 `Topology::next`에 넘길 **때마다** 이 보정을 적용하는 변환 함수를 거칩니다. 생성 시 한 번 정규화하는 것으로는 부족합니다(상태가 계속 바뀜). 새 세계의 잘못된 상태에는 보정하지 않고 오류로 다룹니다.
- **루프 edge**(양 끝이 같은 노드): 현재 코드는 끝점을 구별하지 못하지만 결과는 결정적입니다. 어댑터는 legacy 결과와 포트 기준 결과를 둘 다 계산해 차이를 진단으로 보고합니다.
- 노드 병합(경계 포트 연결, 기존 `TrackJoin`)은 이름이 지정된 포트 쌍으로만 합니다. 좌표 근접으로는 연결하지 않습니다. 연결에 실패하면 오류입니다(legacy 어댑터만 기존 `looseJoins` 동작을 유지).

### 7.3 경계 포트 연결 검증 (확정, 허용오차 잠정)
수평 거리 0.05 m, 공통 수직 기준의 높이 차 0.05 m, 마주 보는 접선의 각도 차 0.1°(ECEF `double`과 명시된 지역 up으로 계산), 궤간 일치(다궤간 선언 시 공통 궤간 존재), 방향 짝을 검사합니다. 전철화나 신호 체계가 다르면 경고입니다.

### 7.4 경로 탐색 호환성 (확정)
경로 탐색 상태는 `(edge, 진행 방향)`이고, 아래 조건을 **탐색 중 edge 필터**로 적용합니다.
- 궤간: 차량 궤간 ∈ edge 궤간 집합
- 전철화: 동력 방식이 전기이면 edge 전철화 방식 ∈ 차량 대응 방식. 비전철 구간은 거부합니다(복합 동력 차량은 허용).
- 진행 방향: edge 속성 `allowedDirection`(양방향/정방향/역방향)
- 차량 한계, 축중: edge 한계 ≥ 차량 값(데이터가 없으면 경고 후 허용, 시나리오에서 엄격 모드 선택 가능)
- 신호 체계: 차량이 대응하지 않는 체계의 구간은 거부합니다(무신호 정책은 D18).
- 역전(스위치백)은 비용이 붙은 천이이며 차량이 양방향 운전 가능할 때만 허용합니다.

---

## 8. 좌표 (확정)

### 8.1 엔진 축 확인 [VERIFIED]
`src/render/Renderer.cpp:809-818` 기준:
- 투영 `proj[2][3] = 1`이므로 클립 w = +z_view입니다. 카메라는 view 공간 **+Z를 봅니다**.
- `proj[0][0] > 0`이므로 +X는 화면 오른쪽, `proj[1][1] = −fy`는 Vulkan의 y-아래 클립 공간 보정으로 +Y가 화면 위입니다.
- view 행렬 행이 `cam.X, cam.Y, cam.Z`입니다.
- `Renderer.cpp:365`는 openBVE 면을 시계 방향 앞면으로 처리합니다.

따라서 엔진 세계 축의 **물리적 의미는 X = 오른쪽, Y = 위, Z = 전방**입니다. 물리적으로 왼손 배치(DirectX/openBVE와 같음)이며, 계산상 외적은 표준 외적을 그대로 씁니다(`cross(Y, Z) = X`, `TrackNetwork.cpp`의 `side = cross(up, direction)`이 오른쪽을 주는 것과 일치).

(이전 검토에 있던 "그대로 대응하면 손잡이가 뒤집힌다"는 판단은 틀렸으므로 철회했습니다.)

### 8.2 ENU → 엔진
```text
x = E, y = U, z = N        행렬식 = −1
```
- 북쪽을 보고 서면 동쪽이 오른쪽입니다. 엔진도 +Z를 보면 +X가 오른쪽입니다. 따라서 이 대응은 **물리 방향을 보존**하며, 행렬식 −1은 오른손 배치(ENU)를 왼손 배치(엔진)로 옮기는 데 필요한 값입니다. 거울상은 생기지 않습니다.
- 주의할 점:
  - 이 변환을 쿼터니언으로 표현할 수 없습니다(det −1). `glm::dmat3`으로 적용합니다.
  - 방위각 부호: ENU에서 북→동(시계 방향 위에서 봄)은 엔진에서 +Z→+X 회전입니다. 측량 방위각을 엔진 heading으로 바꾸는 함수를 하나로 만들고 그 함수만 씁니다.
  - ENU 공간에서 외적으로 법선을 구한 뒤 변환하면 부호가 뒤집힙니다. 법선과 접선은 변환 **뒤에** 엔진 공간에서 계산합니다.
- 회귀 테스트: 측지 좌표 A(서쪽)→B(동쪽)로 가는 직선 선로를 북쪽을 보는 카메라로 그렸을 때, B가 화면 오른쪽에 있어야 합니다.

### 8.3 계층
ECEF(double, 권위) → 지역 앵커(한국: 대전조차장 부근, 측량점 미정) → 파티션 ENU → 카메라 상대 float(기존 `Renderer::origin_`).
- ENU는 ECEF의 강체 변환이라 그 자체는 정확합니다. 프레임 y축을 먼 지점의 연직으로 쓰면 오차가 생깁니다(10 km에서 기울기 약 0.09°, 수평면 이탈 약 7.8 m). **구배, 캔트, 중력은 edge의 지역 up 벡터로 계산합니다.**
- legacy 노선은 "평면 로컬 프레임"입니다. 지형 앵커(`TerrainSettings::anchors`)가 있을 때만 근사 변환을 등록합니다.
- 좌표 원점과 지오이드고는 별개 개념입니다. 원점은 프레임 위치이고, 지오이드고는 수직 기준 변환입니다.
- 수직: ECEF는 타원체고, DEM은 정표고입니다. 두 기준을 섞는 결합은 변환이 명시되지 않으면 거부합니다.
  - 상수 근사는 `verticalDatum`, `geoidHeightM`, `geoidSource`, `validRadiusM`, `maxErrorM`과 원점을 모두 적어야 하며, `validRadiusM`을 벗어난 사용은 오류입니다. `maxErrorM`은 저작자가 출처에 근거해 선언한 값이며 검증된 값이 아닙니다.
  - 타원체고를 직접 주는 데이터에는 이 필드를 요구하지 않습니다.
  - 모델 후보는 EGM2008입니다(NGA 배포, GeographicLib PGM 격자 형식). 라이브러리 코드 라이선스와 격자 데이터의 재배포 조건은 별개이므로, 파일별 권한을 확인하기 전에는 모델 데이터를 저장소에 넣지 않습니다. KNGeoid 계열도 같습니다.
- 한국 지역 원점은 실측점을 특정하지 않고, 세계 설정에 기준계와 출처를 명시한 원점을 씁니다. 지역 앵커 계층은 선택 사항입니다.
- 측량 도구의 횡메르카토르(`rail::TransverseMercator`, 원점은 기준선 가운데)는 가져오기 내부에서만 쓰고, 지도 위치는 측지 좌표(지형 기준점)로 내보냅니다. legacy 노선의 근사 프레임(지형 `GeoMapping`)도 같은 등각 투영 위에서 기준점 구간마다 닮음 변환을 맞춥니다.

---

## 9. 노선과 LRS (확정)

### 9.1 노선 스키마
```json
{
  "id": "kr.national.line.guro_tri",
  "uuid": "…",
  "kind": "connector",
  "parent": null,
  "connections": [
    { "line": "kr.national.line.gyeongbu", "facility": "kr.national.junction.guro_gyeongbu",
      "port": "kr.national.junction.guro_gyeongbu:port.tri" },
    { "line": "kr.national.line.gyeongin", "facility": "kr.national.junction.guro_gyeongin" }
  ],
  "facilities": ["kr.national.junction.guro_gyeongbu", "kr.national.junction.guro_gyeongin"],
  "traversal": ["kr.national.section.guro_tri:edge.e001", "kr.national.section.guro_tri:edge.e002"],
  "references": [{ "id": "main", "unit": "km", "origin": "kr.national.junction.guro_gyeongbu" }],
  "service": ["conventional"]
}
```
(주소는 설계 예시이며 실제 분기점 명칭이나 배선을 뜻하지 않습니다.)
- `kind ∈ {main, branch, connector}`. `parent`는 branch에만 씁니다.
- `connections`: 접속 노선과 접속 시설, 선택 포트입니다. 접속 노선 목록(`connects`)은 여기서 **파생**하며 따로 저장하지 않습니다.
- `connections`, `parent`, `facilities`는 메타데이터이며 물리 연결을 만들지 않습니다. 물리 연결은 위상과 포트로만 생깁니다.
- 검증:
  - `connections[].facility`가 `facilities`에 없으면 오류입니다.
  - `port`가 있으면 그 포트가 `traversal`의 끝 edge에 닿아야 합니다.
  - 상대 노선의 `traversal`이 그 시설을 지나지 않으면 경고합니다.
- 운영 특성(`service`)은 요약이며, 권위는 구간 속성입니다.

### 9.2 LRS
- 한 노선은 여러 기준(`references[]`)을 가집니다. 기준마다 `intervals[]{edge, lo, hi, c0, c1}`과 `equations[]{at, before, after}`가 있습니다.
- 구간 겹침을 허용합니다(공유 선로, 같은 노선의 상하선).
- **같은 이정에 여러 위치가 대응하는 경우**(상하선 각각, 이정 방정식 전후, 루프 선로): 역질의 `positionsAt(ref, chainage)`는 항상 목록을 반환합니다.
  - 선택 인자 `track` 필터(상선/하선, 선로 번호)와 `near` 힌트(직전 위치)가 있으면 그것으로 하나를 고릅니다.
  - 구간 겹침 질의는 시작점으로 정렬한 배열 + 최대 끝점 보조 배열로 O(log n + k)입니다.
- 시설의 이정은 시설 속성이 아니라 `(시설 기준점, 노선 기준)`마다 계산되는 값입니다. 하나의 범용 km를 저장하지 않습니다.

---

## 10. 완성도와 출처 (확정, 값 목록 잠정)
시설이나 구간마다 다음을 둡니다.
```json
{
  "completeness": { "topology": "detailed", "geometry": "approximate", "signals": "none",
                    "blocks": "none", "interlocking": "none", "platforms": "detailed" },
  "verification": "unverified",
  "existence": "existing",
  "validity": { "from": 1974, "to": null },
  "accuracy": { "horizontalM": 2.0, "verticalM": 5.0 },
  "sources": ["osm", "author"]
}
```
- `completeness` 값: `none`, `schematic`, `approximate`, `detailed`
- `verification` 값: `unverified`, `community_checked`, `surveyed`
- `existence` 값: `existing`, `under_construction`, `planned`, `closed`, `demolished`, `fictional`
- 운행 가능 여부는 이 차원들의 조합과 시나리오 정책으로 계산합니다. 저장하지 않습니다.

---

## 11. 현지화 (확정)
- `lang/<locale>.json`: 평면 `{ key: string }` 구조입니다. 키는 정규 주소이고, 변형은 `#official`, `#short`, `#desc`, `#hist_<id>`를 붙입니다.
- 대체 순서: 선택 locale → 같은 언어의 다른 지역 → 패키지 기본 locale → `en_us` → 주소의 `name` 필드
- 변형(`#official` 등)이 없으면 같은 언어의 변형 없는 이름이 다른 언어의 변형보다 앞섭니다. locale마다 변형, 변형 없는 이름 순으로 찾고 다음 locale로 넘어갑니다.
- 현지화 전용 패키지(`type: localization`)는 로드 순서대로 덮어씁니다. 사용자 설정 패키지가 마지막입니다.
- 언어를 바꿔도 스냅샷, 핸들, 열차 상태, `infraHash`가 바뀌지 않습니다.
- 역사적 개명은 도메인 데이터입니다: 시설 속성 `names: [{ "from": 1905, "to": 1974, "key": "…#hist_1905" }]`. lang 파일은 그 키의 번역만 제공합니다.
- 기존 UI 한국어 리터럴(`HUD.cpp` 등)의 현지화는 별개 작업이며 이 명세의 범위가 아닙니다.

---

## 12. 시나리오 (확정)
- 시나리오는 패키지(`type: scenario`)이며 `scenario.json`에 변경 목록(추가, 비활성화, 형상 교체, 속성 변경, 노선 소속 변경, 이름 키 변경)을 둡니다. 대상은 UUID 또는 정규 주소입니다.
- 적용 순서는 세계 설정의 `scenarios[]` 순서입니다. 같은 대상의 같은 필드를 두 시나리오가 바꾸면 나중 것이 이기고 경고합니다.
- 컴파일 시점에만 병합합니다. 런타임 오버레이 서비스는 두지 않습니다.
- 구현(§18 D7): `attributes`(속성 변경), `disable`(비활성화: 선로는 남고 천이 없음), `geometry`(형상 교체, 양 끝 5 cm 고정). 추가, 노선 소속 변경, 이름 키 변경은 아직(오류로 알림). 대상은 정규 주소입니다(UUID 대상은 아직).
- 대상 UUID는 보존됩니다. 시나리오는 정체성을 바꾸지 않습니다.

---

## 13. 저장 데이터와 패키지 교체 (확정)
- 저장 데이터에는 다음을 기록합니다.
  - 세계 설정 사본(패키지 ID, 버전, 선택, 시나리오), `infraHash`
  - 모든 위치를 **영속 키 + offset**으로(핸들 아님)
  - 동적 상태(전철기, 진로, 점유)를 영속 키로
- 로드 절차:
  1. `infraHash`가 같으면 그대로 로드합니다.
  2. 다르면 각 영속 키를 새 세계에서 해석합니다(`migrations.json` 적용).
  3. 해석되지 않는 키나 범위를 벗어난 offset이 하나라도 있으면 **로드를 거부**하고 목록을 보고합니다. 사용자가 "열차를 가장 가까운 역으로 옮기기" 같은 복구를 선택할 수 있지만, 조용히 보정하지 않습니다.
- 패키지를 메이저 버전으로 올릴 때는 `migrations.json`을 제공할 것을 권장합니다. 컴파일러는 이전 버전과 비교해 사라진 영속 키가 마이그레이션 없이 존재하면 경고합니다.

---

## 14. 모듈 (확정)
```text
src/
├── content/   Address(주소 파서·표), Source(Dir, Memory)·Zip, Package(매니페스트·의존 해석), PackageSet(패키지 묶음·세계 설정), Macro(거시 선로망·노선)
├── i18n/      Catalog
├── rail/      Handle, Topology(TrackPosition 포함), Frame, Alignment, LRS, RailSnapshot, Compiler, Cache, Save,
│              MacroRouting, PathFinder, Interlocking, Schematic
├── bve/       기존 해석기, TrackNetwork, LegacyRouteAdapter(기존 노선 → Topology)
├── route/     자체 노선 형식(NativeRoute), 세계의 경로 → 자체 노선(WorldRoute)
├── sim/ safety/ ctc/ net/ render/ terrain/   기존 (소비자; 경로 투영은 sim의 Simulation::pathSections)
tools/
├── Check.cpp       --graph, --rail-selftest, --macro, --georef … 검사 모드
├── CheckWorld.cpp  --compile, --world-route, --world-selftest
├── OSMImport.cpp   거시 선로망 패키지 생성(B6)
└── Survey.cpp      측지 출력, provenance.json
```
처음 계획(`World`, `Geometry`, `PathProjection`, `rail/LegacyRouteAdapter`)과 다른 이름은 위가 실제입니다. 형상은 `Frame`·`Alignment`, 경로 투영은 `Simulation::pathSections`, 기존 노선 어댑터는 `bve/`에 있습니다.
의존 방향: `content` ← `i18n`, `content` ← `rail` ← `bve`/`route` ← `sim` ← `safety`/`ctc`/`net` ← `game`/`render`

---

## 15. 구현 순서 (확정)

### 트랙 A — 시뮬레이션 (기존 코드 이전)
| 단계 | 내용 | 완료 기준 |
|---|---|---|
| A0 | `ots_check --graph` + 가상 시험선 `examples/routes/GraphTest.route.json`(직진·건넘선·지선·삼각선) + Windows CI 실행 단계 | 같은 바이너리·같은 입력에서 바이트 동일. **구현됨**(§18) |
| A1 | `src/rail/Handle.hpp`, `src/rail/Topology.{hpp,cpp}`, `src/bve/LegacyRouteAdapter.{hpp,cpp}`, `ots_check --rail-selftest`. 평행 선로 신호는 `Section::line` → `SignalLine::offsetAt` → edge로 사상. 상태 보정 변환(§7.2), 루프 차이 진단 | 모든 edge 끝 × 전철기 상태에서 `next()` 일치, 모든 Section이 edge 하나에 사상되거나 실패 보고, A0 기록 불변 |
| A2 | `TrainSim`에 edge 위치 질의 추가, 선로변 객체에 `(edge, offset, dir)` 사본 추가 | A0 기록 불변 |
| A3 | 소비자 이전(`World.cpp`의 `mainFrame`, `frameEpoch`, `onBranch` 사용처), 지선 정차 허용 | A0 기록 불변 + 지선 정차 테스트 |
| A4 | `PathProjection`(리비전 캐시) → `safety::Trackside`, 플러그인 | `--safety` 기록 불변 + 분기 진로 ATP |
| A5 | `rebase()`/`epoch_` 제거 | 전 회귀 불변, 삼각선 회차 후 x 연속 |
| A6 | 통신 위치 TLV(프로토콜 3) | v2–v3 혼합 |
| A7 | 독립 형상(clothoid), ECEF/ENU, §8.2 회귀 | 왕복 오차 < 1 mm |

### 트랙 B — 콘텐츠 (A와 독립)
| 단계 | 내용 | 완료 기준 |
|---|---|---|
| B0 | 이 명세의 주소·매니페스트·lang·`macro.json`·`lines.json` 스키마 고정(JSON Schema 파일로 `docs/schema/`에) | 스키마로 예제 검증 |
| B1 | `content/`: 주소 파서, `DirSource`, 매니페스트, 의존 해석 | 단위 테스트(§16 D) |
| B2 | `ots_check --macro <world>`: 거시 단독 검증(§7.1), 노선 검증(§9.1) | 오류·경고 보고 |
| B3 | 거시 뷰어: 우선 **GeoJSON 내보내기**(`--macro --geojson out.json`)로 기존 GIS 도구에서 확인. 게임 내 지도는 이후 | 새 의존성 없이 시각 확인 |
| B4 | `i18n::Catalog` + 대체 순서 | 언어별 이름 출력 |
| B5 | `ZipSource`(D16 결정 후) + §5.5 보안 검사 | 디렉터리/ZIP 결과 동일, 악성 ZIP 거부 |
| B6 | 데이터 구축: 한국, 북한, 일본 등의 거시 선로망(시설·연결·노선 소속) | B2 검증 통과 |

### 합류 — 트랙 A1 이후 + B1 이후
| 단계 | 내용 |
|---|---|
| C1 | `rail::Compiler`: 시설 상세 파일(§5.2) → Topology, 경계 포트 연결, 대체 구현 선택. **구현**(§18) |
| C2 | 거시–미시 검증, `MacroRoutingGraph` 파생. **구현** |
| C3 | `.otscache`, 해시 분리, 저장 데이터 형식(§13). **구현** |
| C4 | 노선 LRS 컴파일, HUD·CTC 이름을 카탈로그로. **구현** |
| C5 | 운영 일반화(연동 진로, CTC 그래프 배치, AI 경로 탐색 + §7.4 호환성). **구현(라이브러리)**: 게임 연결은 컴파일된 세계 주행과 함께 |
| D1 | 세계의 경로 하나를 게임에서 달리기: `drive`(출발·도착) → 경로 → 자체 노선 → `Route`. **구현**(§18) |
| D2 | 경로 옆 선로(측선, 루프, 복선)를 측량 평행 선로 + 자체 노선 분기기·건넘선으로, 전철기 전환. **구현**(§18) |
| D3 | 세계 좌표: 지형을 경로의 측지 좌표에, `Hello::routeHash` → `infraHash`. **구현**(§18) |
| D4 | 세계의 연동 진로를 CTC에서 설정·해정(경합, 전철기 쇄정, 진입 신호). **구현**(§18) |
| D5 | AI 열차의 대피·추월(정한 역의 대피선, 본선이 빌 때 출발). **구현**(§18) |
| D6 | 반대 방향 열차와 단선 교행(구간 허가, 신호 정지), 스스로 대피 판단, 세계의 역방향 신호. **구현**(§18) |
| E1–E5 | 세계 런타임: 열차 추종(`TrackFollower`/`WorldFollower`), 파티션 스트리밍 그리기, 세계 신호·전철기, AI 운전(경로·단선 구간·다른 길), 보안장치, 관제반(2D·웹), 멀티플레이 위치, 저장, 지형, 골격·형상 분리 캐시. **구현**(§18) |
| D7 | 지선, 연동 진로 점유, 교행역 수용량, 복선 하행선, 시저스, 시나리오(속성·비활성화·형상), 지오이드 상수, 메소 시뮬레이션. **구현**(§18) |
| 연기 | 지형 터널(세계 모드). 세계 런타임은 E1–E5 |

트랙 B는 `src/rail/`과 시뮬레이션 코드를 건드리지 않습니다. 거시 데이터 구축은 미시 전환과 무관하게 바로 시작할 수 있습니다.

---

## 16. 검증 (요약)

### 16.1 사례 행렬

| 사례 | 저작 단계 | 컴파일 단계 | 런타임 |
|---|---|---|---|
| **A1** openBVE 노선 | — | 어댑터가 edge 1개 생성 | 0단계 기록과 동일 |
| **A2** native 복선·평행 선로 신호 | — | 모든 Section이 올바른 평행 edge에 사상 | 신호 현시·ATS 동작 동일 |
| **A3** 지선 노선(`lines`) | — | `TrackJoin` 노드 병합 결과 일치 | 지선 진입·복귀, 지선 정차 |
| **A4** 정차·보안장치·멀티플레이 | — | — | `--safety`, `--traffic` 기록 동일, v2 피어 접속 |
| **B1** 구로역 다노선 공유(가상 배선) | 주소 1개, 두 노선이 참조 | 소속 역색인 2개 노선 | 두 노선 LRS로 같은 위치 이정 2개 |
| **B2** 대전조차장 다노선 | 같음 | 같음 | 경부선·호남선 기점 이정 동시 질의 |
| **B3** 소속 변경 | 시나리오가 `facilities` 수정 | UUID 불변, 색인 변경 | — |
| **C1** 병점기지선(지선 자원, 가상 배선) | `parent` 메타데이터 | 연결은 포트로만 생성 확인 | — |
| **C2** 구로삼각선(연결선, 가상 배선) | `connects` 2개 | `connects`만 있고 포트 없으면 연결 없음 | 세 변 순회 후 방향 반전, P1→P2 거부 |
| **C3** 3개 이상 노선 접속 | — | 천이 마스크 | 허용 천이만 순회 |
| **C4** 여러 노선이 공유하는 edge | traversal 겹침 | LRS 구간 겹침 허용 | 역방향 질의 다중 결과 |
| **D1** 거시 전용 | `macro.json`만 | RoutingGraph 비어 있음 | 추정 경로만, 열차 배치 거부 |
| **D2–D3** 역 패키지 + 구간 패키지 | 경계 포트 | 위치·접선·궤간 검증 | 경계 통과 시 x·v 연속 |
| **D4** 누락 의존 | `requires` 미충족 | 오류, 부분 로드 없음 | — |
| **D5** 중복 주소 | 두 `provides` | 둘 다 보고 | — |
| **D6** 버전 충돌 | 범위 불만족 | 오류 | — |
| **D7** 잘못된 포트 | 접선 1° 어긋남 | 오류(허용오차 출력) | — |
| **D8** ZIP ↔ 디렉터리 | 같은 내용 | 캐시 바이트 동일 | — |
| **E1–E2** 한/영, 누락 대체 | `lang/` | 키가 주소 문법과 맞는지 검사 | 대체 순서 |
| **E3** 현지화 전용 패키지 | `type: localization` | 기반시설 해시 불변 | 덮어쓰기 우선순위 |
| **E4** 언어 변경 | — | — | 스냅샷 리비전, 열차 상태 불변 |
| **E5** 역사적 개명 | `names[]` 구간 | — | 연도별 키 선택 |
| **F1** 별칭 | `aliases` | 별칭↔정규 주소 충돌 검사 | 별칭으로 저장된 세이브 로드 |
| **F2** edge 분할 | `migrations.json` | 옛 키+offset → 새 키 사상 | 옛 세이브의 열차 위치 복원 |
| **F3** 오래된 핸들 | — | — | 스냅샷 리비전 불일치 검출 |
| **F4** 입체교차 | 평면상 교차 | fouling·연결 생성 안 됨 | — |
| **F5** 더블슬립·다이아몬드 | 천이 마스크 | 마스크 유효성 | 금지 천이 거부 |
| **F6** 다중 edge 점유 | — | — | 10량 편성 건넘선 통과 |
| **G1–G3** 남/북/통일 | `kr`, `kp` 패키지 + 오버레이 | `kp.*` UUID 불변 | 국경 연결 통과 |
| **G4** 궤간 차이(가상) | 1435/1520 | 연결 거부 또는 다궤간 선언 필요 | 비호환 열차 진입 거부 |
| **G5–G6** 전철화·신호 체계 | 구간 속성 | 경계 경고 | 보안장치 전환(기존 `transitionAckSeconds`) |
| **G7** 프레임 간 변환 | 두 프레임 | 경계 포트 위치 오차 | 렌더 원점 이동 연속 |

### 16.2 추가 사례

| 영역 | 사례 |
|---|---|
| ZIP 보안 | `../`, 절대 경로, 대소문자 중복, 압축 폭탄, 암호화 엔트리, 심볼릭 링크 → 모두 거부 |
| 해시 | 현지화 패키지 추가 시 `infraHash` 불변, 멀티플레이 접속 허용 |
| 핸들 | 상한 초과 오류(인위적 한도로 시험), 미로드 형상 조회 시 `NotLoaded`, 리비전 불일치 시 재해석 |
| 천이 | 더블슬립 4가지 상태별 허용 천이, 포트 6개 노드 테이블 |
| 경로 탐색 | 궤간 불일치(1435/1520, 가상), 비전철 구간과 전기차, 단방향 구간 역행 거부 |
| LRS | 상하선이 같은 이정 → 2개 결과, `track` 필터로 1개, 이정 방정식 전후 |
| 대체 구현 | 구현 둘 + 선택 없음 → 오류, 선택 시 포트 이름 집합 불일치 → 오류 |
| 저장 호환 | 패키지 갱신(edge 분할 + migrations)으로 열차 위치 복원, 마이그레이션 없는 삭제 → 로드 거부 |
| 거시 단독 | 미시 없는 세계 로드, `lengthM < 측지 거리` 오류 |
| 좌표 | §8.2 동쪽-오른쪽 렌더 테스트, 방위각 변환 왕복 |

한국 사례(구로, 대전조차장, 병점, 구로삼각선)는 모두 **가상 배선**으로 시험하며, 실제 배선이나 이정을 사실로 제시하지 않습니다.

---

## 17. 결정 기록 (2026-12-03)
| # | 항목 | 결정 | 근거 |
|---|---|---|---|
| D21 | 선형의 길이 | edge 길이와 `TrackPosition.offset`은 **레일을 따라 잰 거리 s**(3차원). 설계 요소(반경, clothoid 길이)와 구배는 **평면 길이 x** 기준. `rail::Alignment`가 ds = √(1+g²) dx로 변환(포물선 종곡선은 해석해, 역변환은 Newton 1e-12 m) | 열차 물리와 기존 `RouteBlock`(`poseInBlocks`: 수평 = s/√(1+p²))이 s를 씀. 기존 노선 rail 0을 이 규칙으로 옮긴 선형이 원래 형상과 일치(경부선 예제 49 km에서 최대 4.3 µm). 설계 기준(KR C-14020)은 평면량 |
| D22 | 패키지 JSON과 스키마 | 주석·끝 쉼표 허용(JSONC, 기존 노선 파일과 같음). 공식 검증은 C++ 로더(`--macro`, `--content-selftest`, CI). `docs/schema/`의 JSON Schema는 편집기 지원·문서용. 새 검증 의존성 없음 | 로더가 스키마로 표현 못 하는 의미 검사까지 함. 편집기(VS Code)는 JSONC에 스키마 적용 가능. B0은 이 결정으로 완료 |
| D23 | 실제 거시 선로망 데이터(B6) | 출처는 OpenStreetMap(ODbL). 도구로 생성(OSM 추출 → `macro.json`/`lines.json`, 출처 대응표 `provenance.json`). 국가 규모 결과는 커밋하지 않는 `data/`에, 작은 견본만 `examples/`에 ODbL 고지와 함께. 생성 데이터의 `verification`은 `unverified`(`existence`는 OSM 태그에서) | 저장소는 이미 OSM 파생 예제를 ODbL 고지(`THIRD_PARTY_NOTICES.md`)와 함께 배포. 공공 철도 자료는 파일별 이용 조건 확인 전에는 쓰지 않음 |
| D24 | 기존 예제 파일 이름 | 새 파일은 PascalCase, 기존 예제(`safety-test.route.json`, `gyeongbu-*`)는 그대로 | 이름을 바꾸면 사용자 경로·문서가 깨지고 얻는 것이 작음 |
| D25 | OSM 파생 예제 재배포 | 유지(ODbL 고지와 함께, 별도 데이터베이스 파일) | 현재 방식이 ODbL 요건(출처 표시, 파생 데이터베이스 ODbL 유지)을 따름 |
| D26 | 지오이드 | 지형을 새 좌표계에 연결할 때까지 프레임별 상수 근사. 모델 데이터(EGM2008, KNGeoid)는 파일별 재배포 조건 확인 후 `data/`에(커밋 안 함) | 지금 쓰는 곳이 없음 |
| D27 | openBVE 노선의 꺾임 | `Track.Turn` 꺾임이 있는 openBVE 노선은 기존 블록 형상을 그대로 씀(하나의 연속 선형으로 바꾸지 않음) | KTX015: 꺾임 16곳. 이 노선들은 선로 그래프가 rail 0 하나뿐이라 독립 선형이 필요 없음 |
| D28 | 시설·구간 상세의 평면 좌표 | `facility.json`의 `frame.origin`을 중심으로 한 타원체 횡메르카토르(k0 = 1) 평면 + 타원체고. 형상(`geometry.json`)은 이 평면의 동·북 좌표와 방위각으로 적음. 경계 포트 검사는 측지 → ECEF로 계산 | 원점 접평면(ENU)은 강체지만 5 km 밖에서 타원체 위로 2 m 떠서 §7.3 높이 허용오차(5 cm)를 맞출 수 없음. 횡메르카토르는 곡면을 따르고 축척 오차가 중심에서 10 km일 때 1.2e-6(1.2 mm/km), A7에서 이미 구현·검증 |
| D29 | 분기기 줄임과 진로의 전철기 | `topology.json`의 분기기 줄임(`toe`/`normal`/`reverse`)은 대향 천이에 상태 조건, 배향 천이는 조건 없음(할출 가능 모델). 진로는 대향·배향으로 지나는 전철기를 모두 맞는 쪽으로 설정·쇄정(배향 상태는 같은 이동을 반대로 할 때의 대향 조건) | §7.2 "배향 진입은 조건 없는 천이 하나". 실제 연동은 배향 전철기도 진로대로 쇄정하므로 진로 쪽에서 구함 |
| D30 | 지선 역 | 노선 형식의 역에 `line`을 주면 별도 목록 `Route::branchStations`에 둠. 본선 역(`Route::stations`)을 쓰는 곳(운행표, AI, 무전, 플러그인 변수 등 60여 곳)은 그대로 | 한 목록에 섞으면 rail 0 거리로 정렬·판정하는 모든 소비자를 고쳐야 함. 열차가 다른 선로에 있을 때의 정차 판정과 HUD만 지선 역을 봄 |

## 18. 구현 현황
| 단계 | 상태 | 비고 |
|---|---|---|
| D1 | 구현 | `src/route/WorldRoute.{hpp,cpp}`: 세계 파일의 `drive` → 컴파일(사용자 캐시) → `findPath`(역전 없음, 신호 체계를 안 주면 세계의 것 전부) → 자체 노선 JSON(직선·원곡선·clothoid → `curves`, 종곡선 → `verticalRadius`, 거꾸로 지나는 edge는 부호 반전, 캔트, 속도 제한, 보안장치, 시설 승강장 → 역, 진행 방향 장내·출발·폐색 신호) → `buildNativeRoute`. 자체 노선 형식에 `signals.at`의 종류·이름 객체와 `signals.stations` 추가. `openTrainSim <세계.world.json>`, 메뉴 노선 목록, `ots_check --world-route`. `--world-selftest`: 만든 rail 0과 컴파일된 선로의 차이(직선 6.3 km 9 mm, S자 0.37 m, 역방향 5.3 km 0.31 m, 높이 0). 함께 고친 자체 노선 결함 둘: 다음 곡선의 캔트 체감이 앞서 시작하면 그 앞 곡선의 곡률이 `at`보다 먼저 시작됨(S자에서 50 m), 블록 곡률을 5점 평균해 블록 중간에서 시작하는 곡선의 방향 오차가 쌓임 → 정확한 적분. GraphTest 기록은 지선 길이의 마지막 비트만 달라짐. **남은 것:** 세계 좌표(지형·지도), `infraHash` 통신(D3) |
| E1–E5 | 구현 | **E1:** `sim/TrackFollower`(없으면 기존 그대로, 회귀 기록 바이트 동일), `world::WorldFollower`(위상 위 링크 사슬, 차막이, 선형 → ECEF → 앵커 ENU 자세, 연직 기준 기울기); 시험: 경로 탐색과 같은 edge, 선형 위 1 mm, 차막이, 반위 루프. **E2:** `WorldScene` 파티션 스트리밍(부분 경계 구, 시야 + 1.5 km 로드, + 3 km 해제, 25 m 선로 조각·승강장·신호기), `Renderer::gatherWorld`, 세계 모드 진입(`--world-start`, `drive` 없는 세계), 세계 모드는 셰이더 곡률 끔·하늘 위치 시작점·관제센터 제외. **E3:** `WorldSignals`(edge 구간 점유, 신호 뒤부터 빈 폐색 수 현시, 진로 진입 신호), HUD 다음 신호(`Simulation::signalAheadHook`), `K` 세계 전철기. **E4:** `WorldDriver`(경로·전철기·제한·신호·앞 열차·정차, `WorldDispatch` 단선 구간 잡기, 반대쪽 보고 선 열차, 다른 길 다시 찾기 `PathRequest::avoid`), `WorldSession`, `ots_check --world-traffic`, 예제 교행·복선 세계 traffic. 멀티플레이 일치 값: `drive` 없는 세계는 `infraHash`. **E5:** 보안장치 지상 정보(`Simulation::tracksideHook`, `safety::TravelProfile`: 세계 신호, 내 열차를 뺀 수신 현시, edge 최고 속도, `signalling` 구역; 시험: 정지 신호 통과 비상제동, 진행 통과 무개입). 세계 관제반(`WorldControl` + `game/WorldBoard`: `Schematic` 배선도, `Interlocking` 진로 설정·해정·통과 후 자동 해정, 전철기 점유·쇄정 거부, AI·`K`가 쇄정 준수; 시험: 점유·경합·쇄정·해정·통과 해정). 웹 관제반(`ctc/CTCWeb`, `net/HTTPServer`; 시험: 페이지·배치·상태·지시·헤더 없는 지시 거부·루프백 요청). 원격 열차 세계 위치(`RemoteTrainState::World`, 데이터그램 태그 2, `Simulation::remoteWorldHook`; 시험: 코덱 왕복, 지연 뒤 위치 일치, 받는 쪽 점유). 저장(`world/WorldSave`: 저장 형식에 속도·운전실·시계·마친 열차 추가, `WorldDriver::resume`; 시험: 6분 뒤 저장 → 새 게임에 불러와 위치·전철기·시계 일치, 끝까지 운행, 모르는 열차 거부). 지형(`world/WorldTerrain`: DEM → 타원체고 → 앵커 ENU, 선로 선분으로 노반·비탈·다리 골짜기, 파티션 타일; 시험: 합성 DEM에서 선로 아래 노반 0.000 m, 500 m 밖 자연 지면, 타일 소유 중복 없음). 골격·형상 분리 캐시(`openCacheLazy`, `compileCachedLazy`, `RailSnapshot::GeometryLoader`: 골격 상주, 부분별 형상을 파일에서 필요할 때 읽고 LRU 64; 형식 버전 1 그대로; 시험: 전체 스냅샷과 같은 점, 적재·축출, 잘린 파일 거부). 지형 터널(edge별 토피 구간 → 능선·갱구 구멍, `route/AssetLibrary` 라이닝·갱문; 시험: 터널 위 능선, 타일 + 라이닝·갱문 배치) |
| D7 | 구현 | **지선:** `sideTracks` 둘째 단계 — 옮긴 선로의 포트에서 갈라지는 미변환 edge를 양쪽 모두 가장 곧은 연속끼리 사슬로(깊이 2, 20 km), 시작 `{line, at, track, heading}`, 끝이 옮긴 선로에 닿으면 `end`, `alignmentJSON`으로 선형, 최저 속도, 사슬 위 시설 승강장 → 지선 역. 그려지지 않은 옆 선로 후보는 풀어 지선에 줌. 시험: 30° 지선 끝이 세계 위치와 0.01 m. **연동 진로 점유:** `InterlockingRoute::path`(진입 신호부터 신호 선로·구간), CTC 설정 시 `occupiesLine`으로 거부(클릭 시험). **수용량:** `placeLoad`(교행역에 있거나 오는 열차), 허가·출현 모두 2 초과 금지; 대피선 출발 검사를 진행 방향 350 m로(옆 본선 열차에 막히던 교착). 시험: 상행 둘·하행 하나. **복선:** 옆 선로 edge의 허용 방향이 경로 반대면 `"direction": "down"`, AI 하행은 출발역을 덮는 하행선(1 km 넘는)에서 출현·그 선로의 구간 신호; 단선 로직(구간, 대피)에서 제외; 경로 끝을 조금 넘는 옆 선로도 받음(표본 절반 이상). 예제 `examples/world/DoubleTrack`. **시저스:** 같은 곳 반대로 기운 건넘선 둘 → `scissors`. **시나리오:** `Compiler::applyScenarios`(§12의 속성·비활성화·형상, 나중 것 우선 + 경고, 끝 이동 거부, 시나리오 아닌 패키지 거부), 스키마 `Scenario.schema.json`. **지오이드:** `drive.geoidHeight` → `Route::geoidHeight` → 지형 기준점 표고. **메소:** `Simulation::mesoDistance`(`[simulation] mesoDistance`, 기본 끔), 먼 AI는 목표 속도·최대 가속·상용 감속으로 운동학 이동(교행 시험 시각 약 12 % 빠름). `--world-selftest` 98개. 기존 회귀 기록 불변 |
| D6 | 구간 허가: 교행역(`passingPlaces`: 양 방향 `sidingSwitch`가 있는 역)으로 단선을 나눔, `heldStretches`(구간 안 열차의 방향 + AI 허가), `grantStretches`(다음 교행역 2.5 km 앞부터, 열차 순서대로), `stretchHold`(허가 없으면 교행역 정지 위치), `lockStretchSignals`(반대 방향이 잡은 구간으로 가는 0번 선로 신호 정지), 나타날 때도 검사. `TrafficOptions::direction`: 하행은 `heading −1`, 역 역순, 마지막 역에서 출발, 역방향 구간 신호, 진행 방향 거리로 제한·정지·장애물 판단. 대피 판단: 정한 역, 반대 방향 대기, 본선 승강장 점유, 뒤 3 km 안의 더 빠른 열차; 대피선은 먼저 온 한 열차. `mayLeaveSiding`: 다가오는 열차만. 통과 열차는 출발 보류 신호에 걸리지 않음(기존 결함). 세계 → 자체 노선: 반대쪽을 향한 신호를 `signals.reverse`로. `Simulation::setPlayerPresent`, `--traffic … absent`. 예제에 신호·`Crossing.traffic.json`. `--world-selftest`: 정한 대피, 스스로 대피, 교행(엇갈림, 양쪽 종착, 마주침 없음). 기존 회귀 기록 불변 |
| D5 | 구현 | `TrafficOptions::sidings`(역 이름, 운행시간표는 `stations`의 `"siding"`에서 채움), `Simulation::sidingSwitch`(정지 위치 앞 1.5 km 안, 반위 길이 정지 위치를 지나는 옆 선로로 가는 대향 전철기), `routeSidings`(800 m 앞에서 반위, 열차가 쇄정 범위를 지나면 정위), `mayLeaveSiding`(본선 계통 앞 2.5 km–뒤 300 m가 비어야 출발), AI의 앞 열차 판정을 같은 선로 계통으로(`occupiesLine`: 본선은 위험 구간 침범 포함). `<이름>.world.json` → `<이름>.traffic.json`. 예제 `examples/world/Overtake`. `--traffic` 출력에 옆 선로 표시. `--world-selftest`: 완행이 대피선에서 급행을 보내고 다시 본선으로, `sidings` 없으면 급행이 뒤에 머묾, 겹침 없음. 기존 회귀 기록 불변 |
| D4 | 구현 | `WorldRouteText::routes`: 세계 진로 중 전철기가 모두 옮겨진 분기기(`SwitchLink`: 분기기 노드로 들어가는 천이의 조건에서 세계 전철기·상태, 자체 노선 선단 위치)이거나 경로가 정한 상태인 것, 진입 신호의 rail 0 위치, 경합 목록. `loadWorldRoute`가 선단 위치(0.5 m)·옆 거리(0.2 m)로 `network.switches`, 신호 위치(1 m)로 구간에 맞춰 `Route::interlocking`. CTC: 진로 선택·설정·해정 버튼, `ControlDesk::interlock`(경합 → 거부, 열차가 있는 전철기 → 거부, 전철기 전환은 기존 전환 메시지로 멀티플레이에도), 설정 진로의 전철기 손 전환 거부, 진입 신호 출발 허가가 풀리면 자동 해정. 스크립트 클릭으로 설정·경합 거부·해정·쇄정 거부·반위 전환 확인. `--world-selftest`: 진로 5개 대응 |
| D3 | 구현 | `Route::mapAnchors`(경로의 측지 좌표, 250 m마다 + 끝)를 `loadWorldRoute`가 채우고, `loadTerrainSettings`는 `anchors`가 없으면 그것을 씀(타원체고라 `elevation`은 비움, D26). `findTerrainFile`: `<이름>.world.json` → `<이름>.terrain.json`. `WorldRouteText::hash` = FNV-1a(변환기 버전, `infraHash`, `drive` 출발·도착, 차량 궤간·전철화·신호 체계·복합 동력): 게임 `Hello::routeHash`와 `ots_server --route`가 세계 파일이면 이것(`worldRouteHash`). `--world-selftest`: 같은 세계를 다른 경로·다른 이름으로 열어도 같은 값, 도착을 바꾸면 다른 값, 기준점 27개(6346 m)가 지형 설정으로 들어감. 평평한 DEM 타일로 `--terrain` 확인(축척 1.000). 렌더러: 지구 곡률(정점·그림자·컬링, 굴절 0.13), 하늘 위치를 노선에서(`withRoutePlace`: 위도·경도·`northAzimuth`, `drive.utcOffset`). **남은 것:** 렌더러의 ECEF/파티션 ENU(파티션 스트리밍과 함께) |
| D2 | 구현 | `WorldRoute.cpp`의 `sideTracks`: rail 0 꺾은선(2 m, 100 m 격자)에 투영해 60 m·30° 안의 edge를 고르고, 양쪽 모두 가장 곧은 연속인 edge끼리 한 선로로 묶어 `tracks[].profile`(1 mm Douglas–Peucker)로. 다른 선로와 만나는 끝에 편개(`single` 대향/배향, 리드 반경 = 60 m 안 최대 곡률, 번수 √(R/2G)), 전체가 분기 구간인 선로는 `crossover`. 자체 노선 분기기 길이(`makeTrackPath`)만큼 떨어진 곳에서 옆 선로를 시작해 자체 노선 빌더가 바로 잇게 함(0.5 m 안이 아니면 끝없는 평행 선로가 생김). 옆 선로 승강장 → `platforms`. 예제: 알파·브라보 루프선 −4.5 m, 분기기 4(R 300, 10.2번), `--turnouts`에서 분기선 진입·분기 속도 39 km/h·쇄정 확인. `--world-selftest`: 루프선 연결, 복선 건넘선 |
| C1 | 구현 | `src/rail/Compiler.{hpp,cpp}`, `RailSnapshot.hpp`, `src/content/PackageSet.{hpp,cpp}`(패키지 묶음, `MemorySource`, 세계 설정 `*.world.json`). 상세 파일 형식은 `docs/world-compile.md`, 스키마 `docs/schema/`(Facility, Ports, Topology, Geometry, Signals, Blocks, Interlocking, Platforms, Attributes, References, Connections, Migrations, World). 역할 판정(provides/implements/extends, 선언하지 않은 구성 요소 오류), 대체 구현 선택(구현 둘 + 선택 없음 오류, 포트 이름 집합 불일치 오류), 한 구성 요소를 두 패키지가 주면 오류, 정규 UUID 일치, 형상(D28) → edge 길이, 노드 일치 5 cm, 분기기 줄임(D29)·자동 직진 천이, 경계 포트 연결 §7.3(거리·높이·접선 각·궤간·방향 짝 오류, 전철화·신호 체계 경고), 열린 포트 경고, 신호·승강장·폐색·진로, 정의 안 된 참조·중복·범위 밖 offset 오류, 안 쓰인 전철기·신호기 경고, 공간 중복 경고. 예제 `examples/world/ExampleWorld.world.json`(`ExampleDetail`: 알파·알파–브라보·브라보, `ExampleDetailAlt`: 브라보 대체 구현): 부분 3, edge 13, 전철기 4, 진로 5. 함께 고친 결함: `rail::Alignment`가 종단 요소 없는 선형의 높이를 0으로 돌려줌 → 시작 높이 |
| C2 | 구현 | `src/rail/MacroRouting.{hpp,cpp}`: 시설 기준점, 연결 판정(`confirmed`: 다른 시설을 지나지 않는 선로 거리와 `lengthM`이 1 m + 정확도 합 + 2 % 안, `mismatch` 오류, `unverified`), `MacroRoutingGraph`(검증된 연결만 열차 경로, 나머지는 추정 표시), 노선 `traversal`(edge 존재, 연속성, 접속 포트 위치, 상대 노선 통과 경고). 예제 알파–브라보: 선로 5566.0 m, `lengthM` 5600 → confirmed |
| C3 | 구현 | `src/rail/Cache.{hpp,cpp}`: §6.2 형식 그대로(26개 구역, 이후 표지·절연구간·오브젝트 구역 추가(캐시 버전 5), 64바이트 정렬, 문자열 blob), 읽을 때 모든 범위·인덱스 검사 + 내용 해시 + 위상 재검사, 같은 입력 → 같은 바이트. 입력 해시(현지화 패키지·`lang/`·`assets/` 제외)로 캐시 파일 이름, `infraHash`(컴파일 결과), `localeHash`, `assetHash`. `src/rail/Save.{hpp,cpp}`: 저장 데이터(영속 키 + offset), `migrations.json`(이름 바꿈 + shift, edge 분할), `resolveSave`(같은 `infraHash`면 바로, 아니면 마이그레이션, 하나라도 안 풀리면 목록과 함께 거부), `unmigratedKeys`. `Hello::routeHash` → `infraHash`는 D3 |
| C4 | 구현 | `src/rail/LRS.{hpp,cpp}`: `lines.json`의 `references` + 상세 `references.json` 구간·방정식, `chainagesAt`, `positionsAt`(목록, `track`, `near`, O(log n + k)). 노선 형식의 `packages`·`locale`·역 `address`로 HUD·CTC·무전 역 이름을 카탈로그에서(`openTrainSim --lang`), `--georef`가 주소로 대조. 지선 역(D30): 역의 `line` → `Route::branchStations`, 다른 선로 위 정차·출발 판정과 HUD |
| C5 | 구현(라이브러리) | `src/rail/PathFinder.{hpp,cpp}`(§7.4 거르개: 궤간, 전철화·복합 동력, 허용 방향, 축중·높이·폭(모르면 경고, 엄격 모드 거부), 신호 체계, 역전 비용·양쪽 운전실), `Interlocking.{hpp,cpp}`(경합·점유·쇄정 검사, 진로 설정·해정, 진입 신호 현시, 쇄정 전철기 수동 전환 거부), `Schematic.{hpp,cpp}`(이정 기준 가로 위치, 직진 이웃 줄 잇기, SVG). `ots_check --compile`(요약, 캐시 왕복, GeoJSON, 배선도, `--path`)과 `--world-selftest`(§16 행렬과 세계 달리기·대피·교행·시나리오: 98개 시험). **남은 것:** 세계 전체 주행(파티션 스트리밍), CTC 배선도를 `Schematic`으로, 시나리오 추가·소속·이름 키 |
| A5 | 구현 | `TrainSim::rebase()`, `epoch_`, `frameEpoch()`, `mainFrame()` 제거. 열차 좌표는 출발 때 rail 0 거리로 시작해 어떤 선로를 지나든 끊기지 않습니다. 보간은 항상 직전 좌표와 섞습니다. 회귀 기록 v3에서 `main`(rail 0 위치), 속도 크기, `rh`, 역 진행이 A5 전과 모두 같고 `front`·체인 방향만 다름. 시험선에 물방울형 루프선(오른쪽 선로 2400 m → 2300 m)과 `loop` 시나리오를 넣어, 열차 좌표가 rail 0과 반대로 달리는 경우(`routeDir() = −1`)와 `placeRouteEnd`를 검사 |
| A7 | 기반 구현, D21 반영 | `src/rail/Frame.{hpp,cpp}`(WGS84 ↔ ECEF ↔ ENU ↔ 엔진 축, 방위각 변환), `src/rail/Alignment.{hpp,cpp}`(직선·원곡선·clothoid, 종곡선, 캔트). `--geometry-selftest`: 왕복 오차 최대 9.3e-10 m(완료 기준 1 mm), clothoid 1.5e-12 m. D21(레일 거리 s와 평면 길이 x 분리) 반영: `toPath`/`toPlan`, `legacyAlignment()`가 기존 노선 rail 0을 선형으로 옮겨 `--rail-selftest`가 원래 형상과 대조. **지형·측량 연결:** `rail::TransverseMercator`(타원체, Krüger 급수, 왕복 1e-7 m, UTM·자오선 호 알려진 값 1 mm 이내). 지형 `GeoMapping`이 구형 정거원통 근사(북 0.33 %·동 0.12 % 축척 오차, 기준점 하나면 10 km에서 약 30 m) 대신 이것을 씀: 기존 두 노선에서 지도 위치 변화 선로 위 0.24 m, 옆 300 m에서 1.5 m(옛 비등방 오차만큼). 측량 도구도 같은 투영(원점은 기준선 가운데): 세마–화서 출력 바이트 동일, 병점–서울은 끝자리 반올림만 다름. **edge 형상 → 측지:** `ots_check --georef`가 선로 그래프 edge 형상을 근사 프레임으로 위도·경도에 옮겨 역마다 B6 시설과 대조(병점–서울 24역 전부, 중앙값 46 m, 최대 285 m; 기준점 하나를 0.01° 옮기면 실패). **남은 것:** 새 형식 edge(시설 상세)에 `Alignment` 연결은 C1, 렌더러의 ECEF/파티션 ENU 계층은 파티션 스트리밍과 함께 |
| B6 | 도구 구현 | `tools/OSMImport.cpp`(`ots_osm_import`, `docs/osm-import.md`): Overpass JSON → `manifest`·`macro`·`lines`·`lang`·`provenance.json`. 시설(역 노드 병합, 다른 철도 체계 역 제외, 근처 모든 선로에 부착), 연결(선로 최단 거리, 다른 시설을 지나지 않음, 넓은 역을 지나는 연결 제거), 노선(relation 또는 way 이름, 가장 긴 사슬, 지선 부모, 접속). 정체성은 무작위 UUID + 출처 대응표로 재사용(§4.2), 다시 가져오면 바이트 단위로 같음. `macro.json`에 `verification` 필드 추가. 견본 `examples/world/GyeongbuOSM`(병점–서울 추출: 시설 83, 연결 88, 노선 13, 검증 오류·경고 0), CI가 다시 만들어 비교. **남은 것:** 국가 규모 추출로 `data/`에 생성 |
| B5 | 구현 | `src/content/Zip.{hpp,cpp}`: `ZipSource`(§5.5 검사 전부: 경로, 대소문자 중복, 암호화, 압축 방식, 심볼릭 링크, 크기·개수·압축률 상한, 실제 해제량, CRC), `makeZip`/`packSource`(결정적). miniz는 tinyexr 동봉본을 `ots_miniz` 타깃으로 분리해 재사용(새 의존성 없음, D16). `ots_check --pack`, `--macro`가 `.otspkg`도 읽음. 디렉터리와 ZIP의 내용·검증 결과가 같음을 시험 |
| B4 | 구현 | `src/i18n/Catalog.{hpp,cpp}`: 언어 파일 읽기(키 검사: 정규 주소 + `#변형`), §11 대체 순서, 나중 패키지가 덮어씀. `--macro --lang <locale>`이 노선·시설 이름을 그 언어로 출력하고 GeoJSON에 `name`을 넣음. 예제 패키지에 `lang/ko_kr.json`, `en_us.json` |
| B2·B3 | 구현 | `src/content/Macro.{hpp,cpp}`: `macro.json`/`lines.json` 읽기, 상세 선로 없는 검증(§7.1, §9.1: 참조, 중복 주소·UUID, 좌표, `lengthM`과 WGS84 측지 거리, 노선 종류·부모·연결선·접속 시설, 연속 소속 시설 사이 연결 경고), GeoJSON 내보내기. `ots_check --macro <패키지...> [--geojson]`, 가상 예제 패키지 `examples/world/ExampleMacro`(+`ExampleMacroEast`가 의존). `traversal`·포트 검사는 상세 선로가 생기는 C 단계에서 |
| B1 | 구현 | `src/content/Address.{hpp,cpp}`(주소·선택자·`AddressTable`), `Source.{hpp,cpp}`(`Source`, `DirSource`, 패키지 경로 검사), `Package.{hpp,cpp}`(매니페스트, 버전 범위, `resolvePackages`). `ots_check --content-selftest` 59개 시험 |
| A4 | 구현 | `Simulation::pathSections(train)`: 선두에서 운전 방향으로 전철기 상태대로 edge를 따라가며, 지나가는 신호 선로의 블록을 진행 순서로 모음(`safety::PathSection`: 구간 번호와 진로 위 시작 위치). 블록 중간으로 다른 선로에 합류하면 그 블록을 합류 지점에서 시작하는 것으로 넣음. rail 0 노선을 벗어나면 끝(다른 노선에는 아직 신호 없음). `safety::Trackside`는 이 목록을 받아 보안장치(ATS/ATP/TVM)에 넘기고, 플러그인 신호 목록과 HUD 전방 신호도 같은 목록을 씀. rail 0 노선 안에서는 건넘선을 지나도 rail 0 거리가 단조라 1차원 좌표(`방향 × rail 0 거리`)는 그대로. 매 틱 재계산(구간 수백 개, 비용 작음: 캐시는 필요해지면). 전철기 정위에서는 이전과 출력 동일(`--safety` 4모드, 세마–화서). `--rail-selftest`: GraphTest에서 1호 반위 때 옆 선로 블록 13이 합류 지점(1071.6 m)부터 진로에 들어오고, 보류하면 이동권한이 거기서 끝나며, 정위로 돌리면 빠지는지 검사. 함께: 지선 위에서 로컬 열차가 다른 열차와 같은 edge에 겹치면 그 edge의 선로 위치로 떼어 놓음(`separateTrains`, 원격 열차가 지선에 놓이게 된 A6 뒤 필요) |
| A6 | 구현 | 열차 상태 데이터그램에 확장 태그 1(선로 그래프 위치: 열차 좌표 x, 선두 링크의 edge·dir·k)을 덧붙임. 프로토콜 버전은 그대로(2): 이전 버전 단말은 고정 부분 뒤를 무시하고, 새 단말은 확장이 없으면 고정 부분의 rail 0 위치를 씀. 서버는 디코드 후 다시 인코드하므로 확장을 보존. 수신 측은 `TrainSim::placeOnLink(x, link)`로 체인을 세우고 x를 보간. `plausible()`은 양쪽에 확장이 있으면 열차 좌표로 이동 거리를 봄(재합류 때 rail 0 위치가 튀어도 거부하지 않음). `--rail-selftest`가 두 시뮬레이션으로 송신 열차의 상태를 실제 직렬화 경로로 넘겨 원격 열차가 매 상태 같은 edge·offset·방향에 있는지 대조(GraphTest 7,197 상태 중 2,235개가 rail 0 밖). `--net-selftest`에 확장 왕복·구버전·모르는 확장·잘린 확장·재합류 타당성 시험 추가. 명세 D20(“A6에서 v2·v3 공존, C3에서 v2 종료”)은 버전을 올리지 않는 방식으로 대체: v2 종료 자체가 필요 없음 |
| A3–A5 리뷰 | 반영 | Codex 코드 리뷰(DebateArena 기록)로 찾은 결함을 고침: `placeRouteEnd`가 같은 방향 재합류(`k ≠ 0`)에서 위치를 틀리게 놓음 → 일반식으로 바꾸고 `--graph`가 `wye`(k −1.515)·`loop`(dir −1) 두 경우를 검사. `span()`이 체인에 같은 edge가 두 번 있을 때 첫 링크만 봄 → 합집합. 멀티플레이 송신이 반대 방향 열차의 낮은 쪽 끝을 `front`로 보냄 → 높은 쪽 끝. 플러그인 비콘의 출발 일괄 전송이 첫 갱신이 rail 0 밖이면 사라짐, 다음 적색 구간 검색이 방향을 무시함. 구간 접근 열차 판정이 선두 대신 `front` 사용. 보안장치가 rail 0을 벗어났다 돌아올 때 이전 위치를 이어 씀. A6에서 해결 |
| A3 | 구현 | rail 0 거리와 방향이 필요한 곳은 모두 edge 기준 `TrainSim::mainPosition(x)` / `routePosition(x)` / `routeHeading()` / `routeExtent()`를 씁니다: `World.cpp`(관제 정지, 속도 제한, 플러그인 비콘·신호·`location`, 구간 접근 열차, 역, 정차 거리, 전방 신호, 밝기, 스크립트 거리, 열차 분리·측면 충돌), `Safety.cpp`, `Traffic.cpp`(다른 열차 회피), `Session.cpp`(보내는 위치와 속도), 카메라·관제 콘솔·무전·CTC·HUD. A3만 되돌린 바이너리와 비교해 `--safety` 네 모드, 세마–화서 주행, `--traffic`, `--determinism`, `--turnouts` 출력이 같음. 열차 분리의 `onBranch` 가드는 A6 뒤로, 지선 정차는 지선 역 형식이 없어 C 단계로 연기 |
| A2 | 구현 | `TrainSim::positionAt(x, facing)`, `leadPosition()`(읽기 전용 `DirectedTrackPosition`). `LegacyRail::stations/stopPoints/limits/beacons`: 지금 시뮬레이션이 선로와 무관하게 rail 0 거리로 판정하므로, 그 거리를 덮는 rail 0 노선의 모든 edge(평행 선로·분기선 포함)로 사상. `--rail-selftest`가 시험 열차를 두 가지(전철기 정위/전부 반위, 차막이에서 운전실 교대)로 매 틱 몰며 edge 위치와 열차 좌표를 대조. A0 기록 불변 |
| A1 | 구현 | `src/rail/Handle.hpp`, `src/rail/Topology.{hpp,cpp}`, `src/bve/LegacyRouteAdapter.{hpp,cpp}`, `ots_check --rail-selftest`. 예제 네 노선(GraphTest, safety-test, gyeongbu-sema-hwaseo, gyeongbu-byeongjeom-seoul)에서 루프를 뺀 2,894개 경우 전부 일치, 신호 구간 679개 전부 사상. 로컬 openBVE 노선(KTX015, SRT4001) 신호 구간 259개 사상. A0 기록 불변 |
| A0 | 구현 | `tools/Check.cpp`의 `graphRecord()`/`graph()`. 그래프 덤프, 모든 edge 끝 × 전철기 위치의 `next()`, 신호 구간, 주행 네 가지(`through`, `crossover`, `branch`, `wye`). 두 번 기록해 비교. `wye`에서 `frameEpoch` 0 → 1(본선 재진입)을 확인 |

A0·A1에서 발견해 고친 기존 결함:
- **퇴화 edge와 없는 전철기:** `TrackNetwork::build`의 노드 스냅(선로 방향 ±0.5 m) 안에 분기기 끝과 측량 선로 분할점이 함께 있으면, 길이 4–49 mm의 edge 양 끝이 한 노드로 합쳐져 루프가 되고 그 노드에 실제로 없는 전철기가 생겼습니다(`gyeongbu-byeongjeom-seoul`: 루프 12개, 전철기 172 → 148). 이제 양 끝이 한 노드인 평행·측량 edge는 만들지 않습니다. 그 자리의 신호 구간은 0.5 m 허용오차로 다음 edge에 놓습니다.
- **접속부 전철기 쇄정 거리 0:** 다른 노선끼리는 차량접촉한계를 계산하지 않아, 노선 접속부 전철기는 열차 꼬리가 선단만 지나면 전환할 수 있었습니다. `TrackNetwork::lockJunctions(route)`가 두 갈래의 실제 위치가 `foulingSpacing`만큼 벌어지는 거리(최대 500 m) + 5 m를 쇄정 거리로 씁니다(GraphTest: 82 m, 124.5 m, 38.5 m).
- **`Train.cpp`의 `clamp` 미정의 동작:** 그래프 없는 노선이 열차 길이 + 2 m보다 짧으면 하한이 상한보다 커졌습니다. 상한을 하한 이상으로 고정합니다.