# openTrainSim

openBVE 호환 철도 시뮬레이터. `engine/`의 phx 엔진(C++20 / Vulkan 1.3, 바인드리스)을 수정·확장해서 그 위에 만들었습니다.

```
cmake -S . -B build -G Ninja && cmake --build build
./build/openTrainSim "data/Railway/Route/KTX123.csv"            # 노선의 Train.Folder 열차로 시작
./build/openTrainSim route.csv --train /path/to/Train/KTX --station 0
```

릴리스(최적화, 디버그 정보 없음)로 하려면 프리셋 `linux-release`를 씁니다. CLion에서는 CMake 프로필 목록에 "Linux x64 (Release, Ninja)"로 나옵니다.

```
cmake --preset linux-release && cmake --build --preset linux-release
./build-release/openTrainSim examples/world/GyeongbuBusanSeoul.world.json
```

- **런타임:** `openTrainSim`은 PHX 런타임의 부트로더입니다. OSAL(`libphxosal`)과 커널(`libphxkernel`)을 동적으로 적재하고, 커널이 게임 모듈 `libOpenTrainSim`을 실행합니다. 전용 서버 `ots_server`도 헤드리스 모듈로 돕니다. 실행 중인 런타임은 `./build/phxctl ps|top|threads|modules|memory|gc|shutdown`으로 들여다볼 수 있고, 게임 안에서는 통계 키 순환의 "런타임 모니터"로 봅니다. 통합 프로파일러는 `PHX_PROFILE=counters|trace`로 켜고, `phxctl profile capture --frames 300` → `phxctl profile export trace.json`으로 Perfetto(Chrome Trace 형식) 트레이스를 뽑습니다. 게임 안에서는 통계 키 순환의 마지막 단계인 "PHX 프로파일러 패널"(스레드별 타임라인, 함수 통계)로 봅니다. HUD, 런타임 모니터, 프로파일러 패널, 설정 창은 모두 엔진 창 시스템(`createWindow`, `HWindow`)의 창이고, DWM이 바뀐 창만 다시 만들어 장면 위에 합성합니다. `-DOTS_RUNTIME=OFF`면 예전 단일 실행 파일로 빌드합니다. 구조와 계약은 [docs/engine-kernel.md](docs/engine-kernel.md)에 있습니다.
- **시험:** `ctest --test-dir build`로 단위 시험을, `tools/Baseline.sh`로 모든 검사와 벤치마크를 돌립니다.

### Windows

Visual Studio 2022(C++ 데스크톱 개발)와 [Vulkan SDK](https://vulkan.lunarg.com/)(`glslc`)가 필요합니다. GLFW, glm, Vulkan 헤더, OpenAL Soft는 configure 때 받아서 함께 빌드합니다(OpenAL은 정적 링크). "x64 Native Tools" 명령 프롬프트에서:

```
cmake --preset windows-msvc && cmake --build --preset windows-msvc
build-windows\openTrainSim.exe "D:\BVE\Railway\Route\KTX123.csv"
```

Visual Studio의 "폴더 열기"나 CLion(MSVC 툴체인)에서는 `windows-msvc` 프리셋을 고르면 됩니다.
- **DLSS:** MSVC 빌드에도 들어갑니다. NGX 런타임 DLL이 실행 파일 옆에 복사됩니다.
- **열차 플러그인:** `PluginHost.exe`를 Mono 없이 .NET Framework 4.x로 바로 실행합니다. 빌드할 때 `csc`(.NET Framework에 포함, 자동으로 찾음)와 openBVE의 `OpenBveApi.dll`이 필요합니다(`-DOTS_OPENBVE_DIR=`, 기본값 `%USERPROFILE%\OpenBVE\bin_release`).
- **파일 이름:** 실행 파일 매니페스트가 프로세스 코드 페이지를 UTF-8로 지정합니다(Windows 10 1903 이상). 한글이나 일본어가 들어간 경로도 그대로 열립니다.
- **설정 위치:** openBVE 키 설정은 `%APPDATA%\openBVE\Settings`에서 찾습니다. glTF 텍스처 캐시는 `%LOCALAPPDATA%\openTrainSim\cache`에 둡니다.

리눅스에서 크로스 컴파일하려면 MinGW-w64(`mingw-w64-gcc` 또는 llvm-mingw)를 PATH에 두고 `cmake --preset windows-cross-mingw && cmake --build --preset windows-cross-mingw`를 실행합니다. 정적 링크라 DLL 없이 실행됩니다. llvm-mingw(libc++)에서는 OpenAL Soft 1.25 소스가 컴파일되지 않으므로, 미리 빌드한 OpenAL을 `-DOPENAL_LIBRARY= -DOPENAL_INCLUDE_DIR=`로 지정합니다. `.github/workflows/windows.yml`은 push할 때마다 MSVC로 빌드해 실행 파일을 아티팩트로 올립니다.

첫 실행 때 실행 파일 옆에 주석이 달린 `openTrainSim.cfg`가 생깁니다(시야 거리(기본 32 km, LOD), MSAA, 텍스처 크기, 힙 크기, 컨트롤 파일 등).

## 메인 화면

노선을 지정하지 않고 실행하면 메인 화면이 뜹니다(`--menu`로 지정해도 됩니다).
- 데이터 폴더(`[content] dataDir`, 없으면 실행 파일 옆이나 작업 폴더의 `data/`)를 훑어 노선과 열차 목록을 만듭니다.
  - 노선: `Railway/Route` 아래의 `.csv`·`.rw` 중 노선 명령이 있는 파일, `*.route.json`, `drive`가 있는 `*.world.json`(컴파일된 세계). 오브젝트 CSV는 거릅니다.
  - 열차: `train.dat`가 있는 폴더. `Railway/` 아래의 AI 열차 모델(TFO)은 뺍니다.
- 노선의 `Route.Comment`·`Route.Image`·`Train.Folder`, 열차의 `train.txt` 첫 줄과 `train.png`를 보여 줍니다.
- 출발 시각, 멀티플레이 서버 주소, 이름, 관제사 접속, 자동 운전을 고르고 Enter로 시작합니다. 운행을 끝내면 메인 화면으로 돌아오고, 마지막 선택은 `[menu]`에 저장됩니다.

## 조작 (openBVE와 동일, 변경 가능)

키 설정은 openBVE의 컨트롤 파일 형식을 그대로 읽습니다. `[controls] file`이 비어 있으면 `~/.config/OpenBve/Settings/*/controls.cfg`(본인의 openBVE 설정)를 자동으로 쓰고, 없으면 openBVE `Default.controls`와 같은 기본값을 씁니다. 1.4.4+ 이름(`Period`)과 옛 SDL 이름(`PERIOD`) 모두 읽습니다.

게임패드(Xbox·PlayStation·Switch 패드, GLFW 표준 매핑)도 씁니다. 기본 배치: 오른쪽 트리거/범퍼 역행 올림/내림, 왼쪽 트리거/범퍼 제동 올림/내림(누르고 있으면 반복), A 기적, B 비상 제동, X/Y 왼쪽/오른쪽 출입문, 십자키 위/아래 역전기 전진/후진, 왼쪽/오른쪽 보안 장치 S/A1(확인), Back 외부 시점, Start 일시 정지, 왼쪽 스틱 누름 운전실 시점, 오른쪽 스틱 누름 시점 초기화, 오른쪽 스틱 둘러보기, 왼쪽 스틱 걷기·자유 카메라 이동. 배치는 `<사용자 데이터>/gamepad.json`이나 `[input] gamepad = <파일>`로 바꿉니다(`examples/gamepad.json`, openBVE 명령 이름). `[input] gamepadEnabled = 0`이면 끕니다.

| 키 | 기능 |
|---|---|
| Z / A | 역행 노치 올림 / 내림 (원핸들 열차는 SINGLE_POWER / SINGLE_NEUTRAL) |
| . / , | 제동 노치 올림 / 내림 |
| / | 비상제동 |
| F / V | 역전기 전진 / 후진 |
| F5 / F6 | 좌 / 우 출입문 |
| Enter | 기적 |
| F1 / F2 / F3 / F4 | 운전실 / 외부 / 선로 / 자유 카메라 |
| 방향키, 마우스 드래그, 휠 | 시점 회전, 줌(외부: 거리, 자유: 이동 속도) |
| 키패드 2·4·6·8·9·3 | 카메라 이동, 키패드 5 리셋 |
| Esc | 설정 창: 그래픽(AA·DLSS·FSR·프레임 생성·VSync·시야 거리·FOV), 시뮬레이션, 조작 |
| F10 / F11 | HUD 숨김 / 후면 컬링 토글 |
| Ctrl+X / Ctrl+J / Pause / Ctrl+Q | 프로파일러 → 프로파일러+통계 → 런타임 모니터 → PHX 프로파일러 패널 → 끔 / 배속 / 일시정지 / 종료 |
| Alt+Space / Alt+←→ / Alt+↑↓ / Alt+[ ] / Alt+T / Alt+S / Alt+D / Alt+F / Alt+C / Alt+E / Alt+O | (PHX 작업 관리자 상세 보기) 일시정지 / 프레임 선택 / 확대·축소 / 이동 / 스레드 거르기 / 정렬(포함·자체 시간) / 중첩 깊이 / 이름 거르기(입력 후 Enter) / 300프레임 캡처 / 내보내기 / 내보낸 트레이스 다시 열기. 창의 Performance·Details를 눌러 요약과 상세를 전환합니다. |
| G (누르고 말하기) | 무전 PTT: 말한 내용을 인식해 교신 절차를 진행합니다(멀티플레이에서는 음성도 송신) |
| K | 앞쪽 전철기 정위 ↔ 반위 전환 (자체 노선의 분기기, 열차가 올라서 있으면 쇄정) |
| Y / U / I | 관제 호출(출발 허가 요청) / 첫째·둘째 응답 고르기(마이크 없을 때). 관제사: Y 콘솔 열기, U 인식된 지시 송신, I 취소 |
| C | 운전실 교대: 정차 중 역전기 중립에서 반대편 운전실로 옮겨 반대 방향(하행·역방향)으로 운전 |
| F7 | 관제센터(CTC) 들어가기 / 나오기: 관제실을 걸어 다니며(WASD) 표시반과 진로 제어반으로 관제 (싱글플레이). 세계 모드에서는 2D 세계 관제반 열기 / 닫기 |
| Ctrl+S / Ctrl+L | 세계 모드: 저장 / 마지막 저장 불러오기 (`--load <파일>`로 저장에서 시작) |
| E | 상호작용 (네이티브 노선): 운전실 근처에서 탑승, 정차 중 하차, 관제센터 정문에서 입장, 관제실에서 밖으로 |

## 그래픽

에셋은 그대로 두고 렌더러에서 화질을 올립니다. 모두 설정 창(Esc → Graphics)이나 `openTrainSim.cfg`의 `[render]`에서 끌 수 있습니다.

- **태양 그림자:** 노선의 광원 방향으로 4단 캐스케이드 섀도맵을 그립니다. 캐노피, 고가, 열차 그림자가 생기고, 운전실에서는 숨겨진 차체가 그림자를 드리워 창으로만 햇빛이 들어옵니다(`cabSunlight`). 설정은 `shadows`, `shadowResolution`, `shadowDistance`, `shadowStrength`입니다.
- **앰비언트 오클루전(SSAO):** 깊이 버퍼만으로 모서리, 틈, 물체 아래를 어둡게 합니다(`ssao`, `ssaoRadius`, `ssaoStrength`).
- **전역 조명(레이 트레이싱):** Lumen의 하드웨어 레이 트레이싱 방식처럼 장면을 매 프레임 레이 쿼리로 추적하는 동적 GI입니다(언리얼의 Lumen 자체가 아닌 자체 구현). 카메라를 따르는 3단 조도 프로브 볼륨(2 m·6 m·18 m 간격)이 해·달빛, 하늘, 다른 면에서 튄 빛(다중 반사), 발광을 모읍니다. 그래서 터널 안이 하늘빛 없이 어둡고 갱구 쪽만 밝으며, 지붕 밑 승강장, 깎기, 열차 아래가 그늘지고, 햇빛 받은 벽이 선로를 비춥니다. 열차도 추적 장면에 들어갑니다. 하드웨어 레이 쿼리(RTX, RDNA2 이후)가 필요하고, 없으면 예전처럼 하늘빛만 씁니다. `gi`(RTX 5070, 1600×900에서 약 2.3 ms).
- **전조등 그림자:** 레이 쿼리로 전조등 빛을 가리는 것을 찾아, 레일과 전주가 자갈 위에 긴 그림자를 드리웁니다(`lampShadows`). 운전실 바로 앞 내 열차 전조등은 그림자가 보이지 않으므로 광선을 쏘지 않습니다.
- **눈의 적응:** 보이는 장면의 밝기를 재서 노출을 천천히 맞춥니다. 터널에 들어가면 1–2초에 걸쳐 눈이 열리고, 나오면 바깥이 잠시 눈부시다가 다시 맞춰집니다. 밤에는 거의 보정하지 않아 어둡게 남습니다(`autoExposure`).
- **조명(자체 셰이딩):** 장면 기준 선형 HDR에 물리 기반 셰이딩(GGX)을 씁니다. 해·달·하늘빛이 모두 물리 하늘 모델에서 나오고, GPU가 하늘 환경 맵(반사)과 구면조화(확산광), 눈의 적응 노출을 만듭니다. 밤에는 별·은하수 아래 어둡고 색이 빠지며(야간시), 열차 전조등, 신호등, 세계 모드 승강장 조명이 클러스터 램프로 주변을 비춥니다. openBVE 재질은 거칠기를 엔진이 정하고, glTF 재질은 금속성·거칠기·노멀 맵을 씁니다. 노출 보정은 `[render] exposure`(1 = 그대로).
- **내장 선로:** `builtinTrack = true`이면 openBVE 노선의 `Track.RailType` 객체를 모두 내장 선로(KS 60kg 레일, 콘크리트 침목과 체결구, 자갈 도상)로 바꿉니다. 지면, 벽, 교량 같은 다른 객체는 그대로 두고, 레일 객체가 없는 레일에는 선로를 놓지 않습니다. 노선을 다시 불러와야 적용되며 기본값은 꺼짐입니다.
- **날씨:** 구름(구름 덮임에 따라 하늘이 흐려지고 절차 구름층, 햇빛·그림자 약해짐), 비(풍향과 풍속에 따라 기울어지는 빗줄기, 위를 향한 면이 젖어 어둡고 반사됨: 1분에 젖고 10분에 마름), 눈(바람을 따라 흩날리는 눈송이, 위를 향한 면에 쌓임), 안개(지평선 빛 쪽으로 짙어짐). 운전실 안에는 비·눈이 들지 않습니다. `--weather clear|fair|cloudy|overcast|rain|storm|snow|fog` 또는 `[weather] preset = rain`, 값은 `cloudCover`, `rain`, `snow`, `fog`(0–1), `wind`(m/s), `windDirection`(도). 구름은 3D 펄린-워리 잡음으로 광선 행진한 부피 구름층(몽글몽글한 적운 → 흐리면 층운, 비구름은 낮고 어둡게)이고, 세계에 고정되어 바람에 흐르며 땅에 그림자를 드리웁니다.
- **출력:** 신호등의 색을 유지하며 밝은 부분에 서서히 적용되는 블룸, AgX 필름 곡선, 약한 대비·채도·비네트, sRGB(`bloom`, `contrast`, `saturation`, `vignette`, 0이면 끔).

## 영상 녹화

Linux에서 `--record <파일.mp4>`를 지정하면 실제 렌더링된 창의 최종 화면을 기본 60 fps H.264로 저장합니다. `--record-fps 1..120`으로 프레임 수를 바꿀 수 있습니다. PATH의 FFmpeg와 NVIDIA NVENC가 필요합니다. 예를 들어 `./build/openTrainSim 노선.route.json --train 열차폴더 --record 운행.mp4`로 실행하고 정상 종료하면 파일이 마무리됩니다. `[display]`의 창 크기가 녹화 해상도입니다. 오디오는 포함하지 않으며 DLSS 프레임 생성으로 만든 중간 프레임은 녹화하지 않습니다. 녹화 중 창 크기가 바뀌면 원래 크기로 돌아올 때까지 프레임을 받지 않습니다.

GPU 읽기 후 별도의 PHX 등록 서비스 스레드가 FFmpeg에 프레임을 전달합니다. 대기열이 차면 프레임을 버리고 이전 화면을 반복해 실시간 길이를 유지합니다. GPU에서 CPU로 프레임을 복사하므로 성능 비용이 있으며, 인코더나 FFmpeg가 없으면 로그에 오류가 출력됩니다. Windows 녹화는 아직 지원하지 않습니다.

## VVVF 구동음 합성 (vvvf.json)

인버터 변조 패턴(비동기 캐리어, 동기 N펄스, 1펄스)을 적은 프리셋만 있으면 구동음을 실시간으로 합성합니다. 열차 폴더의 `vvvf.json`이나 `--vvvf <파일>`로 지정하고, `ots_check --vvvf <프리셋> out.wav`로 게임 없이 들어볼 수 있습니다. 자세한 내용은 `docs/vvvf.md`에 있습니다.

## 한국 열차방호장치 내장 (safety.json)

일반선 ATS(지상자 점제어식), 고속선 TVM430, 한국형 ATP(ETCS Level 1 기반)를 시뮬레이터 안에 내장했습니다. openBVE 플러그인이나 Mono 없이 동작합니다.
- **지상설비 자동 생성**: ATS 코드, TVM 단계, ATP 이동권한을 폐색 점유와 현시에서 만듭니다. 노선에 비콘을 깔 필요가 없어서 openBVE 노선에서도 그대로 동작합니다.
- **열차 설정**: 열차 폴더의 `safety.json`에 장치와 값을 적습니다.
- **구역 전환**: 장치 구역이 바뀌면 운전실에서 확인을 요구합니다.
- **표시와 소리**: 왼쪽 아래 DMI(원형 속도계, 허용·개입 속도 띠, 목표 거리)와 합성 경보음이 나옵니다.
- **운전실 연결**: `cab.json` 함수식에서 `safety[n]`으로 값을 받습니다.

자세한 내용은 [docs/safety.md](docs/safety.md)를 보세요.

## 자체 노선 형식 (.route.json)

선형, 구배, 역, 폐색 신호, 속도 제한, 보안장치 구역을 JSON으로 적으면 선로, 신호기, 승강장이 코드로 만들어집니다. 외부 오브젝트가 필요 없습니다. 시험 노선 `examples/routes/safety-test.route.json`(20 km, ATS → ATP → TVM430 구역)과 시험 열차 `examples/trains/test-emu`가 함께 들어 있습니다. 형식은 [docs/route-format.md](docs/route-format.md)에 있습니다.

```
./build/openTrainSim examples/routes/safety-test.route.json
./build/ots_check --safety examples/routes/safety-test.route.json examples/trains/test-emu obey examples/routes/safety-test.traffic.json
```

- **선로 설비:** 도상은 어깨가 둥글고 비탈 끝이 지면으로 퍼지는 자연스러운 단면입니다. 세 선로 이상에 걸치는 전차선 문형은 수원·병점 구내처럼 트러스 철골(격자 기둥과 상자형 트러스 보)입니다.
- **스크린도어와 역 설비는 노선이 그립니다:** 역에 `"screenDoors": true`를 적으면 열차 출입문을 따라 열리고 구동음과 닫힘 경고 차임이 납니다. 스크린도어·상태표시반·승강장조작반·LED 시계·열차 안내판·선번호표지·진로표시기의 모양은 게임이 아니라 노선이 모델로 놓습니다(자체 노선 `objects[]`, 세계 `objects.json`). 애니메이션 함수는 `platformdoors`(스크린도어 열림)와 `signalroute`(설정된 진로)를 읽습니다. 병점역 사진을 보고 만든 코레일 모델이 `examples/scenery/korail`에 있고, 부산~서울 세계가 씁니다. 세계를 컴파일할 때 패키지의 모델은 바이너리 묶음(`.otsassets`, 메시 데이터와 함수 바이트코드)으로 컴파일되어 파싱 없이 읽힙니다(텍스트 177 KB → 15 KB, `ots_check --compile <세계> --pack`이면 패키지에 넣음)([docs/route-format.md](docs/route-format.md) "오브젝트").
- **사진 텍스처와 녹음:** `tools/FetchAssets.sh`로 `data/assets/`에 받습니다(ambientCG CC0 쇄석·보도블록·콘크리트 텍스처, 공개 도메인 자동문 구동음; curl, unzip, ffmpeg 필요). 재배포하지 않으므로 저장소에는 없고, 없으면 생성한 텍스처와 합성한 소리를 씁니다.

### 실제 노선: 경부선 세마 ~ 화서

OpenStreetMap 선로 중심선과 DEM 표고를 측량해서 만든 실제 노선 `examples/routes/gyeongbu-sema-hwaseo/`가 있습니다. 12.7 km, 세마·병점·세류·수원·화서 5개 역, 4선(복복선)과 실제 지형을 갖췄습니다. 만드는 법과 정확도는 [docs/survey.md](docs/survey.md)에 있습니다.

```
./build/ots_survey examples/routes/gyeongbu-sema-hwaseo/survey.json
./build/openTrainSim examples/routes/gyeongbu-sema-hwaseo/gyeongbu-sema-hwaseo.route.json
```

### 실제 노선: 경부선 부산 ~ 서울 (철도 세계, 전 구간)

경부선 전 구간(441.7 km)을 OpenStreetMap 선로로 끊김 없이 이었습니다. 역 위치는 [위키백과 경부선 노선도](https://ko.wikipedia.org/wiki/틀:경부선_노선도)의 거리표와 맞춰 보았고, 승강장은 OSM 승강장 윤곽에서 그리고, OSM에 없거나 부족한 22개 역은 위키백과의 역별 승강장 구조로 배치합니다. 수도권 전철 승강장에는 코레일 스크린도어(상태표시반·승강장조작반 포함)가, 승강장마다 LED 시계와 열차 안내판이, 출발신호기에는 선번호표지가, 장내·출발신호기에는 진로표시기가 노선 모델로 놓입니다(`examples/scenery/korail`). 세계 패키지는 거시 시설 134개, 상세 부분 143개, edge 4,277, 승강장 308, 신호기 2,592, 연동 진로 3,233개이며, 부산 → 서울 운행 경로는 440.8 km입니다. 건물은 아직 대전조차장~서울 구간에만 있습니다. 만드는 법은 [docs/world-export.md](docs/world-export.md), 측량은 [docs/survey.md](docs/survey.md)에 있습니다.

```
./build/ots_check --compile examples/world/GyeongbuBusanSeoul.world.json
./build/openTrainSim examples/world/GyeongbuBusanSeoul.world.json --world-start kr.national.station.busan --train <열차 폴더>
./build/openTrainSim examples/routes/GyeongbuBusanSeoul/GyeongbuBusanSeoul.route.json --train <열차 폴더>   # 자체 노선(측량 결과)
```

### 거시 선로망: OSM 가져오기

`ots_osm_import`는 OpenStreetMap 추출에서 역·연결·노선으로 된 거시 선로망 패키지를 만듭니다. 견본은 병점–서울 일대(시설 83, 연결 88, 노선 13)의 `examples/world/GyeongbuOSM`입니다. 자세한 내용은 [docs/osm-import.md](docs/osm-import.md)에 있습니다.

```
./build/ots_osm_import examples/routes/gyeongbu-byeongjeom-seoul/osm.json --out examples/world/GyeongbuOSM --country kr --ns national --package gyeongbu_osm
./build/ots_check --macro examples/world/GyeongbuOSM --lang ko_kr
```

노선 파일에 `"packages"`와 역의 `"address"`를 적으면 HUD·관제센터·무전의 역 이름을 패키지 언어 파일에서 가져옵니다. `--lang en_us`로 영어 이름도 됩니다([docs/route-format.md](docs/route-format.md#표시-이름)).

### 상세 선로 세계 컴파일

콘텐츠 패키지의 시설·구간 상세 파일(위상, 선형, 경계 포트, 신호, 폐색, 진로, 승강장, 속성, 이정)을 하나의 선로 그래프로 컴파일합니다.
- 컴파일하면서 하는 일: 대체 구현 선택, 경계 포트 연결 검사, 거시 선로망과 대조
- 결과물: 캐시(`.otscache`)
- 컴파일한 그래프로 쓰는 도구: 경로 탐색(궤간·전철화·단방향 호환성), 연동(진로 경합·쇄정), CTC 배선도

예제는 가상 세계 `examples/world/ExampleWorld.world.json`입니다. 자세한 내용은 [docs/world-compile.md](docs/world-compile.md)에 있습니다.

세계 파일에 `drive`(출발·도착 선로 위치)를 적으면 게임이 그 경로를 노선처럼 달립니다. 경로의 선형, 속도 제한, 보안장치, 승강장(역), 신호, 옆 선로(측선·루프·복선)와 분기기, 갈라지는 지선이 컴파일된 세계에서 옵니다. `--world-start <역 주소>`를 주면 노선으로 옮기지 않고 세계를 그대로 달립니다(세계 모드: 골격만 두고 형상·장면·지형을 파티션별로 스트리밍, 세계 신호와 보안장치, 2D·웹 관제반의 진로·전철기, 경로 탐색으로 달리는 AI 열차와 단선 교행, 멀티플레이, 저장·불러오기). `--service <열차번호>`를 주면 운행시간표의 그 열차를 직접 시간표대로 운전합니다(운행 모드, [docs/traffic.md](docs/traffic.md#운행-모드-내가-한-열차를-시간표대로)). 시나리오 패키지로 서행·운휴·선형 교체를 적용할 수 있습니다([세계 달리기](docs/world-compile.md#세계-달리기)).

```
./build/openTrainSim examples/world/ExampleWorld.world.json
./build/openTrainSim examples/world/ExampleWorld.world.json --world-start zz.example.station.alpha --train examples/trains/test-emu   # 세계 모드
./build/openTrainSim examples/world/GyeongbuBusanSeoul.world.json --world-start kr.national.station.jochiwon --service 1172   # 운행 모드: 운행시간표의 한 열차를 직접 운전
./build/ots_check --world-route examples/world/ExampleWorld.world.json 경로.route.json
./build/ots_check --compile examples/world/ExampleWorld.world.json --cache cache --schematic board.svg --ref zz.example.line.main/main
./build/ots_check --compile examples/world/ExampleWorld.world.json --path "zz.example.station.alpha:edge.e2@100" "zz.example.station.bravo:edge.e4@100" --electric ac25k --signalling ats
./build/ots_check --world-selftest
```

## 다른 열차 (traffic.json)

노선에 여러 열차가 함께 달립니다. 모든 열차가 같은 폐색 구간을 쓰므로, 앞 열차가 있는 구간은 정지 현시가 되고 뒤 구간 신호가 차례로 바뀝니다. 노선의 `Route.RunInterval`(openBVE와 같은 선행 열차)을 읽습니다. 노선 옆 `<노선명>.traffic.json`에는 선행·후속 열차, 다른 차종, 출발 시각, 통과 운행을 적을 수 있습니다. AI 열차는 속도 제한, 신호, 시간표를 지키고 역에 정차합니다. 세계 모드에서는 연동장치에 진로를 요청해 진입 신호가 진행이 된 뒤에 지나갑니다(진로가 없는 곳은 관제 운전 허가). 자세한 내용은 [docs/traffic.md](docs/traffic.md)를 보세요. 예제는 `examples/traffic/`에 있습니다. **운행시간표**: 차종(`vehicles`), 운행 종류(`types`), 역(`stations`: 역마다 서는 운행 종류와 시각·승강장·대피선)과 운행(`services`: 열차번호, 종류, 첫 역 출발 시각, `repeat` 반복)을 적으면 운행마다 AI 열차가 생겨 그 시각대로 서고 떠납니다(경부선 세계 예제: 실제 열차번호·시각의 무궁화호·ITX-새마을과 1호선·화물). 대피선이 있는 역에서는 완행이 대피선에 들어가 급행을 먼저 보내고(역의 `"siding": true`, 또는 빠른 열차가 뒤에 오면 스스로), 단선에서는 반대 방향 열차(`"direction": "down"`)와 교행역에서 엇갈립니다(예제 `examples/world/Overtake`).

## 관제센터 (CTC)

`F7`을 누르면 노선 옆 철도교통관제센터 안으로 걸어 들어갑니다. 앞 벽의 대형표시반에 노선 배선도가 나오고, 폐색 구간 점유(적), 진로 설정(녹), 보류(황), 신호기 현시, 전철기 방향, 열차번호(열번창), 시계가 실시간으로 바뀝니다. 앞줄 가운데 콘솔의 진로 제어반 버튼을 눌러 출발 허가, 보류, 정지, 서행 지시, 전철기 전환, 일괄 정지를 합니다. 표시반의 선로를 클릭해 구간을 고를 수도 있습니다. 컴파일된 세계에서는 세계의 연동 진로를 설정·해정하는 버튼(경합·쇄정 검사)이 더 생깁니다. 멀티플레이에서 관제사로 접속하면 관제실에서 시작합니다. 건물과 관제실은 노선 데이터로 만들어지므로 따로 받을 에셋이 없습니다. 자세한 내용은 [docs/ctc.md](docs/ctc.md)를 보세요.

## 하늘과 시간 (물리 기반 하늘)

노선의 배경 이미지 대신, 날짜·시각·위치로 계산한 실제 하늘을 그립니다(`[sky]`, `enabled = 0`이면 openBVE 배경 이미지).

- **태양과 달:** 날짜(`date`, 비우면 오늘), 위도·경도(`latitude`, `longitude`), 표준시(`utcOffset`)로 위치를 계산합니다. 노선의 +z 방향이 북쪽이 아니면 `northAzimuth`로 돌립니다. 컴파일된 세계를 달릴 때는 위도·경도와 방위를 경로에서, 표준시를 `drive.utcOffset`에서 가져옵니다.
- **지구 곡률:** 먼 지형과 오브젝트가 실제처럼 지평선 아래로 내려갑니다(굴절 포함, 10 km에서 7 m). `[render] earthCurvature = 0`이면 평평하게 그립니다.
- **대기 산란:** Rayleigh·Mie·오존 단일 산란에 다중 산란 근사를 더했습니다. 지구 그림자 덕분에 노을 → 어두운 노을 → 시민·항해·천문 박명 → 밤이 순서대로 이어지고, 눈의 순응처럼 노출이 서서히 올라갑니다.
- **조명:** 태양(밤에는 달)의 방향과 색, 하늘빛, 안개 색이 같은 모델에서 나옵니다. 정오에는 노선 원래의 조명값 그대로입니다.
- **별:** NASA SVS Deep Star Maps 2020(적도 좌표)과 ESA Gaia EDR3 은하수 지도(은하 좌표)를 항성시에 맞춰 돌려 투영합니다. 에셋은 재배포하지 않으므로 `tools/FetchSky.sh`로 `data/sky/`에 받습니다(약 140 MB). 없으면 별 없이 하늘만 그립니다.

## 지형 (terrain.json)

노선 옆 `<노선명>.terrain.json`에 노선이 지도의 어디인지(역 이름 + 위도·경도)만 적으면, 실제 표고 자료로 선로 주변 지형을 만듭니다. 땅깎기와 흙쌓기, 갱구와 라이닝을 갖춘 터널, 고가 아래 골짜기, 바다도 만듭니다. 노선 오브젝트가 있는 폭만큼은 땅을 평평하게 두어 오브젝트가 묻히지 않습니다. 노선이 직접 그린 터널(`tunnel` 오브젝트)은 그 위만 지형으로 덮습니다. 표고 타일은 처음 한 번만 받아 캐시합니다. 자세한 내용은 [docs/terrain.md](docs/terrain.md)를 보세요. 예제는 `examples/terrain/`에 있습니다.

## 3D 운전실 (cab.json)

운전실은 3D 모델(glTF 2.0, `.glb`)로 만듭니다. Blender 등에서 운전실을 모델링해 내보내고, 열차 폴더의 `cab.json`에 노드 이름으로 레버, 노브, 버튼, 계기 바늘, 램프를 지정합니다. 스크립트 언어는 쓰지 않습니다. 각 부품은 모델에서 잡은 원점을 축으로 움직입니다. 마우스로 클릭, 드래그, 휠 조작을 하고, 가리킨 부품은 밝아지며 이름이 표시됩니다.

- 부품은 핸들, 역전기, 출입문, 기적, 보안 키, openBVE 명령에 연결할 수 있습니다.
- 계기 값과 램프 조건은 openBVE 함수식(panel.animated와 같은 문법)으로 쓰고, 복잡한 로직은 플러그인 값(`pluginState`)으로 받습니다.
- glTF 말고도 csv/b3d/x/.animated 파일을 부품 모델로 쓸 수 있습니다.

`cab.json`이 없으면 기존 panel.animated를 씁니다. API는 [docs/cab-api.md](docs/cab-api.md), 예제는 `examples/cab/`(`cab.json` + 시험용 모델 `desk.glb`, `--cab examples/cab/cab.json`)에 있습니다.

## 호환 범위

- **노선 (CSV)**: `$Include`(오프셋·가중치 랜덤 포함), `$Chr/$Rnd/$Sub/$If`, `With`, 트랙 위치 안정 정렬, 단위(UnitOfLength), 블록 길이. Track: Rail/RailStart/RailEnd/RailType, Curve(캔트), Pitch, Turn, Height(보간), Ground/Cycle, FreeObj(레일·지면), Wall/Dike, Pole, Form(승강장 변형 포함), Crack, Back, Fog, Brightness, Section/SigF, Limit, Sta/Stop. 지오메트리는 openBVE `ApplyRouteData`와 같은 식(블록 내 원호, 반각 회전, 보조 레일 방향)입니다.
- **오브젝트**: CSV/B3D 전체 명령, DirectX `.x` 텍스트(Frame 계층, 재질, 검정 투명), `.animated`(Include, States, Translate/Rotate/TextureShift 함수, 감쇠, RefreshRate). 함수 스크립트는 infix 전체(연쇄 비교 포함)를 바이트코드로 컴파일합니다.
- **열차**: `train.dat`(가속 곡선·지연·저크·제동통 압력·핸들·운전석·차량), `extensions.cfg`(차량 오브젝트·길이·축·연결기·반전), `panel.animated`(3D 운전실).
- **시뮬레이션**: 차량별 견인을 편성 질량으로 환산(openBVE와 동일), 주행/공기 저항, 구배, 제동통 압력 기반 감속, 폐색 구간 현시(인덱스·값 방식, 출발 신호 정지 유지, 모든 열차의 점유 반영), 역 정차 판정, 속도 제한, `Route.RunInterval`/`Train.Interval` 선행 열차(AI 운전).
- **사운드 (OpenAL)**: BVE4 `sound.cfg`(없으면 BVE2 기본 파일명), `train.dat` 모터음 테이블(P1/P2/B1/B2), 주행음·플랜지음(노선 `Train.Run/Flange`와 RailType), 분기기 통과음, 제동 완해·비상·제륜자, 출입문, 기적(단발/시작·반복·끝), 핸들·역전기·차단기·표시등·컴프레서, 노선 `Track.Announce`, 역 도착·출발 방송. 감쇠는 openBVE 식(반경 기반)이고, 가장 큰 소리 N개만 실제 음원에 배정하고 나머지는 가상 재생합니다. Ctrl+M(openBVE MISC_MUTE) 음소거, `[sound] volume`. openBVE에 없는 것: 터널·역 잔향(EFX, `[sound] reverb`), 운전실 안에서 바깥 소리 고역 감쇠(`[sound] cabMuffle`, 기본 0.3), 지나가는 열차의 도플러(`[sound] doppler`, 0이면 끔), 날씨·시각·선로 옆 환경을 따르는 공간 소리(바람, 비, 나뭇잎, 풀, 새, 풀벌레, `[sound] ambience`, 노선 옆 `*.ambience.json`, `docs/ambience.md`).
- **열차 플러그인**: `ats.cfg`의 openBVE .NET 플러그인(`OpenBveApi.Runtime.IRuntime`, 예: KTX ATP/TVM)을 별도 프로세스(`PluginHost.exe`, 리눅스는 Mono, Windows는 .NET Framework)에서 실행합니다. Elapse·핸들 오버라이드·`pluginState[]`·신호·비콘(`Track.Beacon/Transponder`)·보안 키(S, A1…L)·메시지·플러그인 사운드를 지원합니다. 빌드에 C# 컴파일러(`mcs` 또는 `csc`)와 openBVE의 `OpenBveApi.dll`이 필요합니다(`-DOTS_OPENBVE_DIR=`).
- **추가 키 설정**: 기본 키맵(또는 내 openBVE `controls.cfg`) 위에 열차 폴더의 `controls.cfg`·`*.controls`, 노선 옆 `<노선명>.controls`를 덧붙입니다(같은 키만 덮어씀).
- **텍스트 인코딩**: UTF-8/UTF-16 BOM 감지, 아니면 CP949(설정 가능)로 디코드. 윈도 경로는 대소문자를 무시하고 해석합니다.

## 렌더러와 메모리

| 기법 | 효과 (경부고속선 KTX123, 실측) |
|---|---|
| 오브젝트는 GPU에 한 번만 올리고 모든 배치를 인스턴싱 (openBVE는 배치마다 복제) | 426 km · 107,442 배치의 고유 지오메트리 전체가 ≈ 21 MB, 시야 내는 5–10 MB |
| 텍스처 BC1/BC3 블록 압축 + 밉맵(알파 가중, 투명 텍셀 색 번짐 방지, 알파테스트 커버리지 보존) | 시야 내 텍스처 142 MB (RGBA8였다면 992 MB, 약 7배 절감) |
| 24바이트 정점(옥타헤드럴 법선) + 16비트 인덱스(65535 초과 시 자동 분할) | 정점 메모리 ≈ 40% 절감 |
| 큰 정점/인덱스 힙 하나를 VMA 가상 블록으로 서브할당, 해제는 프레임 지연 | 메시당 VkBuffer/할당 없음 |
| 거리 기반 스트리밍 + LRU 퇴출, CPU 메시는 업로드 직후 해제 | 90 km 주행 중 VRAM 370–480 MB로 일정 |
| 파싱·디코드·압축은 워커 스레드, 메인은 프레임당 업로드 예산 안에서 복사만 | 300 km/h에서도 대기 0–1건, 끊김 없음 |
| 작업 우선순위 -1(즉시)~5: 운전 열차·운전실 0, 카메라 300 m 안 1, 시야 안 2, 시야 밖 한 단계 아래, 먼 선읽기 4~5. 선읽기는 워커 하나를 남겨 두고, 큐에 있는 작업은 보이면 우선순위가 올라감 | 로딩 화면은 시야 안(2)까지만 기다림 (1.9 → 1.6 s), 나머지는 주행 중 뒤에서 로드 |
| 배치는 블록 기준 float 상대좌표 + 쿼터니언(44 B), 행렬은 보이는 것만 카메라 상대로 계산 | 400 km 넘는 노선에서도 정밀도 문제 없음 |
| GPU 구동 장면: 정적 배치는 GPU 인스턴스 풀에 상주, 컴퓨트가 컬링·LOD·그림자 판정·반투명 정렬 후 간접 그리기. CPU는 움직이는 것만 다루고 그것도 다중 간접 그리기 | KTX123에서 수집 2.53 → 0.85 ms, 빌드 0.71 → 0.26 ms, 기록 2.46 → 0.36 ms(TAA, DLSS 자체 비용 제외) |
| 플러그인(호스트 프로세스) 왕복을 한 스텝 파이프라인으로(`OTS_PLUGIN_SYNC=1`이면 이전처럼 기다림) | 시뮬레이션 단계 왕복 대기 ≈ 1 ms/스텝 → 렌더링과 겹침 |
| 글꼴 커닝 쌍 캐시(stb_truetype가 GPOS 표를 매번 훑던 것) | HUD 0.85 → 0.51 ms |
| 레이 트레이싱 GI: 메시 힙을 그대로 BLAS 입력으로, TLAS는 GPU 장면 인스턴스 풀에서 컴퓨트가 씀(배치당 CPU 일 없음), 프로브는 차례가 된 것만(4·8·16프레임마다, 차례 목록으로 간접 디스패치), 프로브 값은 노출을 곱해 반정밀도에 | BLAS 12 MB(경부선 세계 ≈ 200 MB), GI 패스 ≈ 1.4 ms + 셰이딩 ≈ 0.4 ms (RTX 5070, 1600×900 DLSS 품질) |
| 엔진 후처리 파이프라인(README 순서): 렌더 해상도 HDR + 깊이 + 모션벡터 → DLSS SR/DLAA 또는 TAA/FSR 1/SSAA → 출력 변환(+FXAA) → UI → DLSS 프레임 생성 | 설정창에서 즉시 전환, DLSS 불가 GPU는 FSR/TAA로 대체 |

## 멀티플레이와 무전

시뮬레이션은 전용 스레드에서 60 Hz 고정 스텝으로 돌고(렌더링의 기록·제출과 겹침), 화면은 두 스텝 사이를 보간해서 그립니다. 같은 입력이면 결과가 같습니다(`ots_check --determinism`).

**서버:** `ots_server --route <노선.csv> [--port 9300] [--name 서버이름] [--identity 폴더]`
- 전송은 QUIC(ngtcp2) 위의 TLS 1.3(BoringSSL)입니다.
- ECH(Encrypted Client Hello)로 접속하는 서버 이름까지 암호화합니다.
- 첫 실행 때 인증서와 ECH 키를 만들고, ECH 키는 7일마다 바꿉니다(직전 키도 받아 줍니다).
- 비밀번호는 `OTS_SERVER_PASSWORD` 환경변수로 줍니다.
- 시작하면 초대 링크 `ots://주소:포트/이름?fp=<인증서 지문>&ech=<ECH 설정>`을 출력합니다.
- 콘솔에서 관제 명령을 내릴 수 있습니다: `hold|proceed|stop|clear <구간>`, `limit <구간> <km/h>`.

**접속:** `openTrainSim <노선.csv> --connect "<초대 링크>" --name <이름> [--dispatcher]`
- 비밀번호는 `OTS_PASSWORD` 환경변수로 줍니다.
- 인증서 지문이 다르면 접속하지 않습니다. ECH 설정이 맞지 않으면 평문으로 되돌아가지 않고, 서버가 알려 주는 새 설정으로만 다시 접속합니다.
- 서버는 같은 노선(파일 해시, 컴파일된 세계는 `infraHash`와 경로)인지, 열차 상태가 물리적으로 가능한지(순간이동, 과속) 검사합니다.
- 관제 지시는 관제사 역할만 내릴 수 있습니다.
- 다른 플레이어의 열차는 받은 상태를 100 ms 뒤에서 보간해 그립니다.

**무전 절차:** 출발 허가 요청, 신호 확인, 정지·서행 지시, 지시 해제, 고장 보고. 절차는 `content/radio/procedures.ko.json`의 상태 기계로 정의합니다.
- 관제 측 말은 `phrases.ko.json`의 여러 문형 가운데 최근에 쓰지 않은 것을 골라 만듭니다.
- 음성:
  - 관제 음성은 sherpa-onnx와 Supertonic-3 한국어 모델로 합성합니다. 열차 번호는 무전처럼 한 자리씩("일공일") 읽습니다.
  - 합성한 음성에는 무전기 필터를 씌웁니다: 300–3400 Hz 대역, 포화, 송신음, 로저 비프, 스켈치 꼬리.
  - 합성 결과는 디스크에 캐시합니다. `data/voice/clips/<문장>.wav`가 있으면 합성 대신 그 녹음을 씁니다.
  - 기관사가 G를 누르고 말하면 whisper.cpp(large-v3-turbo, GPU)가 받아 적습니다. 지금 절차가 기대하는 문형을 초기 프롬프트로 넘깁니다. 음성 인식은 기본으로 꺼져 있습니다(GPU 메모리 약 1.5 GB): `[radio] speechRecognition = 1`로 켭니다. 꺼져 있으면 무전은 키와 글자로 응답합니다.
  - 받아 적은 문장은 아래 NLP로 이해합니다.
  - 음성 구성요소는 `tools/FetchVoice.sh`로 `data/voice/`에 받습니다. 없으면 무전은 글자와 키 응답으로만 동작합니다.
- 멀티플레이 음성 채팅: PTT 음성을 Opus(16 kbit/s, 20 ms)로 QUIC 데이터그램에 실어 보냅니다.
  - 서버가 같은 무전 채널의 다른 플레이어에게 중계합니다.
  - 받는 쪽은 지터 버퍼로 순서를 맞추고, 잃은 프레임은 메우고, 무전기 필터를 씌워 재생합니다.
- 관제 콘솔(`--dispatcher`): 노선 막대 그림, 열차마다 위치·속도·구간, 출발 허가·보류·정지·서행·해제 버튼.
  - 관제사가 말로 지시하면 인식된 지시가 화면에 뜹니다. U를 누르면 송신합니다.
- 사람 관제사가 없으면 AI 관제가 열차 상황(시각표, 앞 구간 점유)을 보고 허가하거나 보류합니다.
- 기관사의 말은 LLM 없이 규칙과 사전(`content/nlp/ko/`)으로 이해합니다.
  - 한글 숫자를 숫자로 바꿉니다.
  - 조사와 어미를 최장일치로 떼어냅니다.
  - 유의어를 묶고, 자모 편집거리로 오인식을 보정합니다.
  - 지금 절차가 기대하는 의도만 놓고 점수를 매깁니다.
- 검사:
  - `ots_check --nlp`: 문장 코퍼스와 문형 은행 전체
  - `ots_check --radio <노선> <열차>`: 출발 허가 교신이 신호를 여는지
  - `ots_check --net-selftest`: QUIC·ECH·Retry·인증서 고정
  - `ots_check --net-session <노선> <열차>`: 서버와 클라이언트 3개
  - `ots_check --voice`: 기관사 문형 전체를 합성 → 인식 → 의도 판정
  - `ots_check --net-voice <노선> <열차>`: 음성 채팅으로 보낸 관제 지시를 받는 쪽에서 인식
  - `ots_check --tts "<문장>" out.wav`, `ots_check --stt <파일.wav>`
  - 게임 안 자동 시험: `OTS_RADIO_TEST=1`이면 기관사 말을 합성해 마이크 입력처럼 인식기에 넣습니다.

## 구조

문서는 [위키](https://jwyoon1220.github.io/openTrainSim/)로 볼 수 있습니다(`docs/`에서 자동 생성, 만드는 법은 [docs/README.md](docs/README.md) "위키"). 문서 전체 목록은 [docs/README.md](docs/README.md), 코드 구조 설명은 [docs/architecture.md](docs/architecture.md)에 있습니다.

```
engine/                phx 엔진 (수정됨)
  phx/abi                [추가] 런타임 C ABI 헤더(OSAL, 부팅, 커널, 모듈, 핸들, 스케줄러, IPC, 진단, 메모리·GC, 서비스)
  phx/boot               [추가] 부트로더 phxboot
  phx/osal               [추가] OSAL 백엔드(Linux 검증, Windows 작성, Darwin 뼈대): 동적 phxosal과 정적 phx_osal_static, 가상 메모리·보안 난수(phx_osal_vm, 힙도 씀)
  phx/kernel             [추가] 커널: 스케줄러(JobSystem 위), 스레드 관리, IPC, 진단, 메모리, 관리 힙·GC
  phx/memory             [추가] 범용 힙(jemalloc 설계 직접 구현, 하드닝, 메모리 디버거), 객체 풀, 선형·이중 버퍼 할당자, ECS 청크
  phx/executive          [추가] 객체·핸들, 모듈, 서비스, 자원 관리
  phx/host               [추가] 엔진·앱이 OS에 닿는 유일한 길(커널의 OSAL 또는 정적 백엔드)
  phx/gpu/BlockCompress  [추가] 밉맵 + BC1/BC3 압축
  phx/gpu/Upload         [추가] 프레임 단위 스테이징 업로드 큐, 원소 단위 GPU 힙
  phx/gpu/RenderGraph    [추가] 패스·이미지 상태 추적, 자동 배리어
  phx/audio/AudioSystem  [수정] EFX 잔향(터널·역), 운전실 차폐, 도플러
  phx/gpu/Resources      [수정] 바인드리스 16384 슬롯 + 슬롯 할당기(지연 재사용), MSAA/A2C/전면 방향/블렌드 모드
  phx/gpu/VulkanContext  [수정] descriptorBindingUpdateUnusedWhilePending
  phx/gpu/Textures       [수정] BMP/GIF/TGA 디코드
src/util     인코딩, 경로 해석, 설정, 스레드풀(커널 스케줄러 어댑터)
src/bve      노선/오브젝트/열차/컨트롤 파서, 함수 스크립트
src/sim      열차 물리, 시뮬레이션(시각·신호·역), AI 열차(traffic.json)
src/safety   내장 열차방호장치: Safety(지상설비 뷰·차상 묶음·설정), Ats, Tvm430, Atp
src/route    자체 노선 형식(.route.json) → Route, 절차적 선로·신호기·승강장, 절차 구조물 라이브러리(AssetLibrary: 교량·방음벽·갱문·역사·건널목·라이닝), 컴파일된 세계의 경로 → 자체 노선(WorldRoute)
src/content  콘텐츠 패키지: 주소, 원본(디렉터리·ZIP·메모리), 매니페스트·의존 순서, 거시 선로망, 세계 설정
src/i18n     표시 이름 카탈로그(lang/<언어>.json)
src/rail     선로 모델: 위상, 좌표·선형, 세계 컴파일러, 캐시·해시·저장, LRS, 경로 탐색, 연동, 배선도
src/terrain  DEM 지형: Geo(지도 맞춤·DEM 타일), Track(선로 공간 색인), Model(노반·높이·터널/교량 판정), Mesh(타일·라이닝·갱구), Terrain(설정·조립)
src/render   렌더러(겉: Renderer, 안: RenderDevice·RenderTargets·ScenePipelines·SceneStreamer·DynamicScene·FrameLighting·FrameArena·FrameRecorder·FrameView), 텍스처(밉 스트리밍)/재질/메시 캐시(자동 LOD·디스크 캐시), GPU 장면(컬링·Hi-Z), 레이 트레이싱 장면(BLAS·TLAS)과 전역 조명(프로브 볼륨), 눈의 적응, 하늘빛(IBL), 광원 목록, HUD
src/sky      물리 기반 하늘: 천체 위치(Astronomy), 대기 산란(Atmosphere), 별·은하 지도(OpenEXR)
src/cab      3D 운전실 (cab.json: glTF 노드 → 레버/버튼/계기/램프, 마우스 조작, 열차 바인딩)
src/audio    소리: 열차음(sound.cfg), 공간 음향 지도(터널·역 잔향), 공간 소리(바람·새 합성), VVVF 합성, 마이크 입력
src/ctc      관제센터: 건물·관제실·대형표시반·진로 제어반
src/net      멀티플레이: TLS(BoringSSL, ECH), QUIC(ngtcp2), 프로토콜, 세션, 음성 전송
src/radio    관제 무전 절차(JSON 상태 기계)
src/voice    음성: STT(whisper.cpp), TTS(문형 조합 + 신경망 합성), 규칙 기반 한국어 NLP
src/platform Windows 리소스(앱 매니페스트, 아이콘)
src/game     게임 루프, 카메라, 입력(키보드·마우스·게임패드), 메뉴, 설정 화면, 관제 콘솔
shaders/     자체 셰이딩: PBR 메시(불투명/블렌드, 레이 쿼리 램프 그림자 MeshRT), GPU 컬링·정렬(Cull/BlendSort), Hi-Z, 하늘·IBL(EnvSky/EnvFilter/EnvSH), 광원 컬링, 레이 트레이싱 인스턴스(RayInstances), GI 프로브(GIScroll/GITrace/GIUpdate), 눈의 적응(Exposure), 강수, 톤매핑(AgX)
tools/Check.cpp       ots_check: 헤드리스 검사(노선·오브젝트 파싱, 주행·보안장치·AI 열차 시험, 자가 시험, 화면 비교 --image-diff, 세계 컴파일은 CheckWorld.cpp)
tools/Editor.cpp      ots_editor: 브라우저 노선 편집기
tools/WorldEditor.cpp ots_world_editor: 브라우저 세계(역 구내) 편집기 (페이지: tools/WorldEditorPage.inc)
tools/visual-regression.sh  화면 회귀(tests/visual 기준 이미지와 SSIM 비교)
tools/Server.cpp      ots_server: 멀티플레이 서버
tools/Survey.cpp      ots_survey: GIS 측량 → 노선·지형
tools/OSMImport.cpp   ots_osm_import: OSM → 거시 선로망 패키지
tools/WorldExport.cpp ots_world_export: 측량한 노선 → 철도 세계 상세 패키지
tools/Phxctl.cpp      phxctl: 실행 중인 PHX 런타임 진단
tools/PluginHost/     C# 플러그인 호스트(openBVE ATS 플러그인)
tools/DebateArena/    Claude Code와 Codex CLI 토론 대시보드(별도 CMake 프로젝트, 게임과 무관)
tools/DocsSite.py     문서 위키 빌드 훅(mkdocs.yml, 의존성은 tools/DocsRequirements.txt)
tools/Fetch*.sh       음성 모델·하늘 지도·외부 에셋 내려받기(data/)
content/     무전 문형·절차(radio)와 한국어 NLP 사전(nlp)
examples/    예제: 노선(routes), 철도 세계(world), 설비 모델(scenery), 열차(trains), 운전실(cab), AI 열차(traffic), 지형(terrain), 구동음(vvvf), 게임패드 설정(gamepad.json)
tests/       단위 시험, 스트리밍·진단 스크립트, 화면 회귀 기준 이미지(visual)
cmake/       CMake 모듈(네트워크, 음성)과 MinGW 툴체인
third_party/ 저장소에 포함한 외부 헤더(cgltf, sherpa-onnx)
docs/        문서(계획은 docs/plans/, JSON 스키마는 docs/schema/)
```

노선 편집: `ots_editor <노선.route.json>`(브라우저 편집기, `docs/route-format.md` "브라우저 편집기"). 세계 편집: `ots_world_editor <세계.world.json>`(역 구내 배선·승강장·신호기·분기기 번수·절연구간·오브젝트·스크린도어를 끌어서 고치고 폐색을 계산, `docs/world-editor.md`). 개발용 옵션: `--cook`(노선·열차의 메시·텍스처 디스크 캐시를 미리 채우고 끝냄), `tools/visual-regression.sh`(화면 회귀), `--trace out.json`(프레임 단계·GPU 패스 기록, chrome://tracing), `--weather <날씨>`, `[render] shaderReload = 1`(셰이더 핫 리로드), `--aa dlss-quality`, `--fg 1`, `--frames N --screenshot out.png`(N프레임 후 종료하며 저장), `--camera exterior:거리,yaw,pitch | cab:yaw,pitch | track | fly | fly:옆,높이`(`fly`: 내 열차 없이 자유 시점으로 날아다님. WASD, 위·아래 이동 키, Shift 빠르게. `fly:12,1.6`은 시작 지점 선로 오른쪽 12 m, 높이 1.6 m에 서서 선로를 봄: 지나가는 열차 관전. `fly:20,2.5,track`은 그 자리에서 가장 가까운 AI 열차의 첫 량을 줌으로 당겨 따라가다가, 첫 량이 지나간 곳에서 멈춤: openBVE F3 같은 선로변 카메라), `--autopilot`, `--timefactor N`, `--cab <cab.json|none>`, `--cab-click u,v,프레임`(운전실 요소 클릭 시험, u·v는 -1~1). `ots_check route.csv [--objects]`, `ots_check --dump file.csv`, `ots_check --selftest`, `ots_check --sounds <열차 폴더>`, `ots_check --traffic <노선> <열차 폴더> <traffic.json> [분] [stay|drive|absent]`, `ots_check --world-traffic <세계> <열차 폴더> <traffic.json> [분] [시작 시설]`, `ots_check --terrain <노선> <terrain.json> [타일 수]`(지형을 화면 없이 만들고 메시 생성 시간과 체크섬 출력). `ots_check --safety <노선> <열차 폴더> <obey|ack|ignore|redpass> [traffic.json|none] [분]`(내장 보안장치 시나리오). `--traffic <파일|none>`, `--terrain <파일|none>`, `--ctc-web <포트>`(웹 관제반, `docs/ctc.md`), `--time HH:MM[:SS]`(시작 시각), `--service <열차번호>`(세계 모드에서 운행시간표의 한 열차를 직접 운전), `--lang <ko_kr|en_us…>`(패키지 역 이름의 언어). 환경변수: `OTS_TRAFFIC_TRACE=1`(AI 열차 정지 이유), `OTS_TERRAIN_DEBUG=1`(터널 목록·높이 계산), `OTS_START_TRACK=<m>`(그 거리정에서 시작), `OTS_DOORS=<left|right|both>`(시작하자마자 그쪽 출입문 열기, 스크린도어 스크린샷), `OTS_NO_EXTERNAL_ASSETS=1`(`data/assets` 안 씀, 화면 회귀), `OTS_PLUGIN_TRACE=1`(비콘·pluginState 변화 로그), `OTS_AUTOPILOT_OVER=<km/h>`(자동운전 과속 테스트), `OTS_SOUND=1`(스크립트 실행에서도 소리), `OTS_GI_DEBUG=1`(BLAS·눈 적응·GI 시간), `PHX_NO_RAY_QUERY=1`(레이 쿼리 없는 GPU처럼).

## 아직 없는 것

- sound.xml(차량별 XML 사운드), 서스펜션음, Track.Doppler, Win32 네이티브 플러그인(ATS DLL)
- 2D 계기판(panel.cfg / panel2.cfg) — 3D 운전실(panel.animated)만 그립니다
- BVE4 이미지 신호기, 동적 배경(XML), RW 형식 노선, .3ds/.mqo 오브젝트, TFO(타 열차)
- AI 열차의 주행음, 대피선이 여럿인 역의 수용량
- 멀티플레이: 서버의 AI 관제(사람 관제사가 없으면 각 클라이언트의 AI 관제가 자기 열차에만 적용), 장시간 접속 시 틱 재동기화
- Windows용 음성 라이브러리 배포(sherpa-onnx DLL, whisper DLL 복사)
- 세계 모드(컴파일된 세계를 그대로 달리기)의 관제센터, 지형, 열차방호장치 지상 정보, 원격 열차 위치, 저장([철도 세계 이전 계획](<docs/plans/[진행] 철도 세계 이전.md>))

`data/`의 경부고속선 애드온은 원작자 약관상 재배포 금지라 저장소에서 제외(`.gitignore`)했습니다.

## 라이선스

GNU General Public License v3.0 이상(`LICENSE`). 사용한 서드파티 라이브러리와 각 라이선스는 `THIRD_PARTY_NOTICES.md`를 보세요. 노선·열차·플러그인 애드온은 각 원작자의 것이며 이 라이선스의 대상이 아닙니다.

개발 도구로 Claude Code와 Codex의 토론을 관전하는 로컬 대시보드 [AI Debate Arena](tools/DebateArena/README.md)를 사용할 수 있습니다.
