# openTrainSim 구조 설명

openTrainSim은 openBVE와 호환되는 철도 시뮬레이터입니다. C++20으로 쓰였고, 직접 만든 Vulkan 엔진(phx) 위에서 돌아갑니다.
이 문서는 코드 전체를 계층별로 설명합니다. 파일 형식과 기능별 세부 사항은 같은 폴더의 다른 문서가 다룹니다. 문서 목록은 [`docs/README.md`](README.md)에 있습니다.

```
engine/phx/   범용 Vulkan 엔진 (철도와 무관)
src/          게임 본체
content/      JSON 콘텐츠 (무전 절차, 한국어 NLP 사전)
tools/        서버, 검사 도구, PluginHost(C#), 음성 모델 내려받기
tests/        NLP 말뭉치
data/         노선·열차 애드온 (재배포 금지, 커밋하지 않음)
```

런타임은 C++와 C# 플러그인 호스트 두 가지뿐입니다. 스크립트 언어는 쓰지 않고, 콘텐츠는 JSON으로 씁니다.

---

## 1. 엔진 `engine/phx/`

엔진은 런타임 계층(OS를 본뜬 부트로더·OSAL·커널·Executive, [engine-kernel.md](engine-kernel.md))과 그 위의 서브시스템 라이브러리로 나뉩니다. 서브시스템 쪽은 아래 계층이 위 계층에 의존하지 않도록 나눴습니다.

- **실행 경로:** `phxboot`(게임에서는 `openTrainSim`) → `phxosal` → `phxkernel` → 앱 모듈(`libOpenTrainSim`)
- **OS 접근:** 엔진과 앱은 OS에 `phx::host::osal()`로만 닿습니다.
- **런타임 밖의 도구:** 정적 OSAL 백엔드(`phx_osal_static`)를 씁니다.

```
core → platform → gpu → render / ui → (게임)
           jobs, audio는 독립
```

### 1.1 core
- **`Types.hpp`:** 짧은 타입 이름(`u8`, `u32`, `f32`…)과 `kCacheLine`(64바이트)을 정의합니다.
- **`Log`:** `log::info("{}", x)` 형식의 로그입니다. 각 줄 앞에 프로그램 시작 후 경과 초를 붙입니다.
- **`PNG`, `WAV`:** 스크린샷 저장과 사운드 파일 읽기를 합니다.
- **`TripleBuffer`:** 쓰는 스레드와 읽는 스레드 사이에서 잠금 없이 최신 값을 넘깁니다.

### 1.2 platform
- **`Window`:** GLFW를 감쌉니다.
  - 콜백으로 들어온 입력을 `InputEvent` 목록에 모아 두고, 게임이 프레임마다 `drainInput()`으로 가져갑니다.
  - 마우스 좌표는 프레임버퍼 픽셀로 바꿔서 줍니다. 그래서 HiDPI 화면에서도 클릭 위치가 맞습니다.
  - 보더리스 전체 화면, 최대화, 커서 가두기, 주사율 조회를 맡습니다.
- **`UIInput`:** GLFW 이벤트를 UI 라이브러리로 넘기는 연결부(`feedUi`)입니다. 이 파일 덕분에 UI 라이브러리는 GLFW를 모릅니다.

### 1.3 gpu

**`VulkanContext`**
- 인스턴스, 서피스, 장치, 큐, VMA 할당기를 만듭니다.
- 기준은 Vulkan 1.3이고 다음 기능을 필수로 씁니다.
  - dynamic rendering: RenderPass와 Framebuffer 객체 없이 그립니다.
  - synchronization2
  - timeline semaphore
  - descriptor indexing
  - buffer device address
- 그래픽스, 비동기 컴퓨트, 전송 큐를 찾습니다. 전용 큐가 없으면 그래픽스 큐를 함께 씁니다.
- `GpuCaps`에 VRAM 크기, mesh shader 지원, 메모리 예산 조회, NVIDIA Reflex 지원 여부를 기록합니다.
- 하드웨어 레이 쿼리(`VK_KHR_acceleration_structure` + `VK_KHR_ray_query`)가 있으면 켜고 `GpuCaps::rayQuery`에 적습니다(가속 구조 스크래치 정렬도 함께). `PHX_NO_RAY_QUERY=1`이면 있어도 끕니다(대체 경로 시험).

**`Swapchain`**
- `PresentPolicy`는 Vsync(FIFO), LowLatency(MAILBOX), Uncapped(IMMEDIATE) 세 가지입니다.
- `renderFinished` 세마포어를 이미지마다 따로 둡니다.

**`Resources`와 Bindless**
엔진 설계의 중심입니다.
- 디스크립터 세트는 **하나**뿐입니다. 안에 든 것은 다음과 같습니다.
  - 텍스처 배열 `gTextures[16384]`
  - rgba16f 스토리지 이미지 배열
  - r32f 이미지 배열
- 셰이더는 `texture(gTextures[번호], uv)`처럼 번호로 텍스처를 꺼냅니다.
- 버퍼는 디스크립터를 쓰지 않습니다. 64비트 GPU 주소를 128바이트 push constant로 넘깁니다.
- 그래서 모든 파이프라인이 레이아웃 하나를 공유합니다. 그리기 사이에 상태를 바꿀 일이 거의 없고, 인스턴싱이 쉬워집니다.
- 슬롯 번호 관리:
  - `allocateSampled()`가 빈 번호를 줍니다.
  - 1000–1023번은 엔진 후처리용으로 예약돼 있습니다(`PostSlots.hpp`).
  - 반납한 번호는 `retireFrame()` 3번이 지나야 다시 씁니다. GPU가 아직 그리고 있는 프레임이 그 번호를 읽을 수 있기 때문입니다.
- 샘플러는 두 종류입니다.
  - `setMaterial`: 반복 주소 지정, 16× 비등방 필터
  - `setMaterialClamped`: 가장자리 고정. UI와 계기판에 씁니다.

**`Upload`: 버벅임 없는 스트리밍**
- **`UploadQueue`**
  - 진행 중인 프레임마다 영구 매핑된 staging 영역을 하나씩 둡니다.
  - 그 프레임의 fence를 기다린 뒤(`beginFrame`) 영역을 다시 씁니다.
  - 프레임당 업로드 예산(`uploadMBPerFrame`)과 시간 예산(`streamBudgetMs`, 기본 2 ms: 새 이미지·메시를 상주시키는 CPU 시간)이 있습니다. 큰 노선도 여러 프레임에 나눠 올립니다. 로딩 화면은 시간 예산 없이 올립니다.
  - 예산이 차면 `false`를 돌려주고, 호출한 쪽이 다음 프레임에 다시 시도합니다.
- **`GpuHeap`**
  - 큰 VRAM 버퍼 하나를 VMA virtual block으로 나눠 씁니다.
  - 메시마다 VkBuffer를 만들지 않습니다.
  - 해제는 진행 중인 프레임이 모두 끝난 뒤로 미룹니다.

**`Textures`, `BlockCompress`**
- 잡 시스템으로 JPG/PNG를 병렬 디코딩하고, 밉맵 체인을 만듭니다.
- BC1(불투명)과 BC3(알파)로 압축해 VRAM을 4–8배 아낍니다.
- 파일이 없으면 4×4 회색 텍스처로 대신합니다.

**`GPUProfiler`**
- 타임스탬프 쿼리로 패스별 GPU 시간을 잽니다. 결과는 Ctrl+X 프로파일러에 나옵니다.
- 통합 프로파일러가 trace 모드일 때는 패스 구간을 CPU 시계 위로 옮겨 타임라인의 "GPU queue" 줄에 넣습니다. 업로드는 HUD가 순서로 읽는 패스 목록 밖의 보조 구간(`beginSide`)으로 재서 "GPU uploads" 줄에 넣습니다. `VK_KHR/EXT_calibrated_timestamps`가 있으면 보정 쌍으로 옮기고, 없으면 읽어 들인 시각으로 추정합니다(`calibrated()`). 결과는 프레임 슬롯의 펜스가 지난 뒤에 읽으므로 렌더링 경로에 대기를 넣지 않습니다([engine-kernel.md](engine-kernel.md) "프로파일러").

### 1.4 render
엔진에는 장면 렌더러가 없습니다. 장면 렌더러는 게임 쪽 `src/render/`에 있고, 엔진은 그 장면에 붙이는 부품을 제공합니다.
- **`AntiAliasing`**
  - FXAA, TAA, SSAA를 처리합니다.
  - TAA는 Halton(2,3) 수열로 카메라를 서브픽셀만큼 흔들고, 모션 벡터로 이전 프레임과 섞습니다.
- **`Upscaler`**
  - NVIDIA DLSS와 DLAA를 NGX SDK로 직접 부릅니다. 리눅스에는 Streamline이 없어서입니다.
  - 입력은 HDR 색, 역Z 깊이, 모션 벡터, 지터입니다.
  - RTX가 없으면 실행 중에 FSR이나 TAA로 내려갑니다.
  - FSR 1은 확대(`FSREASU.comp`)와 선명화(`FSRRCAS.comp`) 두 컴퓨트 셰이더입니다.
- **`Bloom`:** 화면을 여러 단계로 줄였다가 다시 키우면서 밝은 부분을 번지게 합니다.
- **`ShadowCascades`**
  - 태양 그림자용 캐스케이드 섀도맵입니다.
  - 카메라 가까이는 촘촘하게, 멀리는 성기게 구간을 나눕니다.
  - 텍셀 단위로 정렬해서 카메라가 움직여도 그림자 가장자리가 떨리지 않습니다.
- **`UIRenderer`:** DWM의 합성 결과(`ui::Composition`)를 그립니다.
  - `upload`: 슬롯이 아직 갖지 않은 합성 리비전일 때만 정점을 복사합니다. 표면 창의 GPU 이미지를 만들고, 합성에서 빠진 표면은 마지막으로 쓴 프레임의 펜스가 지난 뒤 해제합니다.
  - `prepare`: 폰트 아틀라스에서 새로 그려진 줄만 GPU로 복사하고, 내용이 바뀐 표면만 다시 그립니다.
  - `record`: 아래에서 위로 그립니다. 정점마다 클립 사각형과 텍스처 번호가 들어 있어서, 직접 경로의 창은 모두 그리기 호출 하나로 끝납니다. 표면 사각형은 미리 곱한 알파 파이프라인으로 그립니다.

- **`UIPresenter`:** UI만 있는 화면(메인 화면, 도구, 데모)을 띄웁니다. 스왑체인, 커맨드 버퍼, 동기화, 창 크기 변경 처리를 맡고, 게임의 메인 화면과 `UIDemo`가 함께 씁니다.

### 1.5 ui
자바 Swing 방식의 retained-mode UI입니다. 메인 화면, 설정 창, 관제 콘솔을 이걸로 만들었습니다.
- **창 시스템과 DWM**(`docs/engine-kernel.md` "창 시스템과 DWM"):
  - `UI`가 창 관리자입니다. 창은 `HWindow` 핸들이고 `createWindow(WindowDesc)`로 만듭니다(역할: 위젯 창, 팝업, 콜백으로 그리는 Overlay, 네이티브 창). 수명, 쌓기 순서(레이어), 포커스, 캡처, 모달, 팝업, 입력 라우팅을 맡고 GPU는 만지지 않습니다.
  - `Compositor`가 DWM입니다. 창마다 합성 노드와 도형 캐시를 두고, 무효화된 창만 다시 만들고, 옮기기만 한 창은 캐시를 옮겨 쓰고, 바뀐 것이 있을 때만 합성합니다. 기본은 직접 경로이고, `WindowFlags::Surface` 창은 자기 GPU 이미지에 그립니다.
  - `addWindow`와 `UI::build`는 이전 API를 위한 어댑터입니다.
- **구조:** `UI`(창 관리자) → `Window` → `Container`/`Component` 트리입니다.
  - 배치는 `LayoutManager`가 맡습니다: Border, Flow, Grid, Box, Form.
- **위젯:** Label, Button, CheckBox, RadioButton, Slider, ComboBox, TextField, ScrollPane, TabbedPane, Separator.
- **이벤트**
  - 히트 테스트로 대상 컴포넌트를 찾아 `onMousePress` 같은 함수를 부릅니다.
  - 포커스, Tab 순환, 모달 창, 창 드래그를 처리합니다.
  - 입력 함수가 `true`를 돌려주면 UI가 그 입력을 썼다는 뜻입니다. 게임은 그 입력을 조작으로 처리하지 않습니다.
- **그리기**
  - DWM(`Compositor::update`)은 바뀐 창만 정점을 다시 만듭니다.
  - `repaint()`는 "그 창을 다시 그려야 함", `revalidate()`는 "그 창의 배치를 다시 계산해야 함" 표시입니다. 다른 창은 건드리지 않습니다.
- **`Painter`**
  - 사각형, 그라디언트, 이미지, 둥근 사각형, 원, 호, 부채꼴, 선, 다각형, 텍스트를 그립니다.
  - 벡터 도형은 가장자리에 1픽셀 커버리지 띠를 붙여, MSAA 없이도 매끄럽습니다.
  - 클립은 스택으로 관리합니다.
- **`Font`**
  - stb_truetype로 필요한 글자만, 필요한 크기로 2048² 아틀라스에 그립니다.
  - 폰트 대체 체인이 있습니다. 라틴 폰트에 없는 한글은 CJK 폰트에서 가져옵니다.
  - 폰트가 하나도 없으면 비트맵 글꼴을 쓰는데, 이때는 ASCII만 나옵니다.
- **`Theme`:** 색, 글자 배율, 모서리 반경, 여백을 모아 둔 구조체입니다.

### 1.6 jobs
- **스레드 배치:** 0번은 감독(메인), 1번은 렌더, 2번부터는 워커입니다.
- **작업 분배:** 워커마다 우선순위별(Critical, Normal, Background) **Chase–Lev work-stealing 덱**을 가집니다. 할 일이 없으면 다른 워커의 덱에서 잠금 없이 가져옵니다.
- **`Job` 구조체**
  - 캐시 라인에 맞춰 정렬해 거짓 공유를 막습니다.
  - 96바이트 payload에 람다를 직접 담으므로 힙 할당이 없습니다.
  - 풀에서 침입형 free-list로 꺼내 씁니다.
- **`Counter`:** 기다리는 작업은 카운터에 매달아 두고, 스레드를 막지 않습니다.
- **감독 스레드:** `kSupervisorSafe` 표시가 있고 예상 비용이 이번 틱에 남은 시간 안에 드는 작업만 돕습니다.

### 1.6.1 memory
할당자 층입니다. 자세한 내용은 [engine-kernel.md](engine-kernel.md) 6.8 "메모리와 GC"에 있습니다.
- **`Heap`(`phxheap` 공유 라이브러리):** 범용 힙. jemalloc 설계(크기 등급, 아레나·빈·슬랩, 스레드 캐시, decay purge)를 직접 구현했고 Linux에서는 프로세스의 `malloc`·`new`입니다. OS 메모리는 OSAL 가상 메모리에서 받습니다. 하드닝(카나리·슬랙, 대역 밖 생존 비트, safe-linking, 가드 페이지, 무작위 순서, 단계 2의 격리·독)과 메모리 디버거(태그, 카운터, 호출 스택 추적, 핫스팟)가 들어 있습니다.

노선·지형·열차 데이터 준비 중에는 메인 스레드가 임시 로딩 창의 이벤트를 처리하고 별도 스레드가 콘텐츠를 읽습니다. 임시 창은 OpenGL 2.1 컨텍스트를 사용하며 생성에 실패하면 콘텐츠를 동기로 읽습니다. 창 닫기는 안전한 취소를 지원하지 않아 준비가 끝날 때까지 기다립니다. 준비 뒤 게임 창을 만들고 초기 스트리밍 화면을 표시합니다. 게임 생성자의 열차 워밍업 등은 두 화면 사이에서 실행되므로 그동안 진행 화면이 보장되지는 않습니다. `--cook`과 `--frames` 실행은 임시 창을 만들지 않습니다.
- **`Pool`:** 종류별 64 KiB 슬랩의 객체 풀(스레드 캐시, 생존 비트). `Pool<T>`, `PoolAllocator<T>`.
- **`LinearAllocator`:** 프레임·스텝·잡 임시값(`std::pmr`), `BufferedAllocator<N>`, 스레드별 `scratch()`.
- **`Archetype<C...>`:** ECS 청크(16 KiB, SoA), 세대 핸들.
- **`Tag.hpp`:** `PHX_MEM_TAG("이름")`: 그 범위의 할당을 태그로 셉니다.
- GPU 메모리는 `gpu/MemoryLedger`가 VMA 할당을 용도별로 셉니다.

### 1.7 audio
- OpenAL 위에서 openBVE와 같은 감쇠 공식을 씁니다.
- 출력 스트림은 애플리케이션 이름(`AudioSystem::applicationName`, "openTrainSim")을 달고 엽니다(리눅스: `PIPEWIRE_PROPS`·`PULSE_PROP`, 이미 있으면 그대로). 이름이 없으면 PipeWire가 이름 없는 스트림 모두가 함께 쓰는 "Playback Stream"으로 볼륨·음소거를 기억해서, 다른 프로그램 때문에 음소거된 채로 시작할 수 있습니다.
  - d < 2r일 때: 1 − d²(4r − d)/(16r³)
  - 그 밖: r/d
- 듣는 사람이 다른 차량 안에 있으면 반경을 절반으로 줄입니다.
- **오디오 스레드:** `init()`이 만듭니다(역할 Audio). 약 200 Hz로 가상 재생 위치, 게인, 보이스 배정, 도플러, 잔향, 스트림 합성(VVVF, 경보, 무전 음성의 fill 콜백)을 합니다. 게임 스레드의 `update()`는 청취자와 차량 자세만 넘깁니다. 모든 호출이 시스템을 잠그고, fill이 읽는 것(합성기 매개변수, 무전 큐)은 `lock()` 아래서 씁니다(`SoundManager::update`·`playRadio`). 무전 수신 믹서(`net::VoiceMixer`)는 자체 잠금이 있습니다.
- 실제 OpenAL 소스는 가장 큰 소리 N개(기본 64)에만 줍니다. 나머지는 재생 위치만 흘려보내다가, 다시 들릴 만큼 커지면 그 자리부터 이어서 재생합니다.
- **공간 음향(OpenAL Soft EFX):** 장치에 EFX가 있으면 모든 음원이 잔향 하나로 보냅니다. `setEnvironment(AcousticSpace)`(열린 곳, 터널, 역, 절토)에 따라 EAX 잔향 매개변수가 약 1초에 걸쳐 바뀝니다. 듣는 사람이 운전실 안에 있으면 바깥 소리는 고역을 줄이고(`cabMuffle`), 운전실 자체 소리는 바깥 잔향으로 조금만 보냅니다.
- **도플러:** 음원과 듣는 사람 사이 거리가 바뀌는 빠르기로 피치를 c/(c + dr/dt) 바꿉니다(부드럽게, 카메라 전환 같은 순간 이동은 무시). 듣는 사람이 있는 차량의 소리에는 적용하지 않습니다.
- **`AcousticMap`(src/audio/Acoustics):** 노선 블록마다 공간을 정합니다. 파일 이름에 `tunnel`/`터널`이 든 오브젝트(지형이 만든 라이닝 포함)가 있으면 터널, 역 정지 위치 앞 250 m부터 뒤 50 m까지는 역, 나머지는 열린 곳입니다. 열차 가운데 위치로 고릅니다(KTX123: 터널 167.5 km, 역 11.8 km).

### 1.8 shaders
- **`Bindless.glsl`:** 모든 셰이더가 공유하는 디스크립터 선언입니다.
- 그 밖의 셰이더: `Fullscreen.vert`, FXAA, TAA, FSR, SSAA 축소, SSAO, 블룸, UI.

---

## 2. 게임 본체 `src/`

### 2.1 진입점과 화면 흐름
- **`Main.cpp`**
  - 명령줄과 설정 파일 `openTrainSim.cfg`(INI)를 읽습니다. 설정 파일이 없으면 주석이 달린 기본 파일을 만듭니다.
  - 노선 인자가 있으면 `runGame()`을 바로 실행합니다.
  - 노선 인자가 없거나 `--menu`가 있으면 `runMenu()`(메인 화면) → `runGame()` → 메인 화면 순서로 반복합니다.
- **`game/Catalogue`:** 데이터 폴더를 훑어 노선 목록과 열차 목록을 만듭니다.
  - 노선: 노선 명령이 들어 있는 CSV/RW 파일과 `*.route.json`. 오브젝트 CSV는 거릅니다.
  - 노선 정보: `Route.Comment`, `Route.Image`, `Train.Folder`를 읽습니다.
  - 열차: `train.dat`가 있는 폴더. `Railway/` 아래의 AI 열차 모델은 뺍니다.
- **`game/Menu`:** 메인 화면입니다.
  - 독립된 Vulkan 창에서 UI만 그립니다.
  - 노선과 열차 그림을 bindless 텍스처로 보여 줍니다.
  - 선택한 값은 `LaunchOptions`에 채우고, 설정 파일의 `[menu]`에 저장합니다.
- **`game/Game.cpp`(`runGame`, `Game`)**: 한 번의 운행입니다. 노선과 열차를 불러온 뒤 아래 부품을 수명 순서대로 갖고, 프레임 루프와 명령 분배만 합니다.
  - 시작할 때 순서:
    1. 노선과 지형, 열차를 불러옵니다.
    2. 키 배치를 읽고 창과 렌더러를 만듭니다.
    3. 시뮬레이션과 AI 열차, 안전장치(내장 방호장치 또는 플러그인)를 준비합니다.
    4. 멀티플레이 세션, 무전, 3D 운전실, 소리, 관제센터를 준비합니다.
    5. UI(설정 창, 관제 콘솔)를 만들고, 플레이어를 시작 위치(운전실 / 열차 옆 / 관제실)에 둡니다.
  - 부품(각각 `game/` 아래 한 쌍의 파일):

| 부품 | 맡는 일 |
|---|---|
| `Setup` | 렌더 설정, 키 배치, 지형, AI 열차(`TrainFleet`), 안전장치, 3D 운전실, 멀티플레이 접속, 글꼴 |
| `Camera` (`CameraRig`) | 열차 시점(운전실·외부·선로·자유)의 상태와 카메라 자세, 화면 광선 |
| `Player` | 플레이어 위치(열차 / 도보 / 관제실), 몸(눈 위치·시선), 상호작용(E), 걷기, 안내 문구 |
| `ControlDesk` | 관제센터 생성, 관제실 마우스 조작, 지시를 시뮬레이션이나 서버로 보내기 |
| `DispatcherConsole` | 멀티플레이 관제사의 2D 콘솔 창 |
| `WorldBoard` | 세계 모드의 2D 관제반(배선도, 진로·전철기 클릭, 확대·이동) |
| `CTCWeb`(`ctc/`) | 웹 관제반 시작(`[ctc] webPort`, `--ctc-web`)과 매 프레임 요청 처리 |
| `RadioLink` | 무선 교신 절차, 음성 합성·인식, 음성 채팅, 관제사의 음성 지시 |
| `SettingsWindow` | 설정 창(그래픽, 시뮬레이션, 조작) |
| `Autopilot` | 시험용 자동운전(`--autopilot`) |
| `FrameBenchmark` | 스크립트 실행(`--frames`)의 진행 로그와 벤치마크 요약 |
| `PlatformDoors` | 내 열차 옆 스크린도어: 세계 모드 승강장마다 열림(0–1, 노선 오브젝트의 `platformdoors`), 출입문을 열고 닫을 때 스크린도어 구동음·닫힘 경고 차임(`docs/route-format.md` "스크린도어"), 전철(`commuter`) 출입문 닫힘 안내(`operator.doorChime`, 모든 차) |
| `TestHooks` | 시험용 환경변수(`OTS_START`, `OTS_START_TRACK`, `OTS_DOORS`, `OTS_CTC_EYE`, `OTS_CTC_CLICK`)와 스크립트 클릭, 스크린샷 |

### 2.2 메인 루프 (한 프레임)
게임 스레드(Supervisor, `main`)가 프레임을 이끌고, 렌더 스레드(`render`)와 시뮬레이션 스레드(`simulation`)가 지난 프레임에 맡은 일을 동시에 합니다(`game/TaskThread`).
1. 지난 프레임에 맡긴 시뮬레이션 스텝을 기다립니다. 이제 게임 스레드만 시뮬레이션을 만집니다.
2. 입력을 처리합니다(`Game::events`, `Game::command`). UI가 먼저 받고, 운전실·관제 제어반 마우스 다음, 남은 키는 openBVE 명령(`Command`)으로 바꿉니다. 열차 밖에서는 운전 명령을 받지 않습니다.
3. 누르고 있는 키와 마우스(`Game::continuous`): 기적, 시점, 걷기.
4. `Game::simulate`: 끝난 스텝 사이를 보간하고(`TrainSim::showAt`, meso 열차는 화면 밖이라 자세를 만들지 않음), 네트워크(받은 것 적용), 무전(`RadioLink`), 관제 지시(`ControlDesk`)를 처리합니다.
5. 카메라: 열차 안이면 `CameraRig`, 밖이면 `Player`의 몸이 시점을 줍니다.
6. UI(`Game::hud`): HUD의 모델을 만들어(`makeHudModel`, 30 Hz) UI에 넘기고 창 상태를 갱신합니다. HUD(GameUI 레이어), 런타임 모니터, PHX 프로파일러 패널(Window 레이어), 설정 창 같은 위젯 창이 모두 창 관리자의 창이고, 바뀐 창만 다시 만듭니다. 열차 밖에서는 운전 HUD를 숨깁니다. 창 관리자와 DWM은 `phx::UIHost`가 가지고, 이 스레드에서 바로 돌리거나(기본) UI 스레드에서 돌립니다(`[ui] thread`, `docs/engine-kernel.md` "UI 스레드"). 위젯 리스너가 넘긴 명령은 프레임 앞에서 `drainSupervisor()`로 실행합니다.
7. 스크린도어 열림과 소리(`PlatformDoors`), 사운드에 이번 프레임의 상태를 넘깁니다(믹싱·합성은 오디오 스레드).
   - 1–7 동안 렌더 스레드는 지난 프레임을 기록·제출·present합니다. 게임 스레드는 그동안 렌더러의 설정 setter(다음 `prepare`가 복사해 감)와 읽기 전용 조회 말고는 렌더러를 건드리지 않습니다.
8. 렌더 스레드를 기다리고 `Renderer::finishSubmit`(그 프레임의 단계 시간, 뷰 기록, 통계)을 부른 뒤, `Renderer::prepare`로 시뮬레이션을 읽어 이번 프레임을 준비합니다(스트리밍 업로드, 장면 모으기, 상수·UI 업로드). UI 스레드 모드면 UI의 최신 스냅숏(합성 결과와 아직 받지 않은 글꼴 아틀라스 행)을 넘깁니다.
9. `Game::kickSimulation`: 이번 프레임 시간만큼 **60 Hz 고정 스텝**(한 프레임 최대 8스텝, 넘치면 버림)을 시뮬레이션 스레드에 맡깁니다.
   - 화면은 한 프레임 늦은 스텝을 그립니다. 스텝 수는 게임 스레드가 정하므로 화면 주사율과 상관없이 결과가 같습니다. `stateHash`로 결정성을 검사합니다.
10. `Renderer::submit`(기록, 제출, present, vsync pace)을 렌더 스레드에 맡깁니다. `submit`은 시뮬레이션도 게임 상태도 읽지 않습니다(설정은 `prepare` 때의 복사본). 스왑체인이 낡았으면 표시만 하고, 다시 만드는 것은 창을 가진 게임 스레드의 다음 `prepare`입니다(GLFW는 메인 스레드 전용).

### 2.3 콘텐츠 해석 `bve/`, `route/`
- **`RouteParser`**
  - openBVE 노선 CSV/RW를 `Route`로 만듭니다: 선로 기하, 역, 신호, 속도 제한, 오브젝트 배치, 조명, 안개, 시작 시각.
  - CP949 같은 레거시 코드 페이지는 UTF-8로 바꿉니다.
  - 선로 자세(`poseInBlocks`)의 캔트는 블록(25 m) 안에서 그 블록 값에서 다음 블록 값으로 선형으로 바뀝니다(완화). 블록마다 고정이면 차축이 경계를 지날 때 차체 기울기가 한 프레임에 최대 5° 뛰었습니다. `ots_check --roll-probe <노선> <열차> [초]`가 보간된 프레임마다 차량 기울기 변화를 재 계단을 찾습니다.
- **오브젝트 파서:** `CsvB3dParser`, `XParser`, `AnimatedParser`, `GLTF`의 결과를 `ObjectLibrary`에 모읍니다.
- **`FunctionScript`:** openBVE 애니메이션 수식 언어 해석기입니다.
- **`TrainParser`:** `train.dat`(성능, 편성), `panel.animated`, `sound.cfg`를 읽어 `TrainDef`를 만듭니다.
- **`Controls`:** openBVE `controls.cfg`의 키 배치를 읽습니다. 노선이나 열차에 딸린 추가 배치도 합칩니다.
- **`Gamepad`(src/game):** 첫 번째로 연결된 게임패드를 GLFW 표준 매핑(SDL 컨트롤러 DB)으로 읽습니다. 버튼 15개와 트리거 2개를 키와 같은 `Command`로 바꾸고(반복 입력은 누르고 있는 동안 0.25초마다), 보안 장치 키는 버튼을 놓을 때 플러그인에 놓임을 알립니다. 오른쪽 스틱은 시선, 왼쪽 스틱은 이동입니다(데드존 뒤 제곱 곡선). 배치는 JSON(`examples/gamepad.json`)으로 덮어씁니다.
- **`route/NativeRoute`:** 자체 형식 `*.route.json`을 읽습니다. 데이터만으로 선로, 신호, 승강장을 절차적으로 만듭니다(`route-format.md`). `buildNativeRoute`는 이미 읽은 JSON에서 만듭니다. `loadAnyRoute`는 파일 이름으로 세계·자체·openBVE 형식을 고릅니다.
- **`terrain/Buildings`:** OSM 건물 파일을 읽어 지도 역변환으로 노선 평면에 놓고, 200 m 칸마다 각기둥 메시(창문 무늬 벽, 귀 자르기 평지붕)로 합칩니다(`docs/terrain.md` "건물").
- **절연구간:** `TrackFollower::powered(rear, front)`가 거짓이면(세계 모드 `WorldFollower`: 열차가 `RailSnapshot::neutralSections`에 걸침) `TrainSim`은 역행 견인력을 0으로 두고 `lineDead`를 세웁니다(HUD 표시).
- **`world/WorldTurnouts`:** 세계 모드 분기기 부속. 고정 부분(전철기, 크로싱 받침, 노스 전철기, 날개 레일)과 움직이는 부분(텅레일, 노스가동 크로싱의 가동 노스: 애니메이션 오브젝트, `ScenePlacement::Animated::sw`의 전환량을 `switchposition`으로 읽음)으로 나뉩니다. 전환량은 `Game`이 분기기 상태를 따라 4초에 걸쳐 옮기고 `DynamicScene`에 넘깁니다. 위상의 대향 천이에서 분기기와 두 갈래를 찾아, 첨단 기준 틀에서 크로싱 위치를 구합니다. 크로싱 구간의 안쪽 레일은 일반 선로에서 빼고(`turnoutRailCuts` → `BlockSpec::gaps`) 분기기가 그립니다. HUD의 `switch ahead`는 세계 모드에서 `Simulation::switchInfoHook`(`WorldSignals::switchAhead`)로 채웁니다.
- **`world/WorldCatenary`:** 세계 모드 전차선. 파티션마다 나란한 선로가 함께 쓰는 전주 위치를 정하고, 전주·트러스 철골 문형(`buildMast`)과 경간 메시(전차선 편위, 조가선 처짐, 드로퍼)를 놓습니다(`docs/world-compile.md` "세계 모드"). 전주는 다른 선로를 2.6 m 비켜 섭니다.
- **`route/BallastTexture`:** 도상 쇄석 텍스처(1 m 타일, 알베도·법선·ORM)를 사용자 캐시에 한 번 만듭니다. `TrackBuilder`의 도상 면이 받은 사진 텍스처가 없을 때 씁니다. 도상 단면은 어깨가 둥글고 비탈 끝이 지면으로 퍼지는 곡선입니다(`TrackBuilder::bedY`). 그 위 90 m 안에는 각진 돌 메시를 더 놓습니다(`docs/route-format.md` "LOD").
- **`route/ExternalAssets`:** `tools/FetchAssets.sh`가 `data/assets/`에 받은 사진 텍스처(ambientCG, CC0)와 녹음(공개 도메인)을 찾습니다. ambientCG의 AO·거칠기 맵으로 렌더러용 ORM PNG를 사용자 캐시(`assets/<id>/orm-<최소 거칠기>.png`)에 한 번 만들고, 거칠기를 용도별 최솟값 이상으로 올립니다(가까이 찍은 사진이라 멀리서 젖은 듯 번들거림). 없으면 null(텍스처)이나 합성한 소리(`sounds/v1/*.wav`)를 돌려주므로 모든 메시가 받지 않아도 그려집니다. `OTS_NO_EXTERNAL_ASSETS=1`이면 받은 것을 쓰지 않습니다(화면 회귀). 로더 스레드에서 불러도 안전합니다.
- **노선 오브젝트:** 스크린도어, 상태표시반, 시계, 선번호표지, 진로표시기 같은 역·신호 설비는 게임이 그리지 않고 노선이 모델로 놓습니다(자체 노선 `objects[]`, 세계 `objects.json`, `docs/route-format.md` "오브젝트"). 애니메이션 함수는 `platformdoors`(스크린도어 열림)와 `signalroute`(설정된 진로 번호)를 더 읽습니다(`ScriptContext`). 코레일 모델 한 벌이 `examples/scenery/korail`에 있습니다. 세계를 컴파일할 때 패키지의 모델은 바이너리 묶음(`bve/AssetPack`, `.otsassets`: 메시 데이터와 함수 바이트코드, deflate)으로 컴파일되고, `ObjectLibrary::addPack`에 등록하면 그 아래 객체는 파싱 대신 묶음에서 읽습니다(`docs/world-compile.md` "컴파일된 모델").
- **`route/AssetLibrary`:** 절차 구조물 라이브러리. 교량 상판·교각, 방음벽, 터널 갱문, 역사, 건널목을 몇 가지 수치로 만들어 `<procedural>asset/…` 객체로 등록합니다(같은 수치는 한 번만). 자체 노선의 `structures[]`가 씁니다.
- **`route/WorldRoute`:** `drive`가 있는 세계 파일(`*.world.json`)을 컴파일하고(캐시 사용), `PathFinder`로 찾은 경로를 자체 노선 JSON으로 옮겨 `buildNativeRoute`로 만듭니다. edge 선형 요소 → `curves`/`grades`, 속성 → 속도 제한·보안장치, 승강장 → 역, 진행 방향 신호 → `signals.at`, 옆 선로 → `tracks[].profile`(하행 전용이면 `direction: down`) + `turnouts`(편개·건넘선·시저스), 갈라지는 나머지 → `lines`(지선, 지선 역). 경로를 지도 위 점(`trace`)으로도 돌려주고, `Route::mapAnchors`(지형 기준점)를 채웁니다. 멀티플레이 일치 값(`hash`, `worldRouteHash`)은 `infraHash`와 `drive`에서 만듭니다(`world-compile.md` "세계 달리기").

### 2.3.1 외부 에셋
절차 생성 메시는 사진 텍스처와 녹음이 있으면 쓰고, 없으면 자체 생성한 것을 씁니다. 받는 방법은 `tools/FetchAssets.sh`이고(재배포하지 않는 `data/assets/`), 찾는 코드는 `route/ExternalAssets`입니다.

| 에셋 | 출처, 라이선스 | 쓰는 곳 | 없을 때 |
|---|---|---|---|
| `textures/Rocks006` | ambientCG, CC0 | 도상 면(2.5 m 타일, 거칠기 0.8 이상) | `route/BallastTexture` 생성 텍스처 |
| `textures/Tiles038` | ambientCG, CC0 | 승강장 윗면(1.8 m 타일) | 단색 |
| `textures/Concrete034` | ambientCG, CC0 | 승강장 선로 쪽 벽(2 m 타일) | 단색 |
| `sounds/psd-open.wav`, `psd-close.wav` | Wikimedia Commons "Train automatic inner door opening closing 02"(ezwa), 공개 도메인 | 스크린도어 구동음 | 합성(모터 음 + 끝의 둔탁한 소리) |
| `sounds/psd-chime.wav` | YouTube "지하철 출입문 안내방송, 경고음 [코레일/서울교통공사]"(VTFsOpIKvrQ)의 서울교통공사 부분(22.8–33.6초), 저작권 있음: `data/`에만 | 스크린도어·전철 출입문 닫힘(차임, "출입문 닫습니다", 경고음): 세계 파일의 `operator.screenDoors.chime`, `operator.doorChime`이 가리킬 때만(`docs/world-compile.md` "운영 규칙") | 합성 차임 |
| `sounds/pass-up.wav`, `pass-down.wav` | YouTube "(상행선)/(하행선) 당역통과 안내방송"(u7LUedlbl8s, wqwiAO_gWNg), 저작권 있음: `data/`에만 | 급행 통과 방송: 세계 파일의 `operator.passingAnnouncement`가 가리킬 때만 | 없음(조용) |

### 2.4 시뮬레이션 `sim/`
- **`World`(`Simulation`):** 시각, 플레이어 열차, 신호 구간 점유, 역 진행, 애니메이션 변수를 관리합니다. 역 진행은 rail 0 노선의 역(`Route::stations`)과, 열차가 다른 선로에 있을 때 그 선로의 역(`Route::branchStations`, `nextBranchStation`, `distanceToBranchStop`)을 따로 판정합니다.
  - 멀티플레이:
    - 원격 열차는 수신한 상태를 6틱 늦게 보간해 표시합니다.
    - 관제 지시(`DispatchOrder`: 보류, 진행, 정지, 구간 속도 제한)가 신호와 속도 제한에 반영됩니다.
  - `separateTrains()`가 열차끼리 겹치지 않게 막습니다. 원격 열차는 위치를 고치지 않습니다.
- **`Train`(`TrainSim`):** 견인력, 제동, 저항, 구배, 도어, 핸들 같은 열차 물리를 계산합니다.
- **`Traffic`:** AI 열차입니다. 신호, 속도 제한, 시각표를 지키고 역에 정차합니다(`traffic.md`). 앞 열차는 같은 선로 계통(`Simulation::occupiesLine`)에 있을 때만 막는 것으로 봅니다. `direction: down`이면 반대쪽 운전실로 역을 거꾸로 거칩니다. 교행역(양쪽 대피선 전철기)이 단선을 구간으로 나누고, `Simulation::grantStretches`가 구간을 한 방향에만 허가합니다(`stretchHold`로 대기, `lockStretchSignals`로 신호 정지, 나타나는 것도 기다림). `routeSidings`가 대향 전철기를 바꿔 대피선으로 들이고(정한 역, 반대 방향 대기, 본선 점유, 뒤의 빠른 열차), `mayLeaveSiding`이 다가오는 열차가 없을 때까지 출발을 붙잡습니다. 교행역 수용량(`placeLoad`, 2)을 넘는 허가·출현은 없습니다. 복선 하행선이 있으면 하행 AI는 그 선로로 달립니다. `mesoDistance` 밖의 AI는 운동학으로만 움직입니다(메소). 스텝마다 드는 비용은 열차 수에 비례하게 둡니다:
  - 출현을 기다리는 열차의 검사가 함께 쓰는 값(`SpawnCache`: 본선 점유 구간을 시작 위치 순으로 정렬하고 끝의 누적 최댓값을 둔 표, `heldStretches`, `placeLoad`)은 스텝마다 한 번, 출현이 있으면 다시 만듭니다. 대기 열차마다 모든 열차를 훑던 O(열차²)를 없앴습니다.
  - 세계의 `EdgeOccupancy`는 edge마다 스탬프를 둬 스텝마다 모든 edge를 지우지 않습니다.
  - `updateSections`는 선로별 열차 목록을 각 열차의 edge 사슬에서 한 번 모으고(세계는 선로가 200개 넘음), 열차가 없고 지난번에도 비어 있던 선로는 부르지 않습니다. rail 0은 열차를 1 km 단위 칸에 넣어 폐색마다 닿는 열차만 봅니다(결과는 순서와 무관해 같음).
- **`Plugin`:** openBVE .NET 안전장치 플러그인을 별도 프로세스(`tools/PluginHost`, 리눅스는 Mono)에서 돌립니다. 파이프로 프레임마다 요청 하나와 응답 하나를 주고받습니다.

### 2.4.1 철도 모델 `rail/` (이전 중)
`docs/railway-world-architecture-spec.md`의 새 선로 모델입니다. 아직 읽기 전용이며 시뮬레이션은 기존 `TrackNetwork`를 씁니다. 콘텐츠 패키지의 상세 선로는 `Compiler`가 `RailSnapshot`으로 컴파일합니다(`docs/world-compile.md`). 게임은 세계의 `drive` 경로와 그 옆 선로·지선을 `route/WorldRoute`로 기존 `Route`에 옮겨 달립니다.
- **`Handle.hpp`:** 종류별 `u32` 핸들(`NodeHandle`, `EdgeHandle`, `PortHandle`, `SwitchHandle`). `0xFFFFFFFF`가 무효값입니다.
- **`Topology`:** 노드, edge, 포트(edge e의 시작 2e, 끝 2e+1), 포트마다 천이 목록. 천이는 전철기 상태 조건(모두 AND)을 가질 수 있고, `build()`가 포트·전철기 상태 조합마다 활성 천이가 하나 이하인지 전수 검사합니다(그 포트의 천이가 쓰는 전철기만 조합하며, 전체 전철기 배열을 만들지 않음). `next()`는 상태가 없거나 범위를 벗어나면 `InvalidState`를 돌려줍니다(보정하지 않음).
- **`bve/LegacyRouteAdapter`:** `Route`의 `TrackNetwork`를 `Topology`로 바꾸고 신호 구간(`Section`)을 `(edge, offset)`에 놓습니다. edge·전철기 번호는 기존과 같습니다. 기존 동작의 상태 보정(없으면 `initial`, 범위 초과면 마지막 선택지)은 `LegacyRail::switchStates()`가 호출마다 적용합니다. A1의 edge 길이는 선로 좌표 `s1 − s0`이며 분기선의 실제 호장이 아닙니다.
  - 역, 정차 위치, 속도 제한, 비콘은 `placesAcross()`로 그 rail 0 거리를 덮는 rail 0 노선의 모든 edge에 놓입니다(지금 시뮬레이션은 선로와 무관하게 rail 0 거리로 판정하므로).
- **`TrainSim::positionAt(x, facing)`, `leadPosition()`:** 열차 좌표를 `(edge, offset, 방향)`으로 돌려줍니다. 물리는 계속 열차 좌표로 계산합니다.
- **열차 좌표와 rail 0 거리:** `TrainSim::front`는 열차 고유 좌표입니다. 출발 때 rail 0 거리로 시작해 끊기지 않고 이어지므로, 루프선이나 삼각선을 지나면 rail 0 거리와 달라지고 방향도 반대가 될 수 있습니다. 역, 신호, 속도 제한, 비콘, 관제, 보안장치, 카메라, 멀티플레이 송신은 다음 값을 씁니다.
  - `mainPosition(x)` / `routePosition(x)`: x 아래 edge에서 계산한 rail 0 거리(다른 노선 위면 없음 / 열차 좌표).
  - `routeDir()`: 열차 좌표가 rail 0 거리와 같은 쪽으로 커지면 +1, 반대면 −1. `routeHeading()` = `heading × routeDir()`: rail 0 기준 운전 방향(신호·역·보안장치용). `heading`은 어느 운전실로 운전하는지입니다.
  - `routeExtent()`, `placeRouteEnd()`: 열차 양 끝의 rail 0 거리, 그 거리 기준으로 열차 옮기기(열차 분리·측면 충돌).

- **`Frame`:** WGS84 측지 좌표 ↔ ECEF(double) ↔ 로컬 ENU(원점 접평면, 강체 변환) ↔ 엔진 축(x = 동, y = 위, z = 북). 엔진 축 대응은 행렬식 −1이지만 물리 방향을 보존합니다(북을 보면 동이 오른쪽). 방위각 변환은 `azimuthToEngineDir`/`engineDirToAzimuth` 한 곳에서만 합니다.
  - `TransverseMercator`: 타원체 횡메르카토르(Krüger 급수 n⁴, 중앙 자오선에서 1000 km 안 왕복 1 µm 미만). 등각이라 작은 부분이 닮음 변환입니다. legacy 노선의 근사 프레임(지형 `GeoMapping`)과 측량 도구 안에서만 씁니다.
- **`Alignment`:** rail 0에 매이지 않는 선형. 평면은 직선·원곡선(해석해)·clothoid(10 m 이하 조각의 5점 Gauss–Legendre), 종단은 구배와 포물선 종곡선(없으면 시작 높이로 평탄), 캔트는 선형 보간. 컴파일된 세계의 edge 형상입니다. 렌더러·지형에는 아직 연결하지 않았습니다.
- **`Compiler`(C1):** 패키지의 `facilities/*/`, `sections/*/` 상세 파일 → `RailSnapshot`. 역할(provides/implements/extends) 판정, 대체 구현 선택(`select`, 포트 이름 집합 검사), 구성 요소 중복 검사, 로컬 이름 해석, 형상(부분 프레임 = 원점 중심 횡메르카토르 + 타원체고, D28), 노드 일치(5 cm), 분기기 줄임과 자동 직진 천이, 경계 포트 연결(§7.3), `Topology::build()`, 신호·승강장·폐색·진로(경로에서 전철기 상태를 구하고 배향 전철기도 쇄정)·LRS, 공간 중복 경고. 시나리오(`applyScenarios`: 속성·비활성화·형상)를 모든 부분을 읽은 뒤 적용합니다.
- **`RailSnapshot`:** 컴파일 결과. 위상, 주소 표(노드·edge·전철기), 부분 프레임, edge 형상·속성(궤간, 전철화, 신호 체계, 허용 방향, 속도, 축중, 차량 한계), 이름 붙은 포트, 신호기, 승강장, 폐색, 진로(경합 목록), 부분(출처 패키지, 완성도), LRS, `infraHash`. 위치를 측지·ECEF·접선으로 돌려줍니다.
  - `finish()`가 선형, 프레임별 횡메르카토르, 주소 조회 표(`AddressTable`: edge·부분·전철기·진로·신호기·포트)를 만듭니다. `find*`는 이분 탐색입니다.
  - 경합 목록은 edge별·전철기별 진로 목록에서 구합니다(진로 쌍 전수 비교가 아님).
- **`MacroRouting`(C2):** 거시 시설의 기준점(자기 선로에서 거시 위치에 가장 가까운 점), 연결 판정(`confirmed`/`mismatch`/`unverified`), `MacroRoutingGraph`(검증된 연결만 열차 경로, 나머지는 추정; 시설별 인접 목록으로 탐색), 노선 `traversal` 검사. 선로 거리는 두 시설 근처만 도는 탐색이라 상태를 해시 맵에 두고, 목표 edge는 양 끝에서 닿는 경우를 모두 비교합니다.
- **`Cache`(C3):** `.otscache` 읽기·쓰기(명세 §6.2, 모든 범위 검사, 결정적), `infraHash`·`localeHash`·`assetHash`·입력 해시, `compileCached`. `openCacheLazy`/`compileCachedLazy`: 골격만 두고 부분별 형상을 파일에서 필요할 때 읽음(`RailSnapshot::GeometryLoader`, LRU 예산).
- **`Save`(C3):** 저장 데이터(영속 키 + offset), `migrations.json`(이름 바꿈, edge 분할), `resolveSave`(풀리지 않으면 거부), `unmigratedKeys`.
- **`LRS`(C4):** 노선 기준별 구간·이정 방정식, `chainagesAt`(edge별 정렬로 그 edge의 구간만 봄), `positionsAt`(목록, `track` 거르개, `near` 힌트, 시작점 정렬 + 최대 끝점 배열).
- **`PathFinder`, `Interlocking`, `Schematic`(C5):** 차량 호환성 거르개(§7.4)를 쓰는 경로 탐색(역전 비용), 진로 설정·해정·쇄정, CTC 배선도 배치와 SVG.

### 2.4.2 콘텐츠 `content/` (트랙 B)
`docs/railway-world-architecture-spec.md`의 콘텐츠 패키지 기반입니다. 아직 게임은 쓰지 않고 `ots_check`만 씁니다.
- **`Address`:** 자원 주소 `<국가>.<namespace>.<종류>.<이름>[:<세부종류>.<세부이름>][@<m>]`의 파서와 정규 형식, 선택자(`kr.national.station.*`), 주소 표(`AddressTable`: 정렬 배열, 앞쪽 고정 필드는 이진 탐색으로 좁힘, 중복 주소는 `seal()`에서 오류).
- **`Source`:** 패키지 파일 원본. `DirSource`(디렉터리), `MemorySource`(내장 콘텐츠·시험). 패키지 경로는 `/` 구분 상대 경로만 받고 `..`, 절대 경로, 백슬래시, 패키지 밖으로 나가는 심볼릭 링크를 거부합니다.
- **`Macro`:** 거시 선로망(`macro.json`: 시설과 위치·검증 상태, 시설 사이 연결)과 노선(`lines.json`: 독립 자원, 소속 시설, 접속)을 읽고 상세 선로 없이 검증합니다(정의 안 된 참조, 중복 주소·UUID, 좌표 범위, 연결 길이 < 측지 거리, 노선 종류·부모·연결선 규칙). WGS84 측지 거리는 Vincenty 역해법. GeoJSON 내보내기.
- **`Zip`:** `.otspkg` 패키지(패키지 디렉터리를 ZIP으로 묶은 것)를 읽는 `ZipSource`와 결정적 ZIP을 만드는 `makeZip`/`packSource`. miniz(tinyexr 동봉본을 `ots_miniz` 타깃으로 분리)를 씁니다. 열 때 모든 엔트리를 검사합니다: 패키지 경로, 대소문자만 다른 중복 이름, 암호화, 압축 방식(stored/deflate), 심볼릭 링크, 엔트리 512 MiB·합계 4 GiB·65,535개·압축률 200:1(1 MiB 초과 엔트리). 읽을 때 실제 해제량(선언 크기를 넘으면 거부)과 CRC를 확인합니다. 총 한도는 선언 크기의 합으로 열 때 검사하므로, 같은 파일을 여러 번 읽어도(컴파일러·해시 계산) 거부되지 않습니다.
- **`PackageSet`:** 패키지 묶음 열기(디렉터리·`.otspkg`), 의존 순서, `macro.json`/`lines.json` 모으기, 세계 설정(`*.world.json`: 패키지, `select`, `scenarios`).
- **`Package`:** 매니페스트(`manifest.json`) 읽기와 검사, 의존 해석(`resolvePackages`: 의존하는 패키지 뒤에, 동률은 주소 순. 빠진 의존·버전 불일치·순환·같은 자원을 두 패키지가 제공하면 그 패키지와 그것에 의존하는 패키지를 모두 빼고 보고).

### 2.4.3 표시 이름 `i18n/`
- **`Catalog`:** 패키지의 `lang/<언어>.json`(평면 객체, 키는 정규 주소와 선택 사항 `#변형`)을 모아 표시 이름을 찾습니다. 찾는 순서: 고른 언어 → 같은 언어의 다른 지역 → 패키지 기본 언어(읽은 순서) → `en_us` → 주소의 이름 필드. 변형을 찾을 때는 언어마다 변형, 변형 없는 이름 순으로 보고 다음 언어로 넘어갑니다(고른 언어의 이름이 다른 언어의 변형보다 앞섬). 나중에 읽은 패키지의 문자열이 앞의 것을 바꿉니다. 언어를 바꿔도 선로 데이터·식별자·시뮬레이션은 바뀌지 않습니다. `ots_check --macro --lang`, `--compile --lang`, 그리고 노선 형식의 `packages`·역 `address`(HUD·CTC·무전의 역 이름, `openTrainSim --lang`)가 씁니다. `loadCatalog`가 패키지 묶음의 언어 파일을 모읍니다.

### 2.5 열차방호장치 `safety/`
- 한국 철도의 ATS, TVM430, ATP를 내장했습니다(`safety.md`).
- 선로 쪽 정보는 시뮬레이션의 신호 체계(구간 점유 → 현시)에서 바로 만듭니다. 그래서 발리스를 따로 배치하지 않은 노선에서도 동작합니다.
- 어느 구간에 어떤 장치가 설치됐는지는 노선의 `safetyZones`가 정합니다.

### 2.6 렌더링 `render/`

#### 렌더러 구조
게임이 보는 것은 `Renderer` 하나입니다(설정, 고정할 객체, `render()`, 통계). 안쪽은 제 상태만 가진 작은 모듈들이 한 방향으로 데이터를 넘깁니다. 앞 단계의 결과만 읽고, 뒤 단계를 모릅니다.

| 모듈 | 하는 일 | 가진 상태 |
|---|---|---|
| `RenderSettings.hpp` | 설정·카메라·통계 타입(게임과 모듈이 함께 씀) | 없음 |
| `RenderDevice` | Vulkan 장치, bindless, 업로드, GPU 시간 측정, 스왑체인, 프레임 슬롯(명령 버퍼·펜스·세마포어), 획득·제출·표시, vsync 페이싱 | 장치 객체, 슬롯 |
| `RenderTargets` | AA 모드 → `RenderPath`(MSAA 수, 업스케일, 모션 벡터, 프레임 생성, 해상도, 밉 바이어스), 그 경로의 이미지와 그림자 아틀라스, 후처리 모듈(DLSS·AA·SSAO·블룸), 렌더 그래프 등록 | 이미지 |
| `ScenePipelines` | 그 경로의 그래픽 파이프라인 | 파이프라인 |
| `FrameView` | 한 프레임의 카메라(행렬, 지터, 절두체, 곡률)와 이전 프레임(`ViewHistory`). 값 타입 | 없음 |
| `SceneStreamer` | 카메라 주변 정적 배치를 GPU 장면 배치로(노선 블록, 세계 파티션), 우선순위 유지, 미리 읽기 | 배치 표 |
| `DynamicScene` | 움직이는 것(열차, 애니메이션 객체, 운전실, 관제센터, 세계 신호, 세계 노선 오브젝트의 애니메이션 객체) → 항목 → 객체별 묶음(계수 정렬) → 평탄한 배열 `DynamicDraws`(인스턴스, 그리기 인스턴스, 간접 명령, 파이프라인별 목록) | 애니메이션 상태 |
| `FrameLighting` | 해·달(물리 하늘) 또는 노선 빛, 그림자 캐스케이드, 안개, 배경, 날씨(젖음), 램프(전조등, 세계 신호등, 해 진 뒤 세계 승강장 조명) → `GPUFrame` | 하늘·젖음 |
| `RayScene` | 레이 쿼리가 보는 장면: 정적 객체마다 BLAS, 프레임마다 카메라 근처 배치와 열차의 TLAS (레이 쿼리가 있을 때만) | BLAS, TLAS |
| `GlobalIllumination` | 동적 전역 조명: 카메라를 따르는 3단 조도 프로브 볼륨을 레이 쿼리로 갱신 (레이 쿼리가 있을 때만) | 프로브 아틀라스 |
| `Exposure` | 눈의 적응: 보이는 장면의 평균 휘도로 노출 보정을 천천히 맞춤 | 적응 값 |
| `FrameArena` | 프레임 슬롯마다 호스트 버퍼 한 덩어리: [`GPUFrame`][재질][인스턴스][그리기 인스턴스][간접 명령], 바뀐 것만 쓰고 flush | 슬롯 버퍼 |
| `FrameRecorder` | 패스 기록: GI(BLAS·TLAS·프로브) → 그림자 → 장면(불투명 깊이 프리패스 → 불투명 셰이딩 → 하늘 → 반투명 → 강수) → SSAO·Hi-Z → 업스케일 → 후처리(눈 적응·블룸·톤 매핑)·UI → 표시. 이미지 접근은 렌더 그래프에 선언 | 없음(프레임마다 만듦) |

한 프레임(`Renderer::render` = `prepare` + `submit` + `finishSubmit`; 게임은 `prepare`·`finishSubmit`을 게임 스레드에서, `submit`을 렌더 스레드에서 부름. `prepare`는 `FrameArena::write`·UI 업로드까지): 슬롯·이미지 획득(`RenderDevice::begin`) → 스트리밍(텍스처, 메시) → `FrameView::make` → `FrameLighting::update`(그림자 캐스케이드가 무엇이 그림자를 드리울지 정하므로 먼저) → `SceneStreamer::update` → `DynamicScene::gather` → `layOut` → `FrameLighting::constants` → `FrameArena::write` → `GPUScene::prepare` → 컴퓨트(업로드, 컬링, 하늘빛, 램프) → `FrameRecorder::record`(GI 패스가 맨 앞) → `RenderDevice::submit` → `advance(ViewHistory)`. CPU 단계 시간(`Gather`, `Build`, `Record`, `Submit`)은 이 경계에서 잽니다.

- **`Renderer`:** 장면 렌더러입니다.
  - 흐름: [GPU 컬링·정렬, 하늘빛, 램프 클러스터(컴퓨트)] → GI(새 객체 BLAS, 이 프레임 TLAS, 프로브 광선·갱신) → 장면(장면 기준 선형 HDR, 역Z, 모션 벡터) → SSAO → DLSS/AA → 눈 적응 → 블룸·AgX 톤 매핑·야간시·sRGB(+FXAA) → UI → DLSS 프레임 생성 → 스왑체인.
  - CPU는 움직이는 것만 다룹니다(열차, 애니메이션 오브젝트, 운전실, 관제센터, 세계 신호). 정적인 배치는 `GPUScene`이 GPU에서 고릅니다.
  - 동적 배치의 변환은 화면과 그림자가 공유합니다. 수집할 때 캐스케이드별 포함 여부를 저장하고 목록마다 변환 인덱스를 참조합니다. [주행 프레임 비용과 검증 항목](<plans/[종료] 주행 프레임 비용 최적화.md>)에 패스별 변경을 정리했습니다.
  - 움직이는 것도 그리기 명령을 CPU가 배열로 쓰고 파이프라인마다 `vkCmdDrawIndexedIndirect` 한 번으로 그립니다(그림자 캐스케이드마다 하나, 반투명은 정렬해 하나).
  - 좌표는 double로 계산하다가 GPU에는 배치(노선 블록, 세계 파티션) 원점 기준 float으로 둡니다. 매 프레임 CPU는 배치마다 원점 − 카메라만 씁니다.
- **`GPUScene`:** GPU 구동 장면(데이터 지향).
  - 정적 배치를 기기 메모리 인스턴스 풀(`GPUHeap`)에 한 번 올립니다. 객체 표(`ObjectId` → 그리기 범위·경계 구)와 그리기 표는 `MeshCache::Listener`가 메시 준비·퇴출 때 고칩니다.
  - `Cull.comp`: 인스턴스마다 LOD·디테일 거리, 지구 곡률을 넣은 프러스텀·시야 거리, 그림자 캐스케이드 판정을 하고 버킷(불투명 단면/양면, 반투명, 캐스케이드 4)에 간접 그리기 명령을 씁니다. `BlendSort.comp`가 반투명을 뒤에서 앞으로 비토닉 정렬합니다. 반투명 입력·출력은 각각 4,096칸이며 실제 개수를 덮는 2의 거듭제곱 크기만 정렬합니다. 그린 수는 몇 프레임 늦게 통계로 돌아옵니다.
  - 반투명은 하나의 premultiplied 파이프라인: 덧셈 재질은 알파 0, 단면 재질은 재질 번호 31번 비트로 뒷면을 버립니다.
- **`SkyEnvironment`:** 물리 하늘(`Sky.glsl`)에서 GPU가 만드는 하늘빛. 팔면체 환경 맵(128², GGX 거칠기별 5단 사전 필터 `EnvFilter.comp`), 9계수 구면조화 복사휘도(`EnvSH.comp`), 대기를 지난 해·달 조도, 눈의 적응 노출(수평 18 % 회색이 중간 회색; 어두울수록 덜 적응). 해·달이 0.5° 움직이면 다시 만듭니다.
- **원경(32 km, LOD):** 엔진은 시야 거리 32 km(`[render] viewDistance`)를 목표로 합니다.
  - 자동 LOD(`MeshCache::simplify`): 96개 이상 삼각형의 그리기마다 원본의 약 40 / 12 / 4 / 1.5 % 네 단계를 같은 정점 위에 만듭니다. 가까운 두 단계는 경계를 지키는 간략화, 먼 두 단계는 위상을 무시하는 sloppy 간략화라 면이 따로 떨어진 openBVE 모델도 줄어듭니다. `Cull.comp`가 오차(m)를 화면 픽셀로 바꿔 단계를 고릅니다. 메시 캐시 형식은 `OTSMESH2`입니다.
  - 화면 크기 컬링: 경계구 반지름이 화면에서 `lodMinPixels`(기본 0.6 px)보다 작으면 메인 뷰에 그리지 않습니다(그림자는 캐스케이드 텍셀 기준 그대로).
  - CPU: 애니메이션 오브젝트와 신호기 머리는 `detailDistance`(기본 3 km) 안에서만 함수를 돌립니다. 세계 파티션은 바뀌는 배치(애니메이션, 신호기) 목록을 따로 들고 있어 원경의 정적 배치를 프레임마다 훑지 않습니다(`WorldScene::forEachDynamic`). AI 열차 차량은 화면 크기로 거르고, 멀면 애니메이션을 멈추며, 메소 열차도 시야 안에서는 자세를 잡습니다(`docs/traffic.md`).
  - 메모리:
    - 상주는 보이는 크기로 정합니다(`SceneStreamer::keepLoaded`). 15프레임마다 노선 블록과 세계 파티션 전체에서 오브젝트별로 조건을 만족하는 가장 가까운 배치를 찾습니다. 그 거리로 우선순위와 LRU 시각을 한 번만 정하고, 한 번 올라와 크기를 아는 오브젝트가 거기서 `lodMinPixels`보다 작으면 붙잡지 않습니다. LOD가 있는 배치는 거리에 맞는 쪽만(원본은 `lodDistance` + 200 m 안, 대체 모델은 `lodDistance` − 200 m 밖), 상세 오브젝트는 `maxDistance` + 200 m 안만 붙잡습니다.
    - 붙잡은 오브젝트도 1 km마다 1프레임 오래된 것으로 쳐서, 힙이 차면 먼 것부터 내보냅니다. 10초 동안 아무도 붙잡지 않은 메시는 4초마다 내보냅니다(`MeshCache::evictIdle`). 그려지는 애니메이션 오브젝트는 지금 안 보이는 상태 메시까지 붙잡습니다.
    - 원경 대체 모델: 세계의 전철주는 400 m 밖에서 삼각형 4 %의 대체 모델(`bve/MeshSimplify`)을 씁니다(전철주가 형상 힙의 대부분이었습니다).
    - 레이 트레이싱 BLAS는 카메라 640 + 300 m 안에 놓인 오브젝트와 가까운 열차만 만들고, 2초 동안 멀어진 것은 해제합니다(`RayScene::setWanted`).
    - 정점 힙 기본 크기는 VRAM의 1/24를 384~1,024 MiB로 제한한 값입니다. 노선에서 앞뒤 가시거리와 350 m 여유를 합친 범위를 옮기며 좌우 선로 폭 합계가 9 m 이상인 블록의 총길이가 가장 큰 구간을 찾습니다. 그 길이가 0~48 km일 때 정점 예산을 기본값에서 VRAM의 1/8(최대 1,536 MiB, 기본값 이상)까지 비례해 늘립니다. 인덱스는 기본값의 절반(최대 384 MiB)과 조정된 정점 예산의 1/3 중 큰 값입니다. LOD 단계가 정점을 공유해도 인덱스는 별도로 보관합니다. 두 힙 모두 설정값이 더 크면 설정을 따릅니다.
    - 초기 로딩에서는 운전실 위치를 기준으로 위와 같은 200 m 여유를 적용해 원본·대체·상세 메시를 한 번 미리 요청합니다. 이후에는 일반 상주 검사로 갱신합니다. 첫 렌더 전의 빈 통계는 제외합니다. 그 뒤 대기 수의 최솟값이 줄어들 때만 진행으로 간주해 퇴거와 재요청의 반복으로 로딩이 길어지는 일을 막습니다.
    - sparse 바인딩을 지원하는 GPU에서는 두 힙을 주소만 예약하고 쓰는 64 KiB 페이지에만 메모리를 묶습니다(`GPUHeap` `paged`, `commitPages`). 예산은 상한이고 실제 VRAM은 상주 형상만큼입니다. 지원하지 않거나 `PHX_NO_PAGED_HEAP=1`이면 전체를 할당합니다. 경부선 실측 VRAM: 5 km 2,946 → 1,425 MB, 245 km 2,990 → 1,682 MB, 400 km 3,378 → 3,204 MB.
    - 메시 항목은 `ObjectId` 맵이며 정적 메시를 내보내면 경계 반경만 남습니다. 로딩은 우선순위 대기열에서 최대 512개씩 받고, 업로드 대기 데이터가 64 MiB를 넘으면 먼 요청을 미룹니다.
    - `OTS_MESH_REPORT=1`: 끝날 때 상주 형상을 경로별로 묶어 기록합니다.
  - 세류 1920×1080 비, vsync·FG 끔: 32 km 213 fps(1% low 93), 1.5 km 256 fps(1% low 165). VRAM 32 km 1.8 GB(형상 296 MB, BLAS 67 MB), 1.5 km 1.77 GB.
- **깊이 프리패스:** 장면 패스는 불투명 메시(GPU 장면 두 버킷과 동적 목록)를 먼저 깊이만 그립니다(`MeshDepth.frag`: 알파 시험만 하고 색은 쓰지 않음). 이어지는 불투명 셰이딩은 깊이를 쓰지 않고 같은 깊이만 통과하므로, 겹친 면이 많아도 픽셀마다 조명(GI·그림자·램프·구름)을 한 번만 계산합니다. 두 패스가 같은 깊이를 내도록 `Mesh.vert`의 위치는 `invariant`입니다. MSAA에서는 알파 투 커버리지 때문에 프리패스를 쓰지 않습니다. 세류 1920×1080 비 오는 날 기준 장면 패스 4.3 ms → 2.5 ms.
- **`LightList`:** 이 프레임의 램프(전조등, 세계 신호등, 세계 승강장 조명). 64 px 타일 × 24 깊이 조각 클러스터마다 닿는 램프를 `LightCull.comp`가 적고, 픽셀은 제 클러스터 목록만 돕니다. 그림자를 드리우는 램프(`Lamp::shadows`: 전조등)는 레이 쿼리가 있으면 불투명 패스(`MeshRT.frag`)가 램프까지 그림자 광선을 쏴 가린 것이 있으면 빛을 빼므로, 레일과 전주가 자갈 위에 긴 그림자를 드리웁니다(`[render] lampShadows`). 눈에서 40 m 안의 램프(운전실에서 본 내 열차 전조등)는 그림자 광선을 쏘지 않습니다: 보는 자리에서 비춘 빛의 그림자는 가린 것 뒤로 떨어져 보이지 않습니다.
- **전역 조명(`RayScene`, `GlobalIllumination`, `GI.glsl`):** Lumen의 하드웨어 레이 트레이싱 방식처럼, 장면을 레이 쿼리로 추적해 매 프레임 갱신하는 동적 GI입니다. Lumen 자체(언리얼 전용)가 아니라 같은 일을 하는 자체 구현으로, 확산 간접광은 DDGI 식 조도 프로브 볼륨입니다.
  - **가속 구조(`RayScene`):** `MeshCache`가 객체를 그릴 수 있다고 알리면(`Listener`, GPU 장면과 같은 때) 그 메시 힙 삼각형으로 BLAS를 만듭니다(덧셈 빛이 아닌 그리기마다 기하 하나, 불투명은 opaque, 알파 시험·반투명은 아니게 해서 추적 때 텍스처 알파 0.5로 시험; 프레임당 60만 삼각형 예산). 그리기마다 적중 기록(첫 인덱스, 정점 오프셋, 재질, 양면·알파 비트)을 GPU 힙에 둡니다. 프레임마다 `RayInstances.comp`가 GPU 장면 인스턴스 풀에서 카메라 640 m 안의 배치를 TLAS 인스턴스로 쓰고(카메라 기준 변환, 사용자 인덱스 = 객체의 첫 적중 기록, 거울 배치는 면 방향 뒤집기), 열차(`DynamicScene::rayItems`: 내 열차는 눈이 있는 차를 빼고)는 CPU가 마지막 칸들에 씁니다. 빈 칸은 0(비활성)이고 TLAS는 프레임 슬롯마다 다시 짓습니다.
  - **프로브 볼륨(`GlobalIllumination`):** 32 × 12 × 32 프로브 3단, 간격 2 m·6 m·18 m(가로 64 m·192 m·576 m, 아래 ⅓ 위 ⅔). 카메라를 칸 단위로 따라가며 저장이 감기고(토러스 주소), 칸이 바뀐 프로브는 새로 시작합니다(`GIScroll.comp`: 알파 0, 그늘 계산에서 빠짐). 프로브마다 조도(팔면체 6² + 테두리)와 가시성(맞은 거리의 평균·제곱 평균 14² + 테두리), 상태(새 것·활성·지형 속)를 둡니다.
  - **차례 목록:** `GIScroll.comp`(프로브마다 한 스레드)가 이 프레임 차례인 프로브를 목록(`GIDueRef`: 간접 디스패치 + `프로브 | 단계 << 16`)에 모으고, 광선과 갱신은 그 목록만큼만 작업 그룹을 띄웁니다(`vkCmdDispatchIndirect`). 전에는 프로브 수 × 3단(약 11만) 작업 그룹을 띄워 대부분이 바로 끝났습니다.
  - **광선(`GITrace.comp`):** 차례가 된 프로브(새 것은 바로, 나머지는 단계별 4·8·16프레임마다, 지형 속은 8배 드물게)가 64개(프레임마다 무작위 회전한 구면 피보나치) 광선을 TLAS로 쏩니다. 맞은 면은 그 재질 알베도로 해·달(그림자 광선 하나), 지난 프레임 볼륨이 그 자리에 가진 빛(그래서 빛이 프레임마다 한 번 더 튑니다: 다중 반사), 발광(openBVE의 발광은 대개 "켜진 것처럼 보이기"라 그 15 %만 빛으로)으로 칠하고, 빗나간 광선은 하늘 환경 맵을 봅니다. 한쪽 면이 뒤에서 맞으면 검게, 거리는 음수로 줄여 둡니다. 값은 노출을 곱한 "보이는 밝기"로 반정밀도에 둡니다(낮과 달빛 모두 정밀도 안).
  - **갱신(`GIUpdate.comp`):** 프로브마다 광선을 조도(코사인 가중)와 가시성(cos⁵⁰ 가중, 갱신 두 번에 한 번)으로 모아 갱신 횟수 기반 이동 평균(첫 갱신은 교체, 최대 0.94: 갱신이 드물어도 빛 변화를 예전만큼 빨리 따라가게)으로 섞고 팔면체 테두리를 채웁니다. 광선 ¼ 넘게 뒷면을 맞은 프로브는 지형·물체 속이라 빼고(조도 알파 0), 계속 드물게 다시 봅니다.
  - **셰이딩:** 표면은 둘러싼 8 프로브를 3선형 × 면 방향 × 체비쇼프 가시성(벽 너머 빛이 새지 않게)으로 섞고, 덮는 가장 촘촘한 단계부터 가장자리 2칸에서 다음 단계로 넘어갑니다. 덮인 곳은 하늘 SH 확산광 대신 이 조도(그 자리에 실제로 오는 하늘빛과 반사광)를 쓰고, 하늘 반사는 조도 비(실제로 보이는 하늘 몫)로 줄입니다: 터널, 지붕 밑 승강장, 깎기, 햇빛 받은 벽이 선로에 비추는 빛.
  - 비용(RTX 5070, 1600×900 DLSS 품질, 경부선 세계): GI 패스 약 1.4 ms(TLAS 0.2 ms 포함), 셰이딩 +0.4 ms. 프로브 광선 비용은 프레임당 차례인 프로브 수에 비례합니다. BLAS: KTX123 12 MB, 경부선 세계 약 200 MB. 레이 쿼리가 없거나 `[render] gi = 0`이면 예전처럼 하늘빛만 씁니다(설정 창 "Global illumination"). `OTS_GI_DEBUG=1`이면 2초마다 BLAS 수·크기, 눈 적응, GI 시간을 남깁니다.
- **눈의 적응(`Exposure`, `Exposure.comp`):** 하늘의 노출은 바깥 빛(낮·해질녘·밤)에 맞춥니다. 그 위에, 보이는 장면(톤 매핑 전 HDR)의 휘도 로그 평균(64 × 36 표본, 가운데 가중)을 재서 기준(바깥 낮 장면 0.11)으로 가는 보정을 천천히 따라갑니다(목표 배율 = (기준 / 평균)^0.6의 부분 보정, 어두운 쪽으로 열리는 데 1.6 s, 밝은 쪽으로 닫히는 데 0.5 s). 터널에 들어가면 눈이 열리고 나오면 다시 닫힙니다. 최대 4배, 밤에는 하늘 노출이 이미 어둠에 적응했으므로 1.25배까지만(밤은 어둡게). 톤 매핑이 장면과 블룸에 곱합니다(`[render] autoExposure`, 설정 창 "Eye adaptation").
- **셰이딩(`MeshBody.glsl`):** openBVE 식을 버린 자체 셰이딩. 장면 기준 빛 × 노출: GGX/Smith/Schlick + Lambert, 주광(해, 밤엔 달)과 캐스케이드 그림자, 하늘 SH 확산광(GI 볼륨이 덮는 곳은 그 조도)과 사전 필터 반사(분할 합, 해석적 환경 BRDF, 반사 차폐, GI가 보는 하늘 몫), 램프(레이 쿼리 그림자), 발광(화면에 보이는 밝기로 고정: 화면용으로 만든 콘텐츠), 하늘빛 쪽으로 가는 대기 안개. 재질에 거칠기·금속성·노멀·ORM 맵이 있으면 쓰고(노멀은 화면 미분 접선틀), 없는 openBVE 재질은 유리 0.08, 나머지 0.8 거칠기. 색 텍스처는 sRGB 형식(선형으로 읽힘), 데이터 텍스처는 그대로.
- **반사와 그림자 필터링** — 법선 맵의 음수 밉 편향을 −0.5로 제한하고 화소 안에서 법선 변화가 클수록 GGX 반사 폭을 넓힙니다. 그림자 패스는 반복 경계에서도 연속인 UV 미분값으로 알파 텍스처의 밉을 고릅니다. 캐스케이드 가장자리에서 다음 단계의 PCF 결과를 섞고 마지막 단계에서는 그림자를 걷어냅니다. FXAA는 양방향 탐색에서 실제로 찾은 끝점만 경계 보정에 사용합니다.
- **구름(`Clouds.glsl`, `FrameLighting::cloudConstants`):** 지구 곡률을 넣은 구름층 하나를 하늘 패스가 광선 행진합니다.
  - 잡음: 2D 주기 잡음(256², 32 km 덮임 지도와 8 km 적운 세포)과 3D 잡음 볼륨(`cloudVolumeFile`: 64³ 타일, 66² 조각 8 × 8 아틀라스로 경계를 감아 둠. R 펄린-워리, G·B·A 워리 2·4·8배 주파수). 둘 다 첫 실행 때 사용자 캐시(`clouds/v1`)에 굽습니다.
  - 밀도: 세포 무늬(8 km)가 적운이 설 자리와 높이를 정하고, 그 높이 단면(평평한 바닥, 위로 좁아지는 둥근 탑)으로 펄린-워리 몸체(6 km)를 자릅니다. 덮임이 문턱을 정합니다(`0.76 − 0.46·덮임^0.8`, 잡음 값이 가운데 몰려 있어 덮임보다 빨리 내림). 가장자리는 워리 fbm(1.1 km)으로 깎아 바닥은 실처럼, 위는 콜리플라워처럼 몽글몽글하게 하고, 멀면 침식을 줄입니다. 덮임이 크면 층운 판으로 합쳐집니다. 8비트 잡음의 계단이 문턱에 늘어나 등고선 띠가 생겨, 세포·몸체 값에 몇 단계 크기의 디더를 섞습니다.
  - 행진: 최대 56단계, 빈 공기는 세부 없는 거친 시험으로 두 배 보폭(구름에 들면 한 칸 물러남), 구름 안은 반 보폭. 같은 위치에서 세부 밀도를 구할 때 거친 시험의 세포 무늬와 몸체 계산 결과를 재사용합니다. 첫 위치는 화소마다 엇갈리고 프레임마다 바뀌어 TAA/DLSS가 평균합니다.
  - 빛: 해 쪽 4점(간격이 늘어남)의 광학 깊이로 다중 산란 3옥타브(Wrenninge: 세기·깊이·전방성을 반씩), 앞뒤 두 갈래 위상(은빛 가장자리), 얇은 가장자리의 powder, 하늘 SH 주변광(아래·속은 약하게)과 바닥의 땅 반사. 먼 구름은 지평선 연무로.
  - 운저·두께·어둠은 날씨에서(비: 낮고 두껍고 어둡게), 구름장은 세계에 고정되어(카메라 좌표를 65,536 m 주기로 감음) `Weather::wind`/`windDirection`으로 흐릅니다. 표면은 해 방향으로 구름층을 세 번 표본해 구름 그림자를 받습니다.
  - 하늘 환경(`EnvSky.comp`)은 덮임이 0.55를 넘어 판이 될 때부터 회색 하늘로 섞습니다. 그 아래에서는 구름 사이 하늘이 파랗게 남습니다.
  - 비용(수원 1920×1080 DLAA): 맑음 0.3 ms, 구름 많음 약 2.6 ms(장면 패스 증가분).
- **날씨(`Weather`, `Renderer::setWeather`):** 구름 덮임은 GPU 하늘 환경(`EnvSky.comp`: 흐린 하늘 쪽으로)과 위의 구름층, 비는 젖음(위를 향한 면: 어둡게, 거칠기 0.07 쪽으로, 1분에 젖고 10분에 마름)과 `Precip.vert`(정점 번호에서 만드는 40 m 상자 입자, 지상 풍속을 구름 높이 풍속의 20%로 추정해 이동, 눈송이는 제한된 폭으로 흔들림), 눈은 위를 향한 면에 쌓임, 날씨 안개는 지수 감쇠합니다. 노선 안개와 날씨 안개의 투과율을 곱하고 덧셈식 광원에는 감쇠만 적용합니다. 운전실 인스턴스(`params.w` + 2)는 날씨를 받지 않습니다. 하늘 패스는 이제 화소마다 대기 적분을 하지 않고 GPU 환경 맵을 읽습니다.
- **톤 매핑(`Tonemap.frag`):** 눈의 적응 보정(`Exposure`), 블룸(노출 보정 후 평균 블룸 색의 최댓값 0.75~1.25에서 부드럽게 시작하고 RGB에 같은 배율 적용), 야간시(적응할수록 색이 빠지고 푸르게), AgX, 대비·채도·비네트, sRGB. GPU 시간 막대는 gi·shadow·scene·ssao·aa·post·ui·present 순입니다.
  - 지구 곡률: 정점 셰이더(`Common.glsl`의 `curved`)가 카메라 기준 위치를 수평 거리 d에 대해 d²(1 − 0.13)/2R만큼 내립니다(굴절 포함, 10 km에서 7 m). 그림자 패스와 컬링(`visible`)도 같은 값을 씁니다. `[render] earthCurvature`, 설정 창에서 끌 수 있습니다.
  - 하늘의 위치: 노선이 지도 위치를 알면(`Route::mapAnchors`, 컴파일된 세계) `withRoutePlace`가 위도·경도·진행 방위(`northAzimuth`)를 노선에서, 시간대를 `drive.utcOffset`에서 가져옵니다.
- **렌더 그래프(`phx::RenderGraph`, engine/phx/gpu):** 프레임의 패스를 실행 순서대로 선언하고, 패스마다 어떤 이미지를 어떻게 쓰는지(컬러/깊이 첨부, 셰이더 읽기, GENERAL 읽기·쓰기, 저장 이미지, 전송, 표시)와 이전 내용이 필요 없는지(discard)를 적습니다. 그래프는 이미지마다 마지막 레이아웃·단계·접근을 프레임을 넘어 기억하고, 각 사용에 필요한 배리어만 넣습니다(둘 다 읽기이고 레이아웃이 같으면 없음). 재정렬이나 컬링은 없는 즉시 실행형이라 렌더러의 분기(MSAA·SSAO·DLSS·FSR·TAA·FXAA·프레임 생성)는 그대로 두고 손으로 쓴 배리어 34개만 없앴습니다. 다른 라이브러리가 내부에서 바꾼 상태는 `assume()`으로 알립니다. `OTS_GRAPH_DEBUG=1`이면 600프레임마다 패스와 배리어 목록을 로그로 남깁니다(MSAA 14개, DLSS+프레임 생성 26개).
- **`HiZ`:** 지난 프레임 깊이의 계층 피라미드(가장 먼 깊이, `DepthPyramid.comp`). 다음 프레임 `Cull.comp`가 인스턴스 경계 구를 그 프레임의 행렬로 투영해 피라미드가 모든 곳에서 더 가까우면 그리지 않습니다(그림자는 제외, 카메라가 튀거나 설정이 바뀐 프레임은 시험하지 않음, `OTS_NO_OCCLUSION=1`이면 끔).
- **자동 LOD:** `MeshCache`가 600 삼각형 넘는 그리기마다 meshoptimizer로 단순화 두 단계(≈ 40 %, ≈ 12 %, 경계 고정)를 같은 정점 위에 만들고 오차(m)를 둡니다. `Cull.comp`가 화면 오차 1 px(그림자 4 px) 안에서 가장 거친 단계를 고릅니다.
- **디스크 캐시와 에셋 쿠커:** `MeshCache`는 파싱·패킹·단순화한 결과를 객체 파일마다(경로·크기·수정 시각·변형으로 키) `~/.cache/openTrainSim/meshes/v1/`에 둡니다. 텍스처는 `textures/v1/`(BC 압축·밉맵). `openTrainSim <노선> --train <열차> --cook`은 창 없이 노선과 열차의 모든 객체(LOD·디테일·애니메이션 상태 포함)와 그 텍스처를 모든 워커로 미리 구워 넣고 끝냅니다(KTX123: 889 메시·1699 텍스처 2.6초). 디스크 캐시 읽기와 쓰기는 I/O 스레드(`util/IOThread`, 역할 IO, 우선순위 큐)가 합니다: 캐시 적중은 거기서 읽어 바로 넘기고, 없는 것만 워커가 파싱·디코드·압축하며, 그 결과는 I/O 스레드가 임시 파일→이름 바꾸기로 씁니다. 세계 저장도 I/O 스레드가 씁니다(불러오기 전에 큐를 비움). 캐시가 사라질 때는 `IOThread::cancel(this)`로 자기 작업을 거둡니다. 애니메이션 객체와 절차 객체는 캐시하지 않습니다. 예외는 절차 궤도 블록(`<procedural>/trk…`)입니다: 그 키가 블록을 만드는 모든 것(선형, 가닥과 경로 내용의 해시 `TrackPath::contentHash`, 분기기 부속)과 생성기 버전(`kBlockMeshVersion`, `buildBlock`이 바뀌면 올림)을 담아 실행이 바뀌어도 같으므로 캐시합니다.
- **장거리 스트리밍 회귀**는 저장소 루트에서 `tests/RouteStreaming.sh build`로 실행합니다. Vulkan 화면과 경부선 예제, DEM 캐시 또는 다운로드 연결이 필요합니다. 5·245·400 km에서 각각 1,200프레임을 실행하며 힙 포화, 로딩 정체, 남은 요청, 종료 시 미해제 객체, 스크린샷 누락을 검사합니다. 로그와 화면은 빌드 폴더 아래 실행별로 남깁니다.
- **화면 회귀:** `tools/visual-regression.sh [--update] [빌드 폴더]`가 예제 콘텐츠의 고정 장면 6개(낮·해질녘·밤·비·눈·세계)를 HUD 없이(`OTS_NO_HUD=1`), MSAA, 640×360으로 그려 `tests/visual/`의 기준 이미지와 SSIM(`ots_check --image-diff a.png b.png [최소 SSIM]`, 8×8 창 휘도 SSIM과 PSNR)으로 비교합니다. 표지·신호기·레일·야간 노출처럼 의도적으로 바뀐 부분은 이전 화면과 대조한 뒤 기준을 갱신합니다. `OTS_VR_REF`에 별도 폴더를 지정하고 `--update`로 후보를 만든 뒤 다시 렌더링해 비교할 수 있습니다.
- **셰이더 빌드:** `phx_add_shaders`가 glslc의 의존 파일(`-MD`, CMake `DEPFILE`)을 써서, include한 `.glsl`이 바뀌면 그 셰이더를 다시 컴파일합니다.
- **개발 도구:** `--trace out.json`(프레임마다 CPU 단계와 GPU 패스, Chrome trace 형식: chrome://tracing, ui.perfetto.dev), 셰이더 핫 리로드(`[render] shaderReload = 1` 또는 `OTS_SHADER_RELOAD=1`: `.spv`가 바뀌면 모든 파이프라인을 다시 만듦; 빌드가 셰이더를 다시 컴파일하면 바로 반영), `OTS_SCENE_DEBUG=1`(GPU 장면 버킷별 그린 수), `OTS_ENV_DEBUG=1`(하늘빛 값), `OTS_GI_DEBUG=1`(BLAS·눈 적응·GI 시간), `PHX_NO_RAY_QUERY=1`(레이 쿼리 없는 경로 시험).
- **`MeshCache`**
  - 오브젝트를 워커에서 파싱하고 패킹합니다(정점 24바이트, 16비트 인덱스).
  - 업로드는 프레임 예산 안에서만 합니다.
  - 안 쓰는 오브젝트는 LRU로 내보냅니다.
- **`TextureCache`**
  - 텍스처를 스트리밍하고, BC 압축 결과를 디스크 캐시에 둡니다.
  - **밉 스트리밍(`[render] textureStreaming`, 기본 켬):** 먼 것(우선순위 View 이후)에만 쓰이는 512 px 이상 텍스처는 위 두 단계를 빼고(메모리 1/16) 올립니다. 그 객체가 가까워져 `MeshCache`가 Near로 요청하면 재질의 텍스처 전체 체인을 디스크 캐시에서 다시 읽어 새 이미지와 새 bindless 슬롯으로 바꿉니다(옛 이미지는 진행 중인 프레임이 끝난 뒤 해제). KTX123 900프레임: 텍스처 357 → 327 MB.
  - 재질 테이블은 바뀐 항목만 GPU에 올립니다.
- **`ProfilerPanel`:** PHX 통합 프로파일러의 게임 내 보기입니다.
  - 이동·크기 조절·닫기가 가능한 창의 Performance 요약(프레임 시간, 등록 할당기 합계, 스레드)과 Details 상세 보기를 마우스로 전환합니다. 할당기 합계는 중복이 가능해 프로세스 전체 메모리와 다릅니다.
  - 그리는 것: 프레임 시간 기록, 고른 프레임의 스레드별 타임라인(중첩 범위, 잡과 큐 대기, 잡 시스템 잡, 대기, 잠금 경합, IPC, GC, GPU 큐·업로드 줄), 함수 통계(포함·자체·CPU 시간), 메모리 줄
  - 이름 거르기를 할 수 있고, 내보낸 트레이스를 다시 열어 같은 보기로 볼 수 있습니다.
  - 수집은 패널과 무관하게 돌고, 패널은 읽기만 합니다.
- **`HUD`:** 속도계, 신호, 메시지, 통계, 프로파일러를 Painter로 그립니다. 거리표 줄은 `kilometrePostLabel`(`경부선 12k345`): 노선은 `Route::chainageOf`, 세계에서 만든 노선은 `Route::chainageSpans`(25 m 간격 LRS 표본에서 노선이 바뀌는 자리마다 한 구간), 세계 모드는 `Simulation::chainageHook`(LRS).

### 2.7 운전실 `cab/`
- 3D 운전실입니다. `cab.json`이 glTF 모델의 노드를 버튼, 스위치, 레버, 계기, 램프로 지정합니다.
- 마우스로 조작합니다(`cab-api.md`). `cab.json`이 없으면 openBVE의 `panel.animated`를 씁니다.

### 2.7.1 관제센터 `ctc/`
- **`ControlCenter`:** 노선 옆 관제센터 건물과 관제실을 노선 데이터로 메모리에서 만듭니다(파일 없음). 대형표시반(폐색 점유·진로·보류·신호·전철기·열번창·시계), 관제 콘솔, 진로 제어반 버튼, 관람석.
- 배치와 표시 문구는 선택 사항인 JSON 파일로 바꿉니다(`ctc.md`). 글자는 텍스처로 구워 사용자 캐시에 둡니다.
- 버튼이 낸 지시는 `game/ControlDesk`가 받아 시뮬레이션이나 서버로 보냅니다.
- 연동 진로(`Route::interlocking`, 컴파일된 세계): 제어반의 진로 버튼 → `Action::Kind::Route` → `ControlDesk::interlock`(경합·쇄정 확인, 전철기 전환, 진입 신호 출발 허가). 설정 진로의 전철기는 손으로 못 바꿉니다.

### 2.7.2 세계 런타임 `world/`
컴파일된 세계(`RailSnapshot`)를 그대로 달립니다(`docs/world-compile.md` "세계 모드").
- **`WorldFollower`:** `TrainSim`의 `TrackFollower`. 열차 좌표 ↔ 위상 위 링크 사슬(전철기 상태대로 `Topology::next`), 차막이, 자세(선형 → ECEF → 앵커 ENU → 엔진 축), 제한 속도, 궤간. `WorldTrack`이 스냅샷·전철기 상태·앵커를 나눠 씁니다.
- **`WorldScene`:** 파티션(부분)별 배치(선로 조각, 승강장과 20 m마다 조명주, 신호기, 거리표, 노선 오브젝트: 패키지 `assets/`의 모델)를 카메라 거리로 만들고 버림. 선로는 선형의 현(chord)을 따라 놓은 곧은 조각입니다. 조각 길이는 처짐 1 cm 이하로 5·10·15·20·25 m 중에서 고르고, 기울기는 배치 회전으로 줍니다. 그래서 실측처럼 곡률이 늘 변하는 선로도 조각 메시가 길이별 몇 개뿐이고 나머지는 인스턴스입니다(경부선 세계: 구간 하나의 2,075조각이 메시 39개, 선로 메시 973 MB → 17 MB). `OTS_WORLD_DEBUG=1`이면 파티션마다 배치·고유 객체 수를 남깁니다.
- **`WorldSignals`:** 폐색 점유(열차 아래 edge 구간), 신호 현시(전체, 그리고 내 열차를 뺀 차상 수신용), 진로 진입 신호, 다음 신호·다음 대향 전철기, 열차 앞 신호·edge 목록(`along`).
- **`WorldDriver`:** AI 열차 운전(경로, 제한, 신호, 앞 열차, 정차, 단선 구간 잡기 `WorldDispatch`, 다른 길 다시 찾기). 진로·전철기·운전 허가는 건드리지 않고 신호가 보이는 대로만 달립니다.
- **`WorldDispatcher`:** AI 열차의 관제. `WorldSession::afterStep`이 매 걸음 부르며, 열차마다 경로의 진로를 1.5 km 앞에서 요청하고(`WorldControl::setRoute`), 진로가 없는 전철기를 800 m 앞에서 돌려 붙들고, 길을 바꾼 열차의 쓰지 않은 진로를 풀고, 진로 없는 진입 신호에 선 열차에 운전 허가를 줍니다. 세계 파일의 `operator`가 허가 규칙을 정합니다.
- **`WorldControl`:** 세계 관제(`rail::Interlocking` 진로 설정·해정·자동 해정, 손 전철기 전환과 점유·쇄정 거부, 배선도 배치). `WorldTrack::mayThrow`로 AI와 `K`도 쇄정을 지킵니다.
- **`WorldTerrain`:** 세계 모드 지형(DEM → 타원체고 → 앵커 ENU, 모든 edge 10 m 샘플의 가장 가까운 선분으로 노반·깎기·쌓기·다리 골짜기, 터널(능선·갱구 구멍, AssetLibrary 라이닝·갱문), 파티션별 타일을 로더 스레드에서 `terrain::buildTile`로). `WorldScene`이 파티션 배치에 붙입니다.
- **`WorldSave`:** 세계 모드 저장·불러오기(`rail::SaveData` + 열차 속도·운전실, 시계, 마친 AI 열차; `resolveSave`로 마이그레이션, `WorldDriver::resume`으로 AI가 그 자리에서 다시 경로).
- **`WorldService`:** 운행 모드(`--service`). 내가 운전하는 운행의 정차역(시간표 시각, 정지 위치)과 실제 도착·출발, 정지 위치 오차, 지나친 역을 기록하고 HUD 줄과 알림을 만듭니다. `WorldSession::driveService`가 그 운행을 AI 교통에서 빼고, 그 길(`WorldDriver::prepare`, 내 열차 좌표에서 시작)을 관제에 AI 열차처럼 넘겨 진로를 잡게 합니다.
- **`WorldRun`/`WorldSession`:** 세계 열기(컴파일·캐시, 시작 위치), `Simulation`에 붙이기(내 열차 추종기, AI 운전기, 신호 갱신·HUD 신호, 보안장치·플러그인 지상 정보 `Simulation::tracksideHook` → `safety::Trackside` + `TravelProfile`).
- `sim/TrackFollower`: `TrainSim`이 `Route` 대신 다른 선로를 달리게 하는 인터페이스(없으면 기존 그대로).

### 2.8 하늘, 지형
- **`sky/Atmosphere`, `Astronomy`**
  - 레일리, 미, 오존 산란으로 하늘색을 계산합니다.
  - 날짜, 위치, 시각에서 해와 달의 위치를 구합니다.
  - 별 지도는 NASA와 ESA 자료입니다(EXR은 TinyExr로 읽습니다).
  - 같은 모델이 CPU에서도 돌아가서, 장면 조명과 안개 색이 하늘과 어긋나지 않습니다.
- **`terrain/`**
  - 수치표고모델(DEM)에서 노선 주변 지형을 만듭니다(`terrain.md`).
  - 선로 밑은 평평한 노반으로, 옆은 깎기와 쌓기 비탈로 다듬습니다.
  - 지면이 선로보다 훨씬 높으면 터널을 만들고, 높은 교량 밑의 골짜기는 그대로 둡니다.

### 2.9 소리 `audio/`
- **`SoundManager`, `SoundCfg`, `TrainSounds`:** openBVE `sound.cfg`의 주행음, 제동음, 도어, 경적을 차량에 붙입니다.
- **`VVVF`:** 인버터의 PWM을 실시간으로 합성해 VVVF 구동음을 냅니다(`vvvf.md`).
- **`RailNoise`(주행음 합성):** 차량마다 주행음을 녹음 대신 음원에서 만듭니다(`[sound] railSynthesis`, 기본 켬: 꺼짐이면 `sound.cfg`의 run·flange 샘플). 차량 프레임에 스트림 하나(`RailNoiseCars`, 32 kHz, 디버그 빌드에서도 최적화). 내 열차와 가까운 AI 열차(`TrafficSounds`) 모두.
  - 바퀴와 레일(물리 모델, Thompson의 TWINS와 Pieren 등의 철도 소음 가청화 방식을 실시간으로 단순화): 차축마다 바퀴 질량(600 kg)이 Hertz 접촉(F = C·δ^1.5, 바퀴가 뜨면 0)으로 레일을 누르고, 레일은 패드 위에, 침목은 도상 위에 있는 2층 궤도(감쇠가 큼)를 시간 적분합니다(샘플당 3단계).
    - 바퀴를 움직이는 것은 지나는 표면입니다. 레일 거칠기는 선로 위치에 고정돼 모든 바퀴가 같은 것을 지나고, 바퀴 답면 거칠기는 바퀴와 함께 돕니다. 이음매(`[sound] railJoints`, 기본 25 m, 0이면 장대레일)에서는 레일 끝의 처짐(0.45 mm, 0.5 m), 레일마다 다른 높이(±0.15 mm, 이음매에서 15 cm 경사로 이어짐), 접촉면(약 12 mm)으로 평균한 틈이 더해집니다.
    - 소리는 레일 속도(방사 효율로 고역 통과), 침목 속도(낮은 쿵), 접촉력 변화로 흔들리는 바퀴 모드(감쇠 ζ 0.02, 아주 작게)에서 나옵니다. 구름 소음과 이음매의 덜컹이 같은 모델에서 나오고, 대차의 두 차축과 다음 차량의 리듬은 차축 위치에서 저절로 나옵니다.
    - 차축 위치는 합성 스레드가 샘플마다 속도로 적분합니다. 합성은 게임보다 약 50 ms 앞서 돌아서, 게임이 준 위치와 늘 조금 어긋납니다. 그 차이는 1초 시간 상수로 조금씩 따라갑니다(속도의 최대 2%). 20 m 넘게 벗어나면(순간 이동, 처음) 그 위치를 그대로 씁니다. 예전에는 프레임마다 차이의 1/4만큼 위치를 옮겼습니다. 그러면 바퀴가 레일 표면 위에서 튀어서 절구에 모래를 넣고 가는 듯한 잡음이 났습니다.
    - 이음매 충격음은 속도와 함께 커지고(30 → 100 km/h에서 약 +14 dB), 시속 10 km에서는 거의 들리지 않습니다.
    - 처음 만든 공진기 방식(레일·바퀴 울림을 긴 사인파로)은 종소리처럼 들려 버렸습니다.
    - 지면의 소리원(`TrackSound`): 청자에서 가장 가까운 선로 지점에 고정되어 도플러가 없습니다. 선로 진동은 모든 차축의 진동이 레일을 따라 선로 감쇠율(dB/m, 주파수별)로 줄어든 합이라 통과 전후에도 울립니다. 후류는 꼬리가 지난 뒤 속도³에 비례하는 난류 소음이 2초 시간 상수로 줄어듭니다.
    - 레일의 울림: 레일은 긴 쇠막대라, 친 진동이 굽힘파로 수십 m 퍼지며 주파수마다 다른 속도로 감쇠합니다. 0.6~4.8 kHz 대역 일곱 개의 잡음으로 만듭니다(이음매 처짐 0.08 mm, 단차 0.08 mm: 이음매가 바람·구름 소리를 덮지 않게 녹음의 크기 변화 3.4~4.2 dB에 맞춤). 차축이 이음매를 지나는 순간(샘플 단위)에만 울림이 시작됩니다. 세기는 속도, 그 이음매의 처짐, 차축의 축중·스프링 아래 질량에 따르고, 약 70 ms 시간 상수로 줄어듭니다. 처음에는 접촉력 급변이 평소의 3배를 넘으면 울리게 했는데, 거친 답면에서도 수시로 울려 이음매가 아닌 곳에서 소리가 났습니다. 한 음이 아닌 거친 금속성 꼬리, 즉 "덜컹"의 "컹"이 됩니다. 이게 없으면 충격이 4 ms 만에 끝나 "플라스틱 파이프에 빗방울"처럼 들렸습니다. 녹음에서 이음매 충격 뒤 1~4 kHz가 줄어드는 모양(10 ms −5, 40 ms −8, 70 ms −11 dB)에 맞췄습니다.
    - 이음매마다 처짐 깊이(0.4~1.6배)·길이·틈이, 바퀴마다 하중(±10%)과 답면 거칠기가 달라 같은 충격이 기계적으로 반복되지 않습니다.
  - 차량마다 하부 구조(축중, 스프링 아래 질량, 바퀴 지름, 축 간격, 대차당 축 수, 바퀴 울림·감쇠, 답면 거칠기, 기어 잇수)는 열차 폴더의 `opentrainsim.json`(`docs/train-sound.md`, openBVE는 읽지 않음)에서 읽습니다. 기관차(동력차)·객차를 따로, 또는 전체를 같게 정합니다(`TrainDef::railVehicles`, `loadTrainExtras`).
  - 스레드: 합성은 전용 스레드(역할 Audio, `audio.rail`)가 차량마다 링 버퍼에 약 50 ms 앞서 만듭니다. 오디오 스레드의 스트림 콜백은 복사만 하고, 게임 스레드는 다음 입력만 넘깁니다. 처음에는 오디오 스레드가 오디오 잠금을 쥔 채 37량을 합성해(코어 3개 분량) 그 잠금을 기다리는 게임 스레드가 끊겼습니다. 밀리면 그 차량 소리만 잠깐 빕니다.
  - 열차마다 청자에게 가장 가까운 8량, 600 m 안만 합성합니다(멀어지는 끝은 거리 감쇠로 사라짐). AI 열차는 800 m 안이면 들리고, 48량까지 소리를 받습니다(전에는 16량이라 37량 KTX의 뒤 21량이 조용히 지나감).
  - 비용: 차량당 코어의 2.1%(차축당 표면 높이는 샘플당 한 번, 바퀴 답면은 둘레 표, 샘플당 2단계). 300 km/h KTX가 지나갈 때 합성 스레드 21%, 오디오 스레드 1%.
  - 공기: 넓은 대역 잡음, 속도의 세제곱(60·log v dB), 앞뒤 차량은 두 배. 고속에서 주가 됩니다. 낮은 성분(133 Hz 중심, 넓게: 팬터그래프, 대차 공동, 차체 주변 흐름)과 중간 성분(1.8 kHz)으로 이뤄집니다.
  - 스펙트럼 맞춤: 오송역을 300 km/h로 지나는 KTX 녹음 두 개(YouTube)와 비교했습니다. 가장 큰 구간의 1/3 옥타브 대역을 두 녹음 평균에 맞췄습니다(40 Hz~12 kHz 평균 오차 7.4 → 2.1 dB, 무게중심 1664 → 925 Hz, 녹음은 851·1115 Hz). 대상은 공기 소음 두 성분의 크기·중심·폭, 바퀴·레일 소리 크기이고, 출력에는 10 kHz 저역 통과를 둡니다. 녹음에는 마이크 특성과 바람이 섞여 있습니다.
  - 기어: 동력차의 기어 맞물림 음(바퀴 회전 × 87)과 2배음, 견인력에 따라 커짐.
  - 곡선(Thompson 등의 곡선 스킬 소음 리뷰와 국내 여객열차의 급곡선 선로마찰음 녹음 분석을 따름): 모두 물리 시뮬레이션입니다(`stepSqueal`). 선두 바퀴의 축방향 모드 26개(차마다 700~1100 Hz의 스킬 모드, ζ 3·10⁻⁴, 그 위 14 kHz까지)를 레일의 횡 크리프력이 밀고, 반경방향 모드 8개(2.2~3.6 kHz 스킬 모드)를 제륜자의 접선력이 밉니다. 접촉력은 마찰 법칙과 모드 응답을 함께 Newton 법으로 암시적으로 풀어, 붙었다 미끄러져도 됩니다. 모드 주파수는 반암시적 오일러의 주파수 뒤틀림을 미리 보정합니다. 횡 크리프 마찰은 포화(5·10⁻⁴)한 뒤 미끄럼과 함께 0.45에서 0.30으로 떨어집니다. 그 음의 기울기가 모드 감쇠를 넘으면 스틱-슬립 한계 주기가 되어 고조파 빗살을 냅니다. 받음각은 반축거/R에서 원추도의 조향분(R 600 m)을 뺀 값이라, R 400 m 근처부터 납니다. 하중은 수직 모델의 접촉력입니다. 레일 표면의 마른 정도(9 m 규모), 받음각 흔들림(14 m), 마찰의 짧은 변화(0.2 m)와 접촉면 돌기의 넓은 대역 흔들림(±5 %)이 선로를 따라 바뀌어, 스킬이 났다 그쳤다 합니다. 일정을 정하는 상태 기계는 없습니다. 옆으로 미끄러지며 돌기가 부딪히는 거칠기 잡음(마찰과 미끄럼 속도에 비례, 9 kHz 위에서 줄어듦)이 레일을 옆으로 흔듭니다. 레일은 모빌리티가 매끄럽고 방사가 2 kHz까지 오르므로, 녹음처럼 315 Hz~16 kHz에 빈 곳 없는 넓은 대역 비명이 깔리고 그 위에 바퀴의 고조파가 섭니다. 제륜자 마찰은 느려질수록 가파르게 커져 약 3 m/s 밑에서 서기 직전 끽 소리가 납니다(반경방향 모드는 방사 0.02배). 소리는 바퀴 표면 가속도(4 kHz 밑은 f⁴로 방사 감소: 절직경이 많은 모드는 면이 상쇄됨)와 레일 속도에 지면 반사(0.5배, 바퀴 0.45 m와 귀 1.6 m 높이로 청자 거리에서 정한 경로차, 공기 난류로 ±8 % 흔들림)를 더한 것입니다. R 250에서 주행음보다 약 13 dB 큽니다. 곡선 소리는 주행음의 10 kHz 상한과 따로, 가까이에서는 16 kHz까지 공기 흡수 필터를 거칩니다.
  - 제동: 제륜자 마찰 잡음과 서기 직전의 끽 소리(같은 스틱-슬립 파형, 낮은 모드).
  - 거리에 따른 공기 흡수(고음 감쇠)와 객실 안의 둔한 소리는 합성기가, 방향·거리·도플러·잔향은 오디오 시스템이 맡습니다.
  - 확인: `ots_check --rail-sound <out.wav> [km/h] [거리 m] [량] [이음매 m]`(`OTS_RAIL_CURVE=<m>`이면 그 반경의 곡선)이 지나가는 열차를 고정된 청자 위치에서 들은 소리(전파 지연으로 생기는 도플러, 거리 감쇠, 좌우)를 스테레오 WAV로 만들고 크기를 알려 줍니다. 시험 `rail_noise`: 이음매 친 횟수(4축 × 200 m / 25 m = 32), 정지 시 무음, 속도에 따른 크기, 곡선 마찰음, 클리핑·NaN 없음.
- **`Ambience`(공간 소리, `ambience.md`):** 열차 밖 장소의 소리입니다(`[sound] ambience`, 기본 켬). `data/assets/sounds/ambience/`에 녹음이 있으면 녹음 층을 쓰고, 없으면 합성합니다.
  - 녹음 층(`AmbienceBeds`): 바람(나무, 풀, 강풍), 비(약, 강), 새(새벽, 낮), 귀뚜라미, 매미, 개울, 도시 11종입니다. 크기는 `bedLevels`가 날씨, 시각, 달, 서식지로 정합니다. 층마다 녹음 하나의 임의 위치에서 25~70초 틀고, 다른 녹음으로 4초 equal-power 크로스페이드로 넘어갑니다. 녹음은 `AmbienceClips`의 별도 스레드가 필요할 때 읽고(오디오 스레드는 기다리지 않음), 쓰지 않으면 놓습니다. 녹음과 함께 쓸 때 합성기는 가선 에올리안 음만 냅니다. 청자 좌우 5 m의 세계 위치에 32 kHz 스트림 두 개를 두고, 서로 다른 시드로 만들어 좌우로 퍼지게 합니다. 합성이 가벼워 오디오 스레드의 스트림 콜백에서 바로 만듭니다.
  - 입력: 날씨(`SoundManager::setWeather`, 렌더러의 `Weather`: 지면 풍속은 구름 높이 풍속의 절반, 비, 눈), 시뮬레이션 시각, 선로 위치의 서식지(`AmbienceMap`: 노선 옆 `<이름>.ambience.json`의 구간, 끝 50 m에서 섞임, 없으면 시골 선로), 터널(`AcousticMap`: 터널이면 0, 역이면 0.8배).
  - 바람: 두 Ornstein–Uhlenbeck 과정(2.5 s, 12 s, 풍속의 ±15%·±25%)으로 돌풍을 만듭니다. 소리는 돌풍에 따라 음높이가 움직이는 공진 대역(80 + 10U Hz)과 낮은 울림(35 + 4U Hz)입니다. 지면 6~14 m/s부터는 가선 세 가닥의 에올리안 음(0.2·U/d, d = 12, 6, 3.5 mm)도 납니다.
  - 나뭇잎·풀: 핑크 잡음(Kellet 필터)을 200 Hz~7 kHz로 제한한 바스락거림이 바탕입니다. 풀은 이 잡음을 0.6 s 늦게 따라가는 바람 세기로 키웁니다. 나뭇잎은 같은 잡음을 바람 세기에 비례하는 빈도의 알갱이(25 ms 감쇠)로 끊고 1.8 kHz 대역으로 거릅니다.
    - 처음에는 3~5 kHz의 짧은 알갱이 수천 개를 썼는데, 이것들이 이어져 쉭 하는 소리가 되면서 브레이크 공기 빼는 소리처럼 들렸습니다.
    - 그 다음 버전(1.5 kHz·950 Hz 좁은 대역, 깊은 돌풍)도 청보리밭 녹음에 비해 250 Hz 아래가 비고 1~4 kHz가 솟았습니다. 크기 변화도 표준편차 5~8 dB로, 녹음의 2.7 dB보다 훨씬 컸습니다. 지금은 대역 차이 평균 약 2.6 dB, 크기 변화 3.1 dB입니다.
  - 새: 다섯 마리가 저마다의 노래(2.2~6.4 kHz, ±1.2옥타브 훑기, 음절 30~150 ms, 일부는 떨림)를 부릅니다. 부르는 간격은 활동도(새벽 합창, 낮, 해 질 녘, 밤 순으로 줄어듦, 비·센 바람·눈에 줄어듦)에 반비례합니다. 귀뚜라미는 밤에 22 ms 펄스 세 번을 1.8~3.2 Hz로 반복합니다.
  - 확인: `ots_check --ambience <out.wav> [날씨|풍속] [시각] [서식지] [초]`.
- **`Mic`:** OpenAL 캡처로 마이크 입력을 받습니다(무전 PTT).
- 무전 출력: `playRadio`, 실시간 음성 스트림(`startLiveRadio`).

### 2.10 멀티플레이 `net/`
- **`TLS`**
  - BoringSSL을 쓰고, TLS 1.3만 허용합니다.
  - ECH로 서버 이름(SNI)까지 숨깁니다. 키는 7일마다 바꿉니다.
  - 서버 인증서는 SHA-256 지문으로 고정합니다(pinning).
  - 초대 링크 형식은 `ots://host:port/name?fp=&ech=`입니다.
- **`QUIC`**
  - ngtcp2 기반 QUIC 엔드포인트입니다.
  - 신뢰 메시지는 양방향 스트림 하나에 길이를 앞에 붙여 보냅니다.
  - 열차 상태와 음성은 데이터그램으로 보냅니다.
    - 열차 상태는 고정 부분(틱, rail 0 위치, 속도, 핸들, 출입문 …) 뒤에 확장 `[u8 태그][u8 길이][바이트]`를 붙입니다. 태그 1은 선로 그래프 위치(보낸 쪽 열차 좌표 x, 그 아래 링크의 edge·dir·k)입니다. 받는 쪽은 이것으로 원격 열차를 지선·삼각선·루프 위에도 정확히 놓고, 없으면(이전 버전) 고정 부분의 rail 0 위치로 놓습니다. 이전 버전은 고정 부분 크기만 확인하므로 확장을 무시합니다. 태그 2는 컴파일된 세계 위치(세계 모드: edge 번호, 역방향 여부, offset, 보낸 쪽 열차 좌표 x)입니다. 받는 쪽 `WorldSession`이 원격 열차마다 `WorldFollower`를 두고 가까운 수신 상태의 edge 위치에 붙인 뒤 x 차이만큼 옮기며, 그 열차는 받는 쪽 세계 신호의 점유에도 들어갑니다.
    - 고정 부분의 위치는 열차 높은 쪽 끝의 rail 0 위치, 속도는 rail 0 방향 속도입니다(`Simulation::localState()`).
  - Retry 토큰, 접속 속도 제한, 핸드셰이크 시간 제한을 둡니다.
- **`Protocol`**
  - TLV 메시지: Hello, Welcome, Reject, PlayerInfo, DispatchMessage, RadioText, SwitchMessage, TrainOrderMessage(관제사의 열차 지시: 열차 키 `p<id>`·`ai:<이름>`, 종류, 서행 속도; 서버는 관제사의 것만 모두에게 중계, 받은 게임은 `applyTrainOrder`).
  - 열차 상태 인코딩과 수신 상태의 타당성 검사(`plausible`)도 여기 있습니다.
- **`Session`**
  - 서버(`SessionServer`)는 다음을 검사합니다: 프로토콜 버전, 노선 해시, 비밀번호, 정원, 관제사는 한 명만.
  - 서버는 상태와 음성을 중계하고, 관제 지시의 권한을 가지며, 출발 위치를 배정합니다.
  - 클라이언트(`SessionClient`)는 30 Hz로 자기 상태를 보내고, 서버 틱에 맞춰 관제 지시를 적용합니다.
- **`Voice`:** Opus 음성 채팅입니다. 16 kHz, 20 ms 프레임이고, 지터 버퍼, 손실 은닉(PLC), 무전기 필터가 있습니다.
- **`tools/Server.cpp`:** 전용 서버입니다. 실행하면 초대 링크를 출력합니다.
- **`HTTPServer`:** 게임 루프에서 매 프레임 돌리는 작은 HTTP/1.1 서버(논블로킹, 요청당 연결 하나, 요청 크기 한도 기본 64 KiB·`start()`에서 지정, 기본 127.0.0.1). 웹 관제반과 `ots_editor`(16 MiB)가 씁니다.
- **`ctc/CTCWeb`:** 웹 관제반(`ctc.md` "웹 관제반"). 모든 열차를 똑같이 목록·배선도에 두고 열차마다 지시(`TrainOrder`: 정지·출발 보류·출발 허가·서행; `Simulation::playerOrder`, `PlayerTrain::order`, `TrafficTrain::order`; AI 운전기가 따름). 페이지(SVG를 브라우저에서 그림)와 `/api/layout`·`/api/state` JSON, 지시 `POST /api/signal`·`/api/switch`·`/api/dispatch`(헤더 `X-OTS-CTC: 1` 필수, 멀티플레이에서는 관제사만 서버를 거쳐). 세계 모드는 `WorldControl`, 노선은 rail 0 폐색·역·전철기.

### 2.11 무전과 음성 `radio/`, `voice/`
- **`radio/Radio`**
  - 무전 절차는 JSON 상태 기계입니다(`content/radio/procedures.ko.json`): 출발, 신호, 정지 지시, 서행 지시, 해제, 고장.
  - `PhraseBank`는 정해진 문형을 조합해 문장을 만듭니다.
  - `RadioDesk`는 교신 진행과 AI 관제사(1.5초 후 응답)를 맡습니다.
- **`voice/NLP`:** LLM 없이 규칙으로 하는 한국어 이해입니다.
  - 수사 정규화: "백일" → 101.
  - 조사와 어미 제거, 동의어와 군말 처리.
  - 자모 단위 편집 거리로 인식 오류를 견딥니다.
  - 의도 점수를 매겨 판정합니다.
  - 사전은 `content/nlp/ko/*.json`에 있습니다.
- **`voice/TTS`**
  - sherpa-onnx와 Supertonic-3 모델로 음성을 합성합니다. 라이브러리는 실행 중에 불러옵니다.
  - 열차 번호는 "일공일"처럼 한 자리씩 읽습니다.
  - 합성 결과는 디스크에 캐시하고, 녹음 파일이 있으면 그 파일로 대신합니다.
  - 모델은 백그라운드 스레드에서 읽습니다(`RadioLink`: onnxruntime이 모델을 지으며 약 250만 번 할당해 로딩 경로에서 뺌). 준비되기 전의 관제 대사는 글자로만 나옵니다.
  - `radioTransmission()`이 무전기 효과를 입힙니다: 대역 제한, 포화, 송신음, 로저 비프.
- **`voice/STT`**
  - whisper.cpp(large-v3-turbo)를 Vulkan GPU로 돌립니다.
  - 기본으로 꺼져 있고 `[radio] speechRecognition = 1`일 때만 불러옵니다(`RadioLink`). 마이크는 멀티플레이 음성 채팅용으로 그대로 엽니다.
  - 공유 라이브러리를 `dlopen(RTLD_DEEPBIND)`으로 불러옵니다. 렌더러의 volk와 심볼이 겹치는 문제를 피하려고서입니다.
  - 현재 절차에서 나올 만한 단어를 initial prompt로 줘서 인식을 그쪽으로 유도합니다.
  - 앞뒤 무음은 에너지 기반으로 잘라 냅니다.
- **흐름:** G(PTT) 녹음 → STT → NLP 의도 판정 → `RadioDesk` 진행 → 관제 응답 TTS → 무전 필터 → 재생.

### 2.12 유틸리티 `util/`
- `Config`: INI 설정. 모르는 키도 보존해서 다시 저장합니다.
- `JSON`: JSON 파서. 컨테이너의 자식을 파서가 재사용하는 스택에 모았다가 정확한 크기의 벡터로 한 번에 옮깁니다(늘어나며 다시 할당하지 않음).
- `Text`: 코드 페이지 변환, 대소문자 무시 비교, VB6식 숫자 파싱.
- `Image`: 이미지 처리.
- `Paths`, `Platform`: 경로와 실행 파일 위치, 콘솔 설정.
- `ThreadPool`, `Profiler`: 게임 쪽 스레드 풀과 프레임 프로파일러. `FrameProfiler`의 단계(`frame.input`, `frame.sim` …)와 프레임 경계는 PHX 통합 프로파일러에도 들어갑니다.
- `Expected`: 오류를 값으로 돌려주는 타입.

---

## 3. 도구와 검사
- **`tools/Check.cpp`(`ots_check`):** 모드별 자동 검사입니다.
  - `--determinism`: 같은 입력이면 7200틱 결과가 같은지 봅니다.
  - `--georef <노선> <지형 설정> [패키지...] [--lang] [--tolerance 300] [--geojson 파일]`: 노선의 선로 그래프 형상을 지형 기준점의 근사 프레임으로 위도·경도에 옮기고, 역마다 같은 이름의 거시 선로망 시설과 거리를 봅니다. 시설의 `accuracyM` + 허용 거리보다 멀면 실패합니다. GeoJSON에 rail 0 노선의 edge와 역을 적습니다.
  - `--geometry-selftest`: 좌표 변환 왕복(서울·대전·신의주·블라디보스토크·극지·고도 −100~10,000 m, 1 µm 이내), ENU 강체성, 10 km에서의 곡률 강하·연직 기울기, 엔진 축 대응, 원곡선·clothoid(심프슨 기준 1e-9 m 이내)·요소 이음매 연속성·종곡선, 횡메르카토르(UTM 원점과 45° 자오선 호의 알려진 값, 왕복, 등각성), 기준점 하나인 지형 지도의 거리를 시험합니다.
  - `--pack <패키지 디렉터리> <출력.otspkg>`: 패키지 디렉터리를 `.otspkg`로 묶습니다(같은 파일이면 같은 바이트).
  - `--macro <패키지 디렉터리 또는 .otspkg...> [--lang ko_kr] [--geojson 파일]`: 패키지들의 매니페스트를 읽어 의존 순서로 `macro.json`, `lines.json`을 모으고 거시 선로망을 검증합니다. 오류가 있으면 실패합니다. 예제: `examples/world/ExampleMacro`, `ExampleMacroEast`(가상 국가 코드 `zz`, 실제 철도 아님), `GyeongbuOSM`(OSM에서 만든 병점–서울 일대 견본).
  - `--compile <세계.world.json | 패키지...> [--select] [--cache 디렉터리] [--geojson] [--schematic out.svg [--ref 노선/기준]] [--path 출발 도착 [차량 옵션]]`: 세계를 컴파일하고 거시–미시 검증, 캐시 왕복, 배선도, 경로 탐색을 합니다(`docs/world-compile.md`). 오류가 있으면 실패합니다.
  - `--world-route <세계.world.json> [출력.route.json]`: 세계의 `drive`를 자체 노선으로 옮겨 적고, 만들어 역·신호를 출력합니다.
  - `--world-selftest [examples/world]`: 명세 §16의 경우를 내장 패키지로 시험합니다. 포트 연결 검사, 상세 파일 검사, 대체 구현·확장, 더블슬립·6포트 노드, 캐시 결정성·손상 거부, 현지화 패키지와 해시, 거시–미시 판정, 연동, LRS(상하선·거르개·힌트·방정식), 경로 탐색(궤간·전철화·단방향·역전·축중·한계·신호 체계), 배선도, 저장 호환(edge 분할 + 마이그레이션, 마이그레이션 없는 삭제 거부), 세계 달리기(직선·S자 곡선·역방향 경로의 rail 0이 컴파일된 선로와 맞는지, 역·출발 신호·속도 제한·보안장치, 루프선과 분기기, 복선 건넘선, 잘못된 `drive` 거부, 세션 키, 지형 기준점, 연동 진로 대응), AI 대피·추월(`examples/world/Overtake`, 열차 폴더는 `examples/trains/test-emu`), 세계 런타임(추종·스트리밍·신호, AI 교행·복선, 보안장치 지상 정보: 정지 신호 통과 비상제동, 관제: 진로 점유·경합·쇄정·통과 해정, 웹 관제반: API·헤더 거부·루프백, 열차 지시: 정지·해제·서행과 메시지 코덱, 거리표 배치, 원격 열차 세계 위치, 저장·불러오기 왕복과 이어 달리기, 지형: 합성 DEM 위 노반·자연 지면·타일 소유, 골격·형상 분리 캐시: 같은 선로·적재·축출·잘린 파일 거부).
  - `--content-selftest`: 자원 주소(정상·거부 사례, 정규 형식), 선택자, 주소 표, 패키지 경로와 디렉터리 원본(심볼릭 링크 탈출 포함), 매니페스트, 의존 해석 순서를 시험합니다.
  - `--rail-selftest [노선...]`: `rail::Topology` 단위 시험(분기기, 더블슬립, 모호한 천이·모순 조건 거부, 루프)과 `LegacyRouteAdapter` 전수 비교입니다. 노선마다 모든 edge 끝 × 양방향 × 앞 전철기의 모든 위치(범위 초과, 상태 없음 포함)에서 기존 `TrackNetwork::next()`와 결과를 대조하고, 모든 신호 구간이 edge 위에 놓이는지 봅니다. 노선을 주지 않으면 `examples/routes`의 시험선 둘을 씁니다.
  - `--graph <노선> <열차> [분] [기록.txt]`: 선로 그래프 회귀 기록입니다. 지선 역(`Route::branchStations`)이 있는 노선만 역 진행 뒤에 `|next<번호>`와 지선 역 진행을 덧붙입니다. 그래프(edge, node, 전철기, 모든 edge 끝의 `next()` 결과, 신호 구간)와 고정 주행 다섯 가지(직진, 건넘선, 지선 왕복, 삼각선 회차, 루프선 회차)의 열차 좌표·rail 0 위치(`main`)·rail 0 기준 운전 방향(`rh`)·edge 체인·역 진행을 IEEE 비트(16진)로 적습니다. 루프선에서 열차 좌표가 rail 0과 반대가 되는 순간 `placeRouteEnd`를 사본으로 검사하고, 기록에 `FAIL`이 있으면 실패합니다. 같은 입력을 두 번 기록해 다르면 실패합니다. 선로 그래프 코드를 바꾸기 전에 기록을 떠 두고, 바꾼 뒤 같은 빌드 환경에서 다시 떠서 `diff`로 비교합니다. 빌드나 플랫폼이 다르면 기록이 같다고 보장하지 않습니다. 시험선은 `examples/routes/GraphTest.route.json`(가상 배선)입니다.
  - `--net-selftest`, `--net-session`: TLS/QUIC과 세션을 실제 소켓으로 검사합니다.
  - `--nlp`: 말뭉치 의도 판정을 검사합니다.
  - `--radio`: 무전 절차를 검사합니다.
  - `--tts`, `--voice`: 합성한 음성을 인식기에 넣어 되읽기를 검사합니다.
  - `--net-voice`: 음성 채팅을 거쳐 받은 쪽에서 인식되는지 검사합니다.
  - `--stt`: 음성 인식을 검사합니다.
- **`tools/OSMImport.cpp`(`ots_osm_import`):** OpenStreetMap 추출(Overpass JSON)에서 거시 선로망 패키지(시설, 선로 거리로 잰 연결, 노선, 표시 이름, 출처 대응표 `provenance.json`)를 만듭니다. 다시 가져오면 대응표의 이름과 UUID를 다시 씁니다. 견본은 `examples/world/GyeongbuOSM`이고, 자세한 내용은 `docs/osm-import.md`에 있습니다.
- **`--frames N --screenshot f.png`:** 게임 스모크 테스트입니다. 프레임 번호 N−3에서 캡처를 요청하고 N프레임을 그린 뒤 벤치마크 수치를 찍습니다. GPU 복사가 끝나면 렌더 스레드는 RGB 픽셀을 소유한 작업을 I/O 스레드로 넘깁니다. PNG 생성과 파일 쓰기는 화면 제출과 겹쳐 실행되며 종료 시 남은 쓰기를 마칩니다. 동영상과 암전 진단은 별도 경로입니다.
- **`tools/FetchVoice.sh`:** 음성 모델과 라이브러리를 `data/voice/`에 내려받습니다.
- **`tools/Baseline.sh`:** 기준선 측정. CTest, 모든 `ots_check` selftest, `--determinism`, 화면 회귀, 벤치마크 N회를 돌립니다. 벤치마크는 vsync를 끄고 돌리고, `OTS_FRAME_LOG`로 프레임 원자료를 남기며, 첫 프레임 시간과 2% 판정 가능성을 적습니다. 검사가 하나라도 실패하면 종료 코드가 0이 아닙니다.
- **`tools/visual-regression.sh`:** 비교·렌더 종료 코드로 판정합니다. 기준 이미지가 없으면 실패하고(`--allow-missing`이면 "불완전", 종료 코드 2), `--update`는 종료 코드 3입니다. 기준 이미지 위치는 `OTS_VR_REF`로 바꿀 수 있습니다.
- **`phxctl`(`tools/Phxctl.cpp`):** 실행 중인 PHX 런타임을 들여다보고 원격으로 끕니다([engine-kernel.md](engine-kernel.md) 6.9). `phxctl profile status|mode|start|stop|capture --frames N|--duration 10s|spike <ms>|top|reset|export <file>`로 통합 프로파일러를 다룹니다.
- **`tools/Ablation.py`:** 같은 세션 A/B/n 프레임 시간 비교입니다. 여러 실행 파일·환경 변수 조합을 번갈아 돌려 평균, 표준편차, Welch t, 중앙값·P95·P99·최대를 냅니다. 런타임 오버헤드 조사와 프로파일러 모드 비용 측정에 썼습니다(개발 도구이며 런타임이 아닙니다).
- **`tools/FetchAssets.sh`:** 외부 에셋을 `data/assets/`에 내려받습니다. ambientCG(CC0) 1K 텍스처 `Rocks006`(도상), `Tiles038`(승강장 윗면), `Concrete034`(승강장 벽)와, Wikimedia Commons의 자동문 구동음(ezwa, 공개 도메인)을 ffmpeg로 잘라 만든 `psd-open.wav`·`psd-close.wav`, `tools/AmbienceSources.txt`에 적은 radio aporee 현장 녹음(archive.org, Public Domain Mark) 약 140개를 90초씩 자른 `sounds/ambience/<종류>/`(공간 소리)입니다. curl, unzip, ffmpeg가 필요합니다. 재배포하지 않으므로 저장소에 넣지 않습니다.
- **`tools/PluginHost`:** openBVE .NET 플러그인을 실행하는 C# 호스트입니다.

## 4. 빌드
- 명령: `cmake -S . -B build -G Ninja && cmake --build build --target openTrainSim`
- `cmake/Net.cmake`: BoringSSL과 ngtcp2를 받아 빌드합니다.
- `cmake/Voice.cmake`: whisper.cpp를 공유 라이브러리로, Vulkan 백엔드와 함께 빌드합니다.
- 정적 라이브러리 구성: `ots_core`, `ots_game`, `ots_net`, `ots_radio`, `ots_stt`. 실행 파일은 `openTrainSim`, `ots_server`, `ots_check`, `ots_survey`, `ots_osm_import`, `ots_world_export`(측량 노선 → 상세 세계 패키지, `docs/world-export.md`), `ots_editor`(브라우저 노선 편집기)입니다.
- Release 빌드는 LTO를 켭니다. `OTS_NATIVE`를 켜면 x86-64-v3용으로 빌드합니다.
