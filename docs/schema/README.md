# 콘텐츠 패키지 스키마

`docs/railway-world-architecture-spec.md`의 패키지 파일 형식을 JSON Schema(2020-12)로 적은 것입니다.

| 파일 | 스키마 |
|---|---|
| `manifest.json` | `Manifest.schema.json` |
| `macro.json` | `Macro.schema.json` |
| `lines.json` | `Lines.schema.json` |
| `lang/<언어>.json` | `Lang.schema.json` |
| `facilities/<이름>/facility.json`, `sections/<이름>/section.json` | `Facility.schema.json` |
| 상세 구성 요소: `ports.json`, `topology.json`, `geometry.json`, `signals.json`, `blocks.json`, `interlocking.json`, `platforms.json`, `attributes.json`, `references.json` | `Ports`, `Topology`, `Geometry`, `Signals`, `Blocks`, `Interlocking`, `Platforms`, `Attributes`, `References` `.schema.json` |
| `connections.json` | `Connections.schema.json` |
| `migrations.json` | `Migrations.schema.json` |
| `<이름>.world.json` | `World.schema.json` |
| `scenario.json`(시나리오 패키지) | `Scenario.schema.json` |
| (공통 정의: 주소, UUID, 버전 등) | `Common.schema.json`(다른 스키마가 `$ref`로 씀) |

상세 파일의 의미는 `docs/world-compile.md`에 있습니다.

## 역할

- **공식 검증은 C++ 로더와 컴파일러가 합니다.** `ots_check --macro <패키지...>`, `--compile <세계...>`, `--content-selftest`, `--world-selftest`가 CI에서 돕니다. 로더는 스키마가 표현할 수 없는 의미 검사(참조, 중복 주소·UUID, 연결 길이와 측지 거리, 노선 규칙, 의존 순서)까지 하므로 스키마보다 엄격합니다. 새 검증 도구(의존성)는 들이지 않습니다.
- **스키마는 편집기 지원과 문서용입니다.** 자동 완성과 형식 오류 표시에 씁니다.
- 패키지 JSON은 기존 노선 파일처럼 `//`, `/* */` 주석과 끝 쉼표를 허용합니다(JSONC). 주석을 이해하는 편집기(VS Code 등)로 검사하세요.

## VS Code 설정 예

```jsonc
// .vscode/settings.json
"json.schemas": [
  { "fileMatch": ["**/manifest.json"], "url": "./docs/schema/Manifest.schema.json" },
  { "fileMatch": ["**/macro.json"], "url": "./docs/schema/Macro.schema.json" },
  { "fileMatch": ["**/lines.json"], "url": "./docs/schema/Lines.schema.json" },
  { "fileMatch": ["**/lang/*.json"], "url": "./docs/schema/Lang.schema.json" },
  { "fileMatch": ["**/facilities/*/facility.json", "**/sections/*/section.json"], "url": "./docs/schema/Facility.schema.json" },
  { "fileMatch": ["**/facilities/*/topology.json", "**/sections/*/topology.json"], "url": "./docs/schema/Topology.schema.json" },
  { "fileMatch": ["**/facilities/*/geometry.json", "**/sections/*/geometry.json"], "url": "./docs/schema/Geometry.schema.json" },
  { "fileMatch": ["**/*.world.json"], "url": "./docs/schema/World.schema.json" }
  // 나머지 구성 요소(ports, signals …)도 같은 방식
],
"files.associations": { "**/manifest.json": "jsonc", "**/macro.json": "jsonc", "**/lines.json": "jsonc" }
```

`manifest.json`, `macro.json`, `lines.json`은 `"$schema"` 키로 스키마를 직접 가리켜도 됩니다(로더는 무시합니다). 언어 파일은 모든 키가 주소여야 하므로 `"$schema"`를 넣지 말고 위 설정을 쓰세요.
