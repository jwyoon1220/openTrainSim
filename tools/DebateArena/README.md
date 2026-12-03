# AI Debate Arena

Claude Code와 Codex CLI가 같은 프로젝트를 읽으며 토론하는 로컬 대시보드입니다. 자유 토론, 찬반 토론, 코드 리뷰, 기술 검증을 선택할 수 있고, 각 라운드 뒤 양쪽의 최종 결론을 기록합니다. 사회자 메시지는 다음 발언부터 반영됩니다.

## 실행

Linux에서 C++20 컴파일러, CMake, pkg-config, json-c 개발 패키지와 로그인된 `claude`, `codex` CLI가 필요합니다. 예를 들어 Debian/Ubuntu에서는 `libjson-c-dev`를 설치합니다. CLI 인증과 사용량·요금은 각 계정과 서비스 정책을 따릅니다.

```sh
cmake -S tools/DebateArena -B /tmp/debate-arena-build
cmake --build /tmp/debate-arena-build
cd tools/DebateArena
/tmp/debate-arena-build/DebateArena
```

브라우저에서 http://127.0.0.1:8765 를 열고 프로젝트 **절대 경로**와 주제를 입력합니다. 다른 포트는 실행 파일의 첫 인자로 지정합니다. 토론 기록은 실행 디렉터리의 `DebateRecords/`에 JSON으로 저장됩니다. 기록에는 발언, 사회자 메시지 및 표시된 도구 내역이 포함되므로 공유 전 내용을 확인하세요.

서버는 루프백 주소에서만 수신하며, 브라우저는 0.5초마다 상태를 가져옵니다. Claude는 부분 텍스트 이벤트를 표시하고, Codex는 CLI의 완료된 메시지 이벤트가 도착하면 표시합니다. 표시 가능한 도구 이벤트도 펼쳐 볼 수 있습니다. 일시정지는 현재 CLI 발언을 중단하지 않고 다음 발언 전에 대기합니다. 서버 종료 시 실행 중인 토론은 재개되지 않습니다.

Claude는 제한 모드와 읽기 도구만 사용하고, Codex는 읽기 전용 샌드박스에서 실시간 웹 검색(`-c web_search="live"`)을 사용할 수 있습니다. CLI 자체 설정과 설치된 버전에 따라 도구 접근이나 인증이 달라질 수 있습니다. 신뢰할 수 있는 프로젝트에서만 실행하세요. 이 도구는 Linux의 POSIX 프로세스와 소켓을 사용합니다.
