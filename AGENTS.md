# AGENTS.md

openBVE 호환 철도 시뮬레이터. C++20, `engine/`의 phx Vulkan 엔진 위에 만듭니다.

- 빌드: `cmake -S . -B build -G Ninja && cmake --build build --target openTrainSim`
- 런타임은 C++와 C# 플러그인 호스트(`tools/PluginHost`) 두 개뿐입니다. Lua, Python 같은 스크립트 런타임을 추가하지 않습니다. 콘텐츠는 JSON으로 씁니다.
- 기존 openBVE 형식 지원은 유지합니다.
- `data/`(노선, 열차 애드온)는 재배포 금지라 커밋하지 않습니다.
- 커밋은 요청이 있을 때만 합니다.
- 문서와 README는 한국어로 씁니다.
- 작업으로 변경한 내용과 검증 결과를 `docs/chagelog.md`에 기록합니다.
- 진행 중인 계획은 `docs/plan.md`에 정리하고, 상세 계획은 `docs/plans/`에 `[상태] 이름.md` 형식으로 작성합니다. 상태는 `진행`, `보류`, `종료` 중 하나로 쓰며, 상태가 바뀌면 파일 이름과 `docs/plan.md`를 함께 갱신합니다.
- 명명법:
    - 클래스: PascalCase
    - 메서드: camelCase
    - 파일이름: PascalCase (단, 줄임말(e.g. GUI 등)은 대문자로 하고 뒤를 대문자로 하는것도 유지(e.g. GUIManager))
- 다 수정하고 문서도 '전부' 알맞게 수정해.
