# PHX 런타임: OS형 엔진 구조

PHX 엔진(`engine/phx`)을 운영체제를 본뜬 독립 실행 환경으로 바꾸는 설계와 이행 기록입니다. 개편 자체는 확정된 결정이고, 이 문서는 **어떻게** 하는지를 다룹니다. 설계 논의는 Claude·Codex 토론 두 번(`tools/DebateArena/DebateRecords/`)을 거쳤습니다.

표기:
- **[사실]** 저장소에서 확인한 것
- **[설계]** 이 문서가 정하는 것
- **[가정]** 아직 검증하지 않은 것
- **[측정]** 실제로 잰 값

각 단계의 상태는 [8. 이행 단계](#8-이행-단계와-완료-기준)에 적습니다.

## 1. 현재 구조 분석 [사실]

| 영역 | 지금 | 위치 |
|---|---|---|
| 실행 진입 | 게임 실행 파일의 `main` → `runGame`. 엔진은 정적 라이브러리 모음(`phx_core`, `phx_jobs`, `phx_ui`, `phx_engine`, `phx_audio`) | `src/Main.cpp`, `engine/CMakeLists.txt` |
| 작업 실행 | 세 갈래: `phx::jobs::JobSystem`(Chase-Lev 덱, 우선순위 3단계, `ThreadRole` Supervisor/Render/Worker, 128바이트 잡·96바이트 페이로드) — 게임에서는 메뉴(`Menu.cpp`)만 임시로 씀. 게임 로딩은 `ots::ThreadPool`(`std::function`, 우선순위 7단계, 승격·취소·예약 워커) — `submit` 3곳(`TextureCache`, `MeshCache`, cook). 음성 `STT`/`TTS`와 `terrain/Geo`는 스레드를 직접 만듦 | `engine/phx/jobs`, `src/util/ThreadPool.*` |
| 스레드 역할 | 게임 스레드(Supervisor)가 프레임을 이끌고, 기록·제출·present는 렌더 스레드(Render), 시뮬레이션 스텝은 Physics 스레드가 게임 스레드와 겹쳐 돌림. 오디오(Audio), I/O(IO), 로그(Logging), 멀티플레이 네트워크(Network)도 각자 스레드 | `Game::frame`, `src/game/TaskThread.cpp` |
| 플랫폼 | GLFW(시스템 또는 내려받음) 위의 `phx::Window`, `ots::Platform`(경로·프로세스·콘솔, 164줄). 정적으로 고른 플랫폼별 코드 | `engine/phx/platform`, `src/util/Platform.cpp` |
| 핸들 | `rail::Handle<Tag>`(타입 안전, 세대 없음), `ObjectId`/`TextureId`/`MaterialId = u32`. `MaterialTable`은 해제한 슬롯을 다시 씀(옛 ID가 새 재질을 가리킬 수 있음) | `src/rail/Handle.hpp`, `src/render/TextureCache.*` |
| 통신 | 직접 호출과 `std::function` 콜백(예: `Renderer::setWorldScene`의 aspect/doors). `TripleBuffer`(SPSC 최신 스냅샷)가 있으나 게임에서 안 씀 | `engine/phx/core/TripleBuffer.hpp` |
| 메모리 | VMA(GPU), `FrameArena`(프레임별 GPU 업로드), 나머지는 기본 할당기 | `src/render/FrameArena.*` |
| 관측 | `Profiler`(CPU 단계), `GPUProfiler`, `--trace`, HUD 통계, `OTS_*_DEBUG` 로그 | `src/util/Profiler.hpp` |
| 결정성 | 60 Hz 고정 스텝, `Simulation::stateHash()`(일부 상태만), `ots_check --determinism`(같은 입력 두 번) | `src/sim/World.cpp` |
| 실행 파일 | `openTrainSim`, `ots_server`, `ots_check`, `ots_editor`, `ots_world_export`, `ots_survey`, `ots_osm_import`. C# `PluginHost`는 별도 프로세스 | `CMakeLists.txt` |

드러난 문제:
- 실행기가 셋이라 스레드가 과다하게 생깁니다(oversubscription).
- 핸들 규약이 제각각입니다.
- 플랫폼 코드가 정적 선택이라 플랫폼 계층을 바꾸려면 다시 빌드해야 합니다.
- 시스템 사이 경계가 콜백으로 흩어져 있습니다.
- 엔진이 "실행 환경"이 아니라 게임이 초기화하는 라이브러리입니다.

## 2. 목표 구조 [설계]

```
phxboot (호스트 네이티브 부트로더, 실행 파일)
  ├─ dlopen → phxosal (OSAL 백엔드: libphxosal.so / phxosal.dll / libphxosal.dylib)
  └─ dlopen → phxkernel (커널 + Executive, 공유 라이브러리)
        ├─ Kernel: Scheduler(JobSystem), ThreadManager, IPC, Sync, Memory, Diagnostics
        ├─ Executive: ObjectManager/HandleManager, ModuleManager, ServiceManager, ResourceManager, GC
        └─ 모듈 적재 → 서브시스템(Graphics/Audio/UI/Physics/Networking) → 애플리케이션(OpenTrainSim)
```

원칙:
- **중앙은 정책, 메커니즘은 분산:** 커널은 규칙과 등록부를 갖고, 실제 데이터는 각 시스템의 연속 배열에 둡니다.
- **커널은 병목이 아님:** 고빈도 경로(렌더 루프, 시뮬레이션 스텝)는 직접 호출하고, 커널은 한 번 얻은 서비스 테이블을 통해 간접 호출 한 번으로 닿습니다.
- **경계는 C ABI, 안쪽은 C++20:** 모듈 사이에는 고정 폭 타입, 불투명 핸들, `{abiVersion, size}` 헤더가 있는 함수 테이블만 오갑니다. 예외, STL, C++ 소유권은 넘기지 않습니다.
- **인프로세스 IPC는 보안 경계가 아님:** 모듈은 한 주소 공간에 있습니다. 격리는 약속하지 않습니다.

## 3. 현재 → 목표 대응

| 목표 구성 요소 | 출발점 | 처리 |
|---|---|---|
| Bootloader | `src/Main.cpp`의 진입 | 새 `engine/phx/boot/Bootloader.cpp`. 게임 진입은 애플리케이션 모듈로(6단계) |
| OSAL | `phx/platform`, `util/Platform` | 새 `engine/phx/osal/{Linux,Windows,Darwin}` 공유 라이브러리. 기존 코드는 5단계에서 OSAL로 |
| Scheduler/Job System | `phx::jobs::JobSystem` | **보존·확장**(실행 클래스, 티켓, 승격·취소). `ThreadPool`은 어댑터로 바꾼 뒤 제거 |
| Thread Manager | `ThreadRole`, 개별 스레드 | 커널 등록부. `ThreadRole::Memory`(옛 GC), `Service` 추가(기존 값 유지) |
| IPC | 콜백, `TripleBuffer` | 포트·메시지·요청/응답·이벤트·채널·공유 버퍼. `TripleBuffer`는 최신 스냅샷 채널로 재사용 |
| Memory | VMA, `FrameArena`, 기본 할당기 | 할당기 인터페이스·등록·통계만. 기존 할당기 유지 |
| Diagnostics | `Profiler`, 로그 | 카운터 등록부. `phxctl`과 모니터가 같은 자료를 읽음 |
| Object/Handle Manager | `rail::Handle`, `u32` ID | 64비트 세대 핸들. 첫 적용은 `MaterialTable`(CPU 측). `rail::Handle`은 스냅샷 인덱스로 유지 |
| Module/Service Manager | 없음 | 새로 만듦 |
| GC | 없음 | 등록형 관리 힙에 한정, 비이동 증분 추적 수집기 |

## 4. 디렉터리와 바이너리 [설계]

```
engine/phx/
  abi/        C 헤더(계약의 원본): Types.h Handle.h Osal.h Boot.h Kernel.h Module.h Ipc.h Memory.h
  boot/       Bootloader.cpp → phxboot (실행 파일; 앱마다 같은 소스로 이름만 바꿔 빌드)
  osal/       Common.hpp(백엔드 공용 C++ 도우미), Posix.inl, Linux.cpp, Darwin.cpp, Windows.cpp
              → phxosal (MODULE 라이브러리, 플랫폼마다 하나)
  kernel/     Kernel.cpp(진입), Scheduler, ThreadManager, Ipc, Sync, Memory, Diagnostics, Osal(OSAL 클라이언트)
  executive/  ObjectManager, HandleTable, ModuleManager, ServiceManager, ResourceManager, Gc
              (kernel/과 executive/는 함께 → phxkernel 공유 라이브러리. 바이너리 분리는 필요가 입증되면)
  jobs/ core/ gpu/ render/ ui/ audio/ platform/  (기존. 서브시스템으로 남김)
```

- **바이너리 배치:** 실행 파일 옆에 `phxosal`, `phxkernel`, 앱 모듈을 둡니다. 부트로더는 자기 위치에서 찾고, `--osal`, `--kernel`로 바꿀 수 있습니다.
- **PIC:** 공유 라이브러리에 들어가는 정적 라이브러리는 위치 독립 코드로 빌드합니다(`CMAKE_POSITION_INDEPENDENT_CODE`).

## 5. 부팅과 종료 순서 [설계]

**부팅**
1. `phxboot`가 호스트 OS와 아키텍처를 컴파일 시점 상수와 `uname`/`GetNativeSystemInfo`로 확인합니다.
2. OSAL을 적재합니다. `phxOsalQuery(PHX_OSAL_ABI_MAJOR, &api)`를 찾고 `api->header.abiVersion` 주 버전이 같은지, `size`가 필수 접두부 이상인지 검사합니다. 실패하면 사람이 읽을 메시지와 함께 종료 코드 `PHX_BOOT_EXIT_OSAL`(=120)로 끝납니다.
3. 커널을 적재합니다. `phxKernelQuery()`로 커널 ABI와 요구하는 OSAL 버전을 받아 검사합니다. 실패하면 121로 끝납니다.
4. `PhxBootInfo`(버전·크기, OSAL 테이블, 호스트 정보, 인자, 실행 디렉터리, 앱 모듈 경로, 부팅 시각)를 만듭니다.
5. `phxKernelEntry(&bootInfo)`로 제어를 넘깁니다.

커널 진입 뒤:
- 커널이 하는 일: 로그·진단 초기화 → 스레드 관리자(호출 스레드를 Supervisor로 등록) → 스케줄러(워커 생성) → Executive(객체·서비스·모듈 관리자) → 서비스 등록 → 앱 모듈 적재 → `query → initialize → start` → `run(argc, argv)`
- `run`이 돌려준 값이 프로세스 종료 코드가 됩니다.

**종료** (역순)
1. 앱 `stop → drain → shutdown`
2. 의존 역순으로 다른 모듈 종료
3. 스케줄러 배수 후 워커 합류
4. 남은 객체를 누수로 보고
5. 커널 반환
6. 부트로더가 커널과 OSAL을 닫고 종료

## 6. 계약

### 6.1 ABI 규칙
- 모든 함수 포인터와 내보낸 함수는 `PHX_CALL` 호출 규약을 씁니다. x86-64에서는 플랫폼 기본값입니다.
- 정수는 고정 폭입니다. `bool`은 `uint32_t`로 넘깁니다.
- 구조체는 `PhxAbiHeader { uint32_t abiVersion; uint32_t size; }`로 시작합니다. 버전은 `(major << 16) | minor`입니다.
- **호환 규칙:**
  - 주 버전이 다르면 거부합니다.
  - 받은 `size`가 그 주 버전의 필수 접두부보다 작으면 거부합니다.
  - 부 버전에서 뒤에 붙은 필드는 `size`로 존재를 확인한 뒤에만 읽습니다.
  - 필드 추가는 끝에만 합니다. 기존 필드의 의미는 바꾸지 않습니다.
- **소유권:** 할당한 쪽이 해제합니다. OSAL이 만든 객체는 OSAL의 `destroy`/`close`로만 닫습니다.
- **문자열:**
  - 입력은 UTF-8 `PhxStringView { const char* data; uint64_t length; }`입니다. 호출 동안만 유효합니다.
  - 출력은 호출자 버퍼와 필요한 길이로 돌려줍니다.
- **오류:** 모든 호출은 `PhxResult`를 돌려주고, 값은 출력 인자로 받습니다. 예외는 경계를 넘지 않습니다. 경계 함수는 내부 예외를 잡아 `PHX_E_INTERNAL`로 바꿉니다.
- **구조체 배치:** 크기·정렬 검사는 지원 ABI(같은 프로세스)의 메모리 배치에 대한 것입니다. 직렬화(파일·네트워크)는 별도 규칙으로 정합니다(바이트 순서는 리틀 엔디언, 길이 검사).

### 6.2 OSAL (`abi/Osal.h`)
- **구성:** `PhxOsalApi` 하나에 영역별 함수가 있습니다.
  - Info: OS·아키텍처·페이지 크기·CPU 수
  - Clock: 단조 ns, 벽시계 ns, sleep
  - Thread: 생성·join·detach·이름·친화도·현재 id·yield
  - Mutex / Condition / Semaphore / Event: 생성·파괴·대기(시간 제한)·신호
  - File: open·read·write(부분 길이 반환)·seek·size·flush·close
  - Directory: 열거·생성·삭제·존재
  - Library: open·symbol·close·마지막 오류
  - Process: spawn(인자 배열)·wait(시간 제한)·terminate·close
  - Socket: TCP/UDP 생성·bind·listen·accept·connect·send·recv·close, 비차단 옵션
  - VirtualMemory: reserve·commit·decommit·release·protect, 정렬된 예약·purge(1.1)
  - Random: 보안 난수 `randomBytes`(1.2: Linux `getrandom`, Windows `BCryptGenRandom`, 약한 대체 없음)
  - Window: 생성·이벤트 펌프·크기·Vulkan 표면용 네이티브 정보
- **불투명 핸들:** 객체는 완전하지 않은 구조체 포인터(`PhxOsalThread*` 등)입니다. `pthread_t`, `HANDLE`, `HWND`, fd는 백엔드 안에만 있습니다.
- **스레드 제약:** Window는 메인 스레드 전용입니다(GLFW·Win32·Cocoa 공통 제약). 다른 영역은 어느 스레드에서나 부를 수 있지만, 한 객체를 동시에 파괴하는 것은 호출자 책임입니다.
- **백엔드:**
  - Linux: 완성·검증
  - Windows: Win32로 작성, 이 기기에서는 검증 못 함
  - Darwin: POSIX를 공유하는 뼈대, 검증 못 함
  - Window는 v1에서 `PHX_E_UNSUPPORTED`를 돌려도 됩니다. 기존 GLFW 창은 5단계에서 옮깁니다.

### 6.3 커널·Executive 경계
- **Kernel:** 실행(스케줄러·스레드), 동기화, IPC 전송, 메모리 정책, 진단. 객체 의미를 모릅니다.
- **Executive:** 객체 종류 등록, 핸들 발급·검증, 소유·의존 관계, 모듈·서비스 수명, 자원 등록부, GC. 커널 기능 위에 섭니다.
- **모듈에 보이는 것:** `PhxKernelApi` 하나(커널과 Executive 함수를 함께 담은 버전 있는 테이블)입니다. 모듈은 이것을 `query` 때 받습니다.

### 6.4 객체와 핸들 (`abi/Handle.h`)
- **형식:** 64비트 `{index:32, generation:24, kind:8}`입니다.
  - 무효값은 0입니다. index 0과 kind 0은 예약입니다.
  - 세대가 다 찬 슬롯은 폐기하고 다시 쓰지 않습니다.
- **타입 있는 핸들:** `HObject`, `HModule`, `HService`, `HThread`, `HFile`, `HSocket`, `HWindow`, `HPort`, `HChannel`, `HRenderer`, `HTexture`, `HMesh`, `HMaterial`, `HWorld`, `HAllocator`. C에서는 `struct { uint64_t value; }`로 서로 섞이지 않게 하고, C++에서는 같은 배치에 비교·해시를 붙입니다.
- **저장소:**
  - 저장소는 종류마다 따로 둡니다(`HandleTable<T>`: 연속 배열 + 세대 배열 + 빈 목록).
  - Object Manager는 종류 정보(이름, 개수, 소멸자, 소유 모듈)와 통계(생성·파괴·오래된 핸들 접근 수)만 중앙에 둡니다.
  - 공통 기반 클래스는 없습니다.
  - 내부 루프는 핸들을 한 번 풀어 얻은 인덱스나 포인터를 씁니다. 반복 조회와 전역 잠금을 하지 않습니다.
- **검증 구별:** 인코딩 검사(비트 범위)와 생존 검사(그 슬롯의 현재 세대와 같은지)는 다른 함수입니다.
- **CPU와 GPU 분리:** GPU에는 핸들이 아니라 별도 32비트 GPU 인덱스를 넣습니다. 그 인덱스의 재사용은 GPU 완료(프레임 펜스) 뒤입니다.

### 6.5 모듈과 서비스 (`abi/Module.h`)
- **진입:** `phxModuleQuery(const PhxKernelApi*, const PhxModuleApi**)`
- **함수 테이블:** `{header, name, version, dependencies[], initialize, start, stop, drain(timeoutNs), shutdown}`. 애플리케이션 모듈은 `run(argc, argv) -> int`를 더 가집니다.
- **상태 전이:**

| 지금 | 호출 | 성공 | 실패 |
|---|---|---|---|
| Loaded | initialize | Initialized | Failed → unload |
| Initialized | start | Running | Initialized(→ shutdown) |
| Running | stop | Stopped | Stopped(오류 기록) |
| Stopped | drain | Drained | Stopped(시간 초과: 언로드 거부, 프로세스 종료 때만 정리) |
| Drained/Initialized | shutdown | ShutDown → unload 가능 | ShutDown(오류 기록) |

- **drain:** 새 요청을 막고, 진행 중인 잡·콜백·요청이 끝날 때까지 기다립니다. 남은 객체·참조가 있으면 언로드를 거부합니다.
- **재진입과 핫 리로드:** 재진입 호출은 금지입니다. 핫 리로드는 v1 범위 밖입니다.
- **서비스:**
  - 모듈은 `registerService(name, version, table)`로 함수 테이블을 내놓습니다.
  - 다른 모듈은 `findService(name, minVersion)`으로 받아 직접 부릅니다(고빈도 경로).
  - 의존 선언 순서로 시작하고 역순으로 멈춥니다. 순환은 적재 오류입니다.

### 6.6 IPC (`abi/Ipc.h`)
- **헤더:** `PhxMessageHeader {uint16 version; uint16 flags; uint32 size; uint32 type; uint32 sender; uint64 sequence; uint64 targetTick; uint64 correlationId}` (40바이트)
- **기구:**
  - **포트(HPort):** 이름 있는 수신점. 유계 MPSC 큐로, 용량이 차면 `PHX_E_FULL`을 돌려줍니다(조용히 버리지 않음).
  - **요청/응답:** 수락된 요청은 성공·오류·취소·시간 초과 중 **정확히 하나**로 완료됩니다. 받는 포트가 닫히면 커널이 대기 중인 요청을 `PHX_E_CLOSED`로 완료합니다. 상대의 부작용이 정확히 한 번 일어난다는 보장은 아닙니다.
  - **이벤트:** 구독자 목록으로 비동기 배달합니다. 순서는 보낸 이 하나 안에서만 보장합니다.
  - **채널(HChannel):** SPSC 링으로 연속 데이터를 보냅니다.
  - **공유 버퍼:** `TripleBuffer`로 최신 스냅샷을 넘깁니다. 중간 값은 유실될 수 있습니다.
- **메시지 소유권:** 보낼 때 큐로 복사하고, 받을 때 호출자 버퍼로 복사합니다. 큰 데이터는 공유 버퍼 핸들로 넘깁니다(복사 없음).
- **결정적 입력:**
  - 시뮬레이션 입력 채널은 각 스텝 직전 경계에서 `(targetTick, sender, sequence)` 순으로 적용합니다.
  - 과거 tick의 입력은 다음 경계에 적용하고 "지연"으로 기록합니다.
  - 보장 범위는 같은 빌드·같은 플랫폼에서 한 클라이언트의 기록 재생입니다. 클라이언트 사이의 같은 tick 적용은 보장하지 않습니다.
- **종료:** 포트 닫기 → 새 메시지 거부 → 남은 요청 `CLOSED` 완료 → 큐 해제.

### 6.7 스레드와 스케줄링
- **역할(`ThreadRole`, `phx/core/ThreadRole.hpp`, ABI `PhxThreadRole`):** External=0, Supervisor=1, Render=2, Worker=3, Service=4, Memory=5("mem", 옛 이름 GC: 값은 같고 ABI에 `PHX_THREAD_GC` 별칭이 남음), Physics=6(시뮬레이션 스텝), Audio=7, IO=8(파일 읽기·쓰기), Network=9(소켓·연결 타이머), Input=10, Logging=11(로그 출력), UI=12(창 관리자·위젯·배치·도형·DWM 합성, "UI 스레드"). 뒤에만 덧붙입니다. 이름은 `threadRoleName` 하나로 씁니다(진단, 트레이스, 프로파일러 패널, 런타임 모니터).
- **누가 어느 역할인가:** 게임 메인 스레드 Supervisor(`main`: 창·입력·게임 루프, GLFW 제약으로 입력은 여기서 받음), 렌더 스레드 Render(`render`: `Renderer::submit`), 커널 워커 Worker, 시뮬레이션 스레드 Physics(`simulation`; 둘 다 `game/TaskThread`), 오디오 스레드 Audio(`audio`, `phx::AudioSystem`), I/O 스레드 IO(`io`, `util/IOThread`), 멀티플레이 세션의 네트워크 스레드(`SessionClient`) Network, 로그 스레드 Logging(커널 사본 `phx-log`, 앱 모듈 사본 `log`: `phx::log`는 core에 있어 커널을 부를 수 없으므로, 커널과 앱이 부팅 때 `log::setThreadRegistrar`로 등록 함수를 꽂습니다). 로딩용 `parallelFor`(`src/util/Parallel.hpp`)는 스레드를 따로 만들지 않고 `ThreadPool`(커널 워커)에 잡으로 넣습니다.
- **로그 스레드:** `phx::log`의 줄은 큐에 넣고 로그 스레드가 찍습니다(프레임 루프가 콘솔을 기다리지 않음). 에러는 큐를 먼저 비우고 그 자리에서 찍어, 바로 뒤에 죽어도 남습니다. 훅(`setHook`, 한 작업의 경고 모으기)은 그대로 동기입니다. `log::flush()`는 남은 줄을 부른 스레드에서 찍습니다.
- **네트워크 스레드:** `SessionClient`의 QUIC 엔드포인트는 네트워크 스레드만 만집니다(수신, 타이머, 송신, 1 ms마다). 게임 스레드는 보낼 것을 큐에 넣고, `poll`에서 받은 것을 꺼내 시뮬레이션에 적용합니다.
- **우선순위:** 역할과 별개의 개념입니다.
- **실행 클래스:** Critical, Frame, Streaming, Background, Idle. 클래스 안 순위(기존 `ThreadPool`의 Near/View/Ahead/Far)는 그대로 둡니다.
- **프레임 예산:** Background·Idle의 **시작량**을 제한합니다(선점이 아님). 기아 방지로 프레임마다 최소 한 개는 진행합니다.
- **서비스 스레드:** 오래 막히는 작업(STT, TTS, 블로킹 I/O, 오디오, GC)은 잡 워커가 아니라 커널에 등록된 전용 스레드로 돌립니다. 이름·역할·중지 토큰이 있고 진단에 보입니다.
- **워커 수:** 하드웨어 스레드 − 3(`kFrameThreads`: 게임 루프, 렌더, 시뮬레이션 몫, `defaultWorkerCount`). 전용 스레드는 워커 수에서 빼지 않습니다. 과다 경고는 계산하는 역할(Supervisor, Render, Worker, Physics)의 수가 하드웨어 스레드를 넘을 때만 냅니다(서비스·GC·로그·네트워크·I/O·입력 스레드는 대부분 잠들어 있음). ABI로 들어온 모르는 역할 번호는 External로 받습니다.
- **워커 우선순위:** 워커는 OS 우선순위를 한 단계 낮춰 돕니다(Linux nice +5, Windows `BELOW_NORMAL`). 모든 코어가 로딩으로 바쁠 때 프레임을 만드는 스레드(Supervisor의 렌더 루프, 앱의 시뮬레이션 스레드)가 몇 ms씩 밀리던 것을 막습니다.

### 6.8 메모리와 GC
- **할당기 인터페이스(`abi/Memory.h`):** `PhxAllocatorApi {allocate(size, align), free, stats}`. 할당기는 `HAllocator` 객체로 등록되고, 서브시스템 예산과 메모리 압력 통지 지점이 있습니다.
- **v1 구현:** 기본 할당기 래퍼, 추적 래퍼, 아레나(시험용), 풀(PHX 풀 위, 아래 "객체 할당자"), 페이지 할당기를 둡니다. VMA와 범용 힙은 외부 할당기로 통계만 등록합니다.
- **할당자 층:** 범용 힙, 메모리 디버거, 프레임·객체·ECS·GPU 할당자(아래 각 절). 계획과 남은 일, 처음 측정은 `docs/plans/[종료] 메모리 할당자.md`에 있습니다. 보안 쪽 다음 단계는 `docs/plans/[보류] 보안 서브시스템.md`입니다.
- **GC 범위:** 등록한 관리 힙에만 적용합니다. 엔진 객체, C++ 할당, 파일·소켓·스레드·GPU 자원은 대상이 아닙니다.
- **수집 방식:** 비이동, 증분 삼색 표시-쓸기입니다. 다음을 갖춥니다.
  - 루트 등록, 강한/약한 참조, 고정(pin)
  - 세이프포인트(커널이 프레임 경계에서 줌)
  - 쓰기 장벽(표시 중 새 참조를 회색으로)
  - 지연 파괴: 논리적 파괴(finalizer)와 물리적 회수를 분리
- **실행:** `mem` 스레드(`phx-mem`, 역할 Memory, 옛 GC 스레드)가 예산 안에서 수집하고, 병렬 표시는 잡으로 나눌 수 있습니다. 이 스레드는 범용 힙의 정리도 맡습니다(아래).
- **결정성:** 시뮬레이션 상태는 관리 힙에 두지 않습니다. 수집 시점은 권위 상태와 `stateHash`에 영향을 줄 수 없습니다.

### 범용 힙
프로세스의 `malloc`을 PHX가 직접 구현한 할당자로 바꿉니다(`engine/phx/memory/Heap.*`). 설계는 jemalloc을 따랐고 코드는 새로 썼습니다.
- **OS 메모리:** OSAL의 가상 메모리(`phx/osal/VirtualMemory`: Linux `mmap`·`mprotect`·`madvise`·`munmap`, Windows `VirtualAlloc`·`VirtualFree`)에서 받습니다. 힙은 프로세스의 첫 `malloc`(OSAL 모듈을 읽기 전)부터 동작해야 하므로, 같은 함수가 작은 정적 라이브러리(`phx_osal_vm`)로 OSAL 백엔드와 힙 양쪽에 들어갑니다. OSAL ABI 1.1에 `memoryReserveAligned`(정렬된 예약), `memoryPurge`(물리 메모리만 반환, 페이지는 유지)를, 1.2에 `randomBytes`(보안 난수: Linux `getrandom`, Windows `BCryptGenRandom`, `phx/osal/SecureRandom`)를 더했습니다.
- **구조:**
  - 크기 등급: 16 B ~ 16 KiB, 2배마다 네 단계(36개). 그 위는 페이지 단위 큰 할당(8 MiB까지), 그보다 크면 따로 매핑한 거대 할당.
  - 세그먼트: 32 MiB, 32 MiB 경계에 정렬해 예약·확정(물리 메모리는 처음 쓸 때). 앞쪽 페이지에 4 KiB 페이지마다 설명자와 16바이트마다 한 비트인 생존 비트맵을 둡니다. 포인터의 세그먼트는 내림으로 바로 찾고, 주소 공간 32 MiB마다 한 바이트인 2단 등록표가 힙의 것인지 아닌지를 알려 줍니다.
  - 아레나: 세그먼트, 빈 페이지 묶음(크기별 목록, 놓을 때 상태가 같은 이웃과 합침: dirty는 dirty와, 깨끗한 것은 깨끗한 것과. jemalloc처럼 갈라 둬야 새 페이지가 dirty로 세어지거나 purge되지 않음), 등급별 빈(슬랩 목록). 아레나는 CPU 수만큼이고, 0~3번은 바쁜 역할의 스레드(게임, 렌더, 시뮬레이션, 오디오)가 하나씩 갖습니다(`phxHeapBindArena`, `ThreadManager::registerCurrent`가 부름; 아레나가 8개 이하면 모두 나눠 씀). 나머지 스레드는 남은 아레나에 차례로 나뉩니다. 잠금 순서는 빈 → 아레나.
  - 스레드 캐시: 등급마다 포인터 스택. 작은 할당·해제는 잠금 없이 끝나고, 비면 용량의 절반을 빈에서 한 번에 채우고, 차면 오래된 절반을 그 객체가 나온 아레나의 빈에 돌려줍니다. 다른 스레드가 놓은 객체도 놓은 스레드의 캐시를 거쳐 원래 아레나로 돌아갑니다. 스레드가 끝나면 다 돌려줍니다.
  - 지연 반환(decay): 놓인 페이지는 1초 동안 메모리를 쥐고 있다가(곧 다시 쓰이면 시스템 호출 없음) 오래된 것부터 purge합니다. purge하는 동안 그 묶음은 목록에서 빠져 있어 잠금 없이 시스템 호출을 합니다.
- **하드닝(`PHX_HEAP_HARDEN=0|1|2`, 기본 1):** 실행마다 OSAL 보안 난수로 비밀값, 슬랙 바이트, 독 바이트를 만듭니다(약한 대체 없음: 실패하면 시작하지 않음). 감지하면 무엇이 어느 주소에서 깨졌는지 stderr에 쓰고 `abort`합니다.
  - 카나리(1)(슬랙은 8바이트씩 비교): 작은 객체와 큰 할당의 마지막 8바이트. 낮은 40비트는 비밀값과 주소에서(넘쳐 쓴 첫 바이트가 여기에 떨어짐), 다음 16비트는 슬랙, 높은 8비트는 태그(메모리 디버거). 요청 크기 끝과 카나리 사이(슬랙)는 비밀 바이트로 채워, 요청 크기를 한 바이트만 넘어도 해제할 때 잡습니다. 거대 할당도 마지막 페이지의 남는 부분을 같은 방법으로 검사합니다. 해제 표시로 두 번 해제를 잡습니다. 카나리 8바이트만큼 등급이 한 칸 커질 수 있습니다.
  - 생존 비트(1, 대역 밖): 해제할 때 객체 안의 값을 믿기 전에 세그먼트 메타데이터의 비트로 할당된 시작 주소인지 봅니다. 카나리까지 덮어쓴 이중 해제와 할당된 적 없는 포인터의 해제를 잡습니다.
  - safe-linking(1): 빈 객체에 저장하는 다음 포인터를 비밀값과 자기 주소로 섞습니다. 꺼낼 때 같은 슬랩의 객체 경계인지 확인해, 해제된 객체를 덮어써 임의 주소를 받아 내는 공격을 막습니다.
  - 무작위 순서(1): 빈에서 스레드 캐시로 받은 객체를 섞어, 다음 주소가 방금 받은 객체의 이웃이라고 예측할 수 없게 합니다.
  - 가드 페이지(1): 세그먼트의 메타데이터와 데이터 사이, 세그먼트 끝, 거대 할당 바로 뒤에 접근 불가 페이지를 둡니다. 메타데이터(페이지 설명자, 빈, 생존 비트)는 사용자 데이터 옆에 두지 않습니다.
  - 격리와 독(2): 놓인 작은 객체를 독 바이트로 채워 스레드별 FIFO(256개 / 1 MiB)에 두었다가 다시 씁니다. 나올 때 독을 검사해(256 B까지 전부, 그보다 크면 앞뒤 128 B) 해제 후 쓰기를 잡습니다.
  - 정책 고정: CMake `PHX_HEAP_POLICY_LOCKED`(Release·MinSizeRel 기본 켬)이면 하드닝을 기본보다 낮추는 `PHX_HEAP_HARDEN`과 `PHX_HEAP=system`을 무시합니다. 개발 빌드와, 일부러 끈 벤치마크 빌드(`-DPHX_HEAP_POLICY_LOCKED=OFF`)는 둘 다 씁니다.
- **`malloc` 바꾸기(Linux, glibc):** `phxheap` 공유 라이브러리가 `malloc`·`free`·`calloc`·`realloc`·`memalign`·`posix_memalign`·`aligned_alloc`·`malloc_usable_size` 등을 정의하고, 모든 실행 파일이 C 라이브러리보다 먼저 링크합니다(`phx_link_heap`). 그래서 드라이버·OpenAL·GLFW를 포함한 프로세스 전체와 C++ `operator new`가 이 힙을 씁니다. 힙이 만들지 않은 포인터(힙이 자리 잡기 전의 것, `__libc_malloc`으로 직접 받은 것)는 등록표로 알아보고 C 라이브러리에 돌려줍니다. 하드닝 중 `malloc_usable_size`는 요청 크기를 돌려줍니다(그 너머는 검사되는 슬랙).
- **선택:** CMake `PHX_HEAP=phx|system`(Linux 기본 phx, 새니타이저 빌드와 다른 OS는 system). 실행 중 `PHX_HEAP=system` 환경 변수로 다시 빌드하지 않고 glibc와 비교합니다.
- **Windows:** CRT `malloc`은 모듈마다 따로라 바꾸지 않습니다. `-DPHX_HEAP=phx`로 빌드하면 모든 실행 파일과 DLL이 `phx_heap_new`(`HeapNew.cpp`)를 링크해 그 모듈의 `operator new`·`delete`가 힙으로 갑니다. 다른 모듈의 CRT가 만든 블록을 지우면 `phxHeapOwns`로 알아보고 CRT의 `free`에 돌려줍니다. 이 기기에서 Windows 빌드는 확인하지 못했고, 그래서 Windows 기본은 system입니다.
- **`mem` 스레드:** 옛 GC 스레드의 이름(`phx-gc` → `phx-mem`)과 역할(GC → Memory, ABI 값 5 그대로)을 바꿨습니다. 50 ms마다 힙에 1 ms를 주고(`phxHeapMaintain`: 오래된 빈 페이지 purge, 그동안 놓인 거대 할당 해제, 1초 넘게 빈 풀 슬랩 반환), 그다음 관리 힙을 수집합니다. 켜져 있는 동안 힙은 지연 모드(`phxHeapSetDeferred`)라 프레임 스레드는 `munmap`·`madvise`를 부르지 않습니다. `mem` 스레드가 없는 프로그램(도구)에서는 해제 256번마다 그 스레드가 조금씩 purge합니다.
- **관측:** 힙은 커널 할당자 레지스트리에 외부 할당자 `heap`으로 등록되어 `phxctl memory`에 사용 바이트와 살아 있는 할당 수가 나옵니다(경부선 실행 중 600 MB, 88만 개). 그 아래 줄에 하드닝 단계, 추적 단계, 정책 고정, 매핑·사용·dirty·purge 바이트가 나옵니다. 진단 섹션 `heap`. `phxHeapStats`는 스레드 캐시 적중·실패, 잠금 경합(잡으려다 기다린 횟수), 카나리 때문에 한 등급 오른 작은 할당 수도 셉니다.
- **벤치마크(`phx_heap_bench [스레드] [스레드당 연산]`):** 크기 분포(대부분 16~256 B, 일부 64 KiB, 드물게 1 MiB), 스레드마다 살아 있는 블록 4096개 창, 해제의 30%는 다른 스레드가, 블록 전체를 씀. `malloc`·`free` 지연(16번째마다 TSC로 표본, P50/P95/P99/P99.9), 처리량, 블록이 살아 있는 동안의 RSS·최고 RSS·매핑 수, 힙 통계를 JSON 한 줄로 냅니다. `PHX_HEAP=system`·`PHX_HEAP_HARDEN`으로 설정을 바꿔 여러 번 돌립니다.
- **할당자 측정 [측정]:** Release(`cmake-build-release`, 정책 고정 끔), `phx_heap_bench 8 500000`, 설정마다 20회의 중앙값(처리량은 ± 표준편차). 지연은 ns.

  | 설정 | Mops/s | malloc P50 | P99 | P99.9 | free P50 | P99 | P99.9 | RSS MB | 등급 상승 |
  |---|---|---|---|---|---|---|---|---|---|
  | glibc | 5.6 (±0.0) | 39 | 2606 | 8211 | 333 | 2201 | 9558 | 220 | — |
  | PHX 하드닝 0 | 6.2 (±0.2) | 26 | 798 | 4382 | 360 | 1427 | 3465 | 265 | — |
  | PHX 하드닝 1 | 5.5 (±0.1) | 68 | 1492 | 4948 | 420 | 3152 | 6849 | 265 | 26.5% |
  | PHX 하드닝 2 | 4.6 (±0.1) | 81 | 1372 | 4639 | 695 | 3474 | 7422 | 268 | 26.5% |

  - PHX 힙은 `malloc` 꼬리 지연이 glibc보다 낮습니다(P99 절반 ~ 1/3). 스레드 캐시 적중률 99.6%, 외부 단편화(사용 페이지 중 객체에 안 쓰인 몫) 약 6%, 매핑 수 62~93개(glibc 67), 내용 오류 0.
  - 하드닝 1은 처리량을 약 11%(하드닝 0 대비), `free` P99를 2배 넘게 씁니다(카나리·슬랙 검사, 다른 스레드와 같은 캐시 줄의 생존 비트). 2는 격리·독 채우기로 처리량 −26%입니다.
  - RSS는 glibc보다 약 20% 많습니다. 카나리 8바이트가 작은 할당의 4분의 1을 한 등급 올리는 것과, 놓인 페이지를 decay(1초) 동안 쥐고 있는 것(벤치마크에는 `mem` 스레드가 없음)이 원인입니다.
  - 잠금 경합은 50만 연산 × 8스레드에 1600~2600번입니다.
- **게임 Release 측정 [측정]:** 경부선 세계, 1600×900 네이티브, PHX 하드닝 1과 glibc를 번갈아 20회씩(중앙값, ± 표준편차). 첫 프레임 3129 ms(±206) 대 3141 ms(±40), 평균 219.2 대 219.1 fps(±0.4), 1% low 204.6 대 202.8 fps(±1.8). GPU가 한계라 할당자 차이는 실행 간 차이 안입니다. PHX 쪽 첫 프레임은 분산이 더 큽니다.
- **게임 측정 [측정]:** Debug 네이티브, 경부선 운행표 333편성, 같은 바이너리에서 환경 변수만 바꿔 두 번씩(아래 "메모리 할당자 적용"의 앱 쪽 개선이 들어간 뒤). 첫 프레임까지 하드닝 1: 13.13·13.02 s, 하드닝 2: 13.23·13.28 s, glibc: 13.00·13.13 s. 평균 fps는 셋 다 216.7 ~ 218.9로 실행 간 차이 안입니다. 하드닝을 처음 넣기 전에는 PHX 힙이 glibc보다 첫 프레임이 약 0.35 s 빨랐는데, 지금은 둘이 같습니다(슬랙 채우기·생존 비트 비용과 glibc 쪽도 받은 앱 개선). 결정성 해시는 같습니다. 게임 실행에서 감지된 손상은 없습니다.
- **시험:** `ctest`의 `heap`(`engine/tests/HeapTests.cpp`), 하드닝 0·1·2 모두 통과: 모든 크기와 16 B ~ 2 MiB 정렬, 0으로 채운 할당, 등급·큰·거대 사이 `realloc`, 거대 할당, 구멍 낸 뒤 합치기, 8스레드가 서로의 객체를 놓는 내용 검사, decay 0에서 purge, `malloc`·`new`가 힙으로 오는지와 C 라이브러리 포인터 반환, 태그·전체 추적. 퍼징: 4스레드가 무작위로 `malloc`·`calloc`·`realloc`·정렬 할당·해제·스레드 사이 넘기기를 하며 블록마다 고유한 무늬를 채우고 바꾸거나 놓기 전에 검사합니다(`PHX_HEAP_FUZZ_SECONDS`, 기본 1.5초, 약 15만~25만 연산). 공격 12가지를 자식 프로세스에서 실행해 모두 죽는지 확인합니다: 작은·큰 할당 1바이트 넘침, 등급 안 슬랙 넘침, 거대 할당 요청 크기 넘침, 작은·큰·거대 두 번 해제, 카나리를 덮어쓴 뒤 두 번 해제, 객체 중간 해제, 해제 후 free 목록 위조, 거대 할당 끝 넘어 읽기, (단계 2) 해제 후 쓰기.

### 메모리 디버거
할당을 누가, 어디서, 얼마나 하는지 봅니다(`phx/memory/Heap.h` 추적 API, `phx/memory/Tag.hpp`). `LD_PRELOAD` 계측기를 대신합니다.
- **태그:** 스레드마다 지금 태그가 있습니다. 스레드는 역할 이름으로 시작하고(`thread.render`, `ThreadManager::registerCurrent`), `PHX_MEM_TAG("voice.tts")` 같은 범위가 좁힙니다. 태그는 할당의 카나리 높은 바이트(거대 할당은 헤더)에 들어가, 어느 스레드가 놓든 만든 태그로 셉니다. 255개까지.
- **단계(`PHX_MEM_TRACK=off|counters|full`, 기본 counters):**
  - counters: 태그별 할당 수·바이트, 해제 수·바이트, 살아 있는 수·바이트. 스레드 캐시 안에서 세고(공유 캐시 줄 없음) 물을 때 더합니다. 살아 있는 값은 하드닝이 켜져 있거나 full일 때 정확합니다(해제한 할당의 태그를 알아야 함).
  - full: 살아 있는 할당마다 주소·크기·태그·호출 스택(프레임 포인터, 스레드 스택 범위 안에서만 따라감)을 표에 둡니다. 스레드마다 64번째 할당은 DWARF 되감기(`_Unwind_Backtrace`, 프레임 포인터 없이 빌드된 libstdc++·드라이버도 지남)로 스택을 떠서 핫스팟 표에 누적합니다. full이면 모듈을 내리지 않아 종료 보고에 함수 이름이 나옵니다.
- **보기:** `phxctl memory tags`(태그 표), `phxctl memory leaks`(살아 있는 할당을 호출 위치별로, 큰 것부터), `phxctl memory hot`(가장 자주 할당하는 위치), `phxctl memory hot reset`(예: 로딩이 끝난 뒤부터 다시 셈), 프로파일러 카운터 `mem.tag.<태그>`(살아 있는 바이트). full로 정상 종료하면 남아 있는 할당을 위치별로 로그에 씁니다(정적 객체·내리지 않는 라이브러리 것도 나오므로 "종료 때 살아 있음"이지 모두 누수는 아님).
- **처음 찾은 것:** 로딩 중 게임 스레드 할당의 가장 큰 몫은 onnxruntime(음성 합성 모델, 약 250만 회)이었고, 실행 중에는 `placeLoad`·`pathSections`·렌더 그래프 로그·`RayScene::record`였습니다(아래 적용).

### 프레임 할당자
`phx/memory/LinearAllocator.hpp`.
- **`LinearAllocator`:** 힙에서 받은 덩어리(태그는 할당자 이름)에서 포인터만 밉니다. `reset()`은 한 번에 되돌리고, 덩어리가 둘 이상 필요했으면 다음부터 전부 담는 한 덩어리로 시작합니다(프레임 크기를 배움). `std::pmr::memory_resource`라 `std::pmr::vector`가 그대로 씁니다. `mark()`·`rewind()`, `create<T>`·`array<T>`(소멸자 없는 값만). Debug는 되돌린 메모리를 0xCD로 채우고 세대를 셉니다.
- **`BufferedAllocator<N>`(`DoubleBufferedAllocator` = 2):** 선형 할당자 N개를 번갈아 씁니다. `next()`가 가장 오래된 것을 되돌립니다. 한 프레임이 늦게 읽는 데이터용입니다.
- **`scratch()`·`ScratchScope`:** 스레드별 선형 할당자. 범위가 표시하고 끝날 때 되돌립니다. 가장 오래된 덩어리는 남겨, 범위마다 덩어리를 받고 놓지 않습니다.
- **규칙:** 한 스레드만 씁니다. 되돌린 뒤까지 포인터를 들고 있지 않습니다.

### 객체 할당자
`phx/memory/Pool.h`(C, 프로세스 전체에서 하나), `Pool.hpp`(C++).
- **풀:** 블록 크기 하나(16 B ~ 8 KiB)의 64 KiB 슬랩을 힙에서 받아 풀마다 따로 둡니다. 한 종류의 객체끼리 모이고, 해제된 블록에는 같은 종류만 다시 들어갑니다(형식 분리).
- **스레드 캐시:** 풀마다 스레드별 32칸. 비거나 차면 절반을 슬랩과 주고받습니다. 다른 스레드가 놓은 블록은 그 스레드의 캐시를 거쳐 슬랩으로 돌아가므로 원격 해제 목록이 필요 없습니다. 스레드가 끝나면 캐시를 비웁니다.
- **하드닝:** 슬랩 헤더(대역 밖)의 블록별 생존 비트로 이중 해제, 블록 중간 해제, 다른 풀의 블록 해제를 잡습니다. free 목록은 힙 비밀값으로 safe-link합니다.
- **반환:** 1초 넘게 빈 슬랩은 `mem` 스레드(`phxHeapMaintain` → `phxPoolMaintain`)가 힙에 돌려줍니다(하나는 남김).
- **C++:** `Pool<T>`(종류마다 풀, `create`·`destroy`), `PoolAllocator<T>`(노드 컨테이너: 한 개짜리는 크기별 공유 풀 `pool.<크기>`, 배열은 힙).
- **쓰는 곳:** 커널 ABI의 `PHX_ALLOCATOR_POOL`(전역 뮤텍스 풀을 바꿈, 8 KiB 넘는 블록은 힙), IPC 요청(`allocate_shared`), 렌더의 배치별 애니메이션 맵. `phxctl memory pools`.

### ECS 할당자
`phx/memory/Archetype.hpp`: 구성 요소가 같은 개체(아키타입)를 16 KiB 청크에 구성 요소별 배열(SoA)로 둡니다.
- `Archetype<C...>`: `create`·`destroy`·`get<T>`·`alive`. 핸들은 32비트(슬롯 20비트 + 세대 12비트)라 지운 개체의 핸들은 슬롯이 다시 쓰여도 살아나지 않습니다(같은 슬롯을 4096번 다시 쓸 때까지).
- 지우면 청크의 마지막 개체가 빈자리로 옮겨 와 배열이 촘촘합니다. 끝의 빈 청크는 돌려주고, `compact()`가 앞 청크의 구멍을 채웁니다.
- `forEach`는 슬롯 순서(생성·삭제 순서로만 정해짐: 결정적), `forChunk`·`forEachChunk`는 청크별 배열(잡으로 나눠 병렬 처리).
- 운행 열차 상태는 옮기지 않았습니다: 시뮬레이션 스텝을 나눠 재 보니 비용은 열차별 루프가 아니라 알고리즘(출발 검사의 O(열차²), 선로 수만큼의 폐색 갱신)에 있었고 그쪽을 고쳤습니다(아래 "메모리 할당자 적용", 계획 문서).

### GPU 할당자
VMA를 그대로 쓰고, 엔진이 만드는 모든 버퍼·이미지를 용도별 장부에 올립니다(`phx/gpu/MemoryLedger`).
- **용도:** geometry(정점·인덱스·가속 구조), textures, targets(첨부·저장 이미지), staging, readback, frame(유니폼·간접), buffers(나머지). 버퍼는 사용 플래그와 메모리 위치로, 이미지는 사용 플래그로 정하고 VMA 사용자 데이터에 적어 해제할 때 뺍니다.
- **사용자 풀:** staging(업로드용 호스트 순차 쓰기 버퍼)은 VMA 사용자 풀(64 MiB 블록)에 둬, 잠깐 쓰는 업로드 버퍼가 기기 메모리 블록을 조각내지 않게 합니다. 그 메모리 형식이 맞지 않는 버퍼는 기본 풀로 갑니다(`VulkanContext`가 할당기를 만들 때 `attach`, 없앨 때 `detach`).
- **예산:** 설정 `[memory] gpu.<용도> = MB`(0: 없음) 또는 `setBudget(용도, 바이트)`: 넘으면 경고를 한 번 씁니다.
- **관측:** 커널 레지스트리의 `gpu.use.<용도>`(`phxctl memory`). 경부선 실행 중 geometry 3.06 GB(4178개), textures 593 MB, targets 215 MB, staging 134 MB, buffers 137 MB, frame 27 MB. 진단 섹션 `gpu`와 `phxctl memory gpu`: 힙별 사용량과 드라이버 예산(`vmaGetHeapBudgets`), 용도별 장부, staging 풀의 블록·할당. `phx::gpu::vmaStatistics`가 VMA의 상세 통계(JSON)를 돌려줍니다.

### 메모리 할당자 적용
측정은 메모리 디버거의 태그 카운터(실행 중 10초, 프레임당 평균), Debug 네이티브, 경부선 333편성.

| 스레드 | 처음 | 지금 |
|---|---|---|
| 시뮬레이션 | 37.3회 | 1.9회 |
| 렌더 | 82.3회 | 24.1회(나머지는 NVIDIA 드라이버 안; 명령 풀 통째 리셋으로 36.3 → 24.1) |
| 게임(supervisor) | 29.0회 | 24.0회(드라이버의 펜스 대기·이미지 획득, HUD) |
| scratch | — | 0회(덩어리 재사용) |

- 로딩 중 게임 스레드 할당: 956만 → 327만 회(음성 합성 모델 이전, JSON 파서, 건물 외곽선 `reserve`).
- 시뮬레이션 스텝(경부선 세계 333편성, Debug, 프로파일러 평균): `Simulation::update` 1000 → 434 µs. 출발 대기 검사(`traffic.spawn`) 456 → 125 µs, 폐색 갱신(`sim.sections`) 233 → 90 µs. 결정성 해시는 같습니다.

- 음성 합성 모델 로딩을 백그라운드로(태그 `voice.tts`), JSON 파서의 재사용 스택(컨테이너마다 정확한 크기로 한 번), 출발 검사 캐시(O(열차²) 제거), `pathSectionsInto`, 렌더 그래프 로그를 출력하는 프레임에만, `RenderGraph::pass`의 `FunctionRef`, `RayScene::record`의 스크래치 범위. 자세한 내용은 계획 문서에 있습니다.

### 6.9 관측
- **카운터 등록부:** 이름, 종류(카운터·게이지·히스토그램), 소유 모듈을 둡니다. 다음을 노출합니다.
  - 모듈·서비스, 스레드와 역할
  - 잡 큐·실행 통계, 객체 수·수명·오래된 핸들 접근
  - IPC 큐 사용량, 할당기별 메모리, GC 상태
  - 부팅·종료 이벤트
- **소비자:** `phxctl`(로컬 유닉스 소켓 / 명명된 파이프)과 게임 내 모니터가 같은 스냅샷 API를 씁니다.
- **릴리스 빌드 비용:** 카운터는 원자 증가 하나이고, 히스토그램은 디버그 빌드나 켰을 때만 기록합니다.
- **프로파일러:** 타임라인·함수 통계·캡처는 통합 프로파일러가 맡고, 같은 진단 연결(`phxctl profile …`)로 다룹니다([프로파일러](#프로파일러)).

## 7. 서브시스템 이행 전략
- **Graphics (`phx_engine` + `src/render`):** 서비스 `phx.graphics`로 등록합니다. 창은 OSAL Window로 옮깁니다. GLFW는 Linux·Windows 백엔드의 구현 세부로 남고, Vulkan 표면은 백엔드가 주는 네이티브 정보나 GLFW로 만듭니다.
- **Audio (`phx_audio`):** 서비스 `phx.audio`. 오디오 스트림은 서비스 스레드에서 돕니다.
- **UI (`phx_ui`):** 서비스 `phx.ui`(GPU 없음).
- **Networking (`src/net`):** OSAL Socket으로 옮깁니다. QUIC 구현은 그대로 둡니다.
- **Physics:** 지금은 시뮬레이션(`src/sim`) 안에 있습니다. 서비스 경계(`phx.physics`)만 선언합니다.
- **애플리케이션:** `openTrainSim`의 `main`을 애플리케이션 모듈 `OpenTrainSim`(공유 라이브러리)의 `run`으로 옮깁니다. `openTrainSim` 실행 파일은 그 모듈을 기본값으로 부팅하는 `phxboot`입니다. 서버·도구 실행 파일은 호환을 위해 지금처럼 둡니다.

## 8. 이행 단계와 완료 기준

| 단계 | 내용 | 완료 기준 | 상태 |
|---|---|---|---|
| 0 | 판정 도구 정비, 기준선 | 화면 회귀가 비교 실패·기준 누락을 실패로 판정(의도적 실패로 확인), `--determinism`의 관제 현시 검사가 종료 코드로, CTest(`OTS_BUILD_TESTS`), `tools/Baseline.sh` | 완료 |
| 1 | 런타임 기반: 부트로더, 부팅 규약, 커널 진입, 동적 OSAL, 공통 ABI, 백엔드 | `phxboot`가 OSAL·커널을 적재해 시험 앱을 돌리고 0으로 끝남. 버전 불일치·짧은 테이블·없는 기호 거부. OSAL 기능 시험(스레드·동기화·파일·디렉터리·라이브러리·프로세스·소켓·가상 메모리·시계). C/C++ ABI 크기·오프셋 검사 | 완료 (Linux 검증, Windows·Darwin 미검증) |
| 2 | 커널 실행 | `ThreadPool` 계약 시험(배리어로 순서 통제). JobSystem 실행 클래스·티켓·승격·취소·예약. 같은 시험을 통과하는 어댑터. ThreadManager(`GC`, `Service`), 서비스 스레드로 STT·TTS·Geo 이전. 동기화 ABI. 실행 통계. 기준선 대비 프레임 시간이 판정 가능한 범위 안 | 완료 |
| 3 | Executive 기반 | `HandleTable`의 오래된 핸들 거부·세대 소진, ObjectManager 통계, ModuleManager 전이표·의존 순서·순환 거부, ServiceManager. `MaterialTable` CPU 측 핸들 | 완료 |
| 4 | 통신 | 포트·요청/응답(정확히 하나 완료, 닫힘 시 `CLOSED`)·이벤트·채널·공유 버퍼 시험, 포화 결과, 지연·처리량 측정 | 완료 |
| 5 | 서브시스템 이전 | 그래픽·오디오·UI 서비스 등록, OSAL Window·소켓 경유, 화면 회귀 통과 | 완료 (범위는 아래 "5단계 결과") |
| 6 | 애플리케이션 런타임 | `openTrainSim`이 부트로더로 앱 모듈을 돌림. 헤드리스 실행. 기존 도구 동작. 기준선 비교 | 완료 |
| 7 | 관측 | 카운터 등록부, `phxctl ps/modules/objects/threads/memory/ipc/gc`, 게임 내 모니터 | 완료 |
| 8 | 고급 메모리 | 할당기 등록·통계·예산, 관리 힙과 증분 GC(루트·약한 참조·고정·장벽·지연 파괴), GC 스레드, 결정성 무영향 시험 | 완료 (v1 범위는 아래) |

**5단계 결과 [사실]:**
- **창:** `phx::Window`가 OSAL Window로 창을 만듭니다. 백엔드 안의 GLFW가 프로그램의 GLFW와 같은 공유 라이브러리일 때만 그렇고(Linux 시스템 GLFW: 해당), 정적 GLFW 둘이 되는 경우(Windows의 내려받은 GLFW)는 백엔드가 `PHX_E_UNSUPPORTED`로 답하고 창을 직접 만듭니다.
- **런타임 밖의 프로그램:** 같은 백엔드를 정적으로 링크한 `phx_osal_static`을 `phx::host::osal()`이 씁니다. 서버·도구도 OSAL을 거칩니다.
- **옮긴 것:** 실행 파일 경로와 프로세스 실행(`util/Platform`), 관제 웹 서버(`net/HTTPServer`, TCP)가 OSAL을 거칩니다.
- **안 옮긴 것:** QUIC(`net/QUIC`)는 IPv6 이중 스택과 poll이 필요한데 OSAL v1 소켓에 없어 그대로 둡니다(OSAL 1.1 후보). 오디오(OpenAL)·Vulkan은 OSAL 밖이 설계입니다.
- **서비스 계약:** `phx/abi/Services.h`(graphics, audio, ui, physics, network). 등록은 애플리케이션 모듈이 합니다(6단계).
- 화면 회귀 6장 통과.

**6단계 결과 [사실·측정]:**
- **실행 구조:** `openTrainSim`은 이제 `phx_boot_executable`로 만든 부트로더입니다. OSAL·커널을 적재하고, 커널이 `libOpenTrainSim.so` 모듈의 `run`을 메인 스레드에서 부릅니다. 전용 서버 `ots_server`도 헤드리스 모듈(`libOtsServer.so`, `--phx-headless` 기본)입니다. `OTS_RUNTIME=OFF`면 예전 단일 실행 파일입니다. 다른 도구는 정적 OSAL을 쓰는 실행 파일로 남습니다(호환).
- **모듈 안 정적 코드의 사본 문제:** 앱 모듈은 커널의 정적 코드(스케줄러·스레드 등록부)를 따로 가집니다. 그래서 런타임 아래에서는 `ThreadPool`이 커널 스케줄러를 ABI로 쓰고(워커 한 벌), 스레드 등록은 커널 등록부로 전달합니다(`ThreadManager::forwardTo`). `ThreadPool` 계약 시험을 커널 스케줄러 위에서도 돌립니다(`thread_pool_kernel_1/2`, `--phx-workers`).
- **종료:** 애플리케이션 모듈은 `persistent`로 적재해 종료 뒤에도 매핑을 풀지 않습니다. 부트로더는 커널이 질서 있게 내려간 뒤 정적 소멸자 없이 끝냅니다(예전 `finishProcess`와 같은 이유: GPU 드라이버 스레드).
- **서비스:** `phx.graphics`·`phx.audio`·`phx.ui`·`phx.physics`·`phx.network`를 앱이 등록합니다. 게임이 프레임마다 스냅샷을 내고 다른 모듈의 명령은 다음 프레임에 처리하므로, 다른 스레드가 살아 있는 객체를 만지지 않습니다.
- **같은 세션 A/B(6회씩 번갈아):** 단일 실행 파일 2.582 ± 0.022 ms, 런타임 2.588 ± 0.026 ms(+0.2%, 차이 없음). 첫 프레임 약 1.6 s로 같습니다. 모든 검사 통과, `--net-session` 통과.

**7단계 결과 [사실]:**
- **진단 등록부:** 커널에 카운터·게이지(원자 연산 한 번), JSON 섹션 제공자, 이벤트 링(256개)이 있습니다. 런타임 전체를 JSON 하나로 냅니다. 내용은 런타임 정보, 모듈, 서비스, 스레드와 역할, 스케줄러 단계별 통계, 객체 종류, IPC 포트, 자원, 카운터, 섹션, 이벤트입니다.
- **접속:** 커널이 127.0.0.1의 빈 포트(또는 `PHX_DIAG_PORT`, `off`면 끔)에서 기다립니다. 포트는 `<임시 디렉터리>/phx-<pid>.port`에 적습니다.
- **`phxctl`:** `ps`, `top`, `modules`, `services`, `threads`, `sched`, `objects`, `ipc`, `resources`, `counters`, `sections`, `events`, `memory`, `gc`, `json`, `inspect <핸들>`, `shutdown`, `event <글>`을 지원합니다. 게임은 `phxctl shutdown`에 응해 끝납니다(종료 코드 0 확인).
- **게임이 내는 섹션:** `graphics`(프레임 통계), `physics`(tick, 상태 해시, 열차), `opentrainsim`(모듈 자신의 객체 표, 예: Material)과 카운터 `opentrainsim.frames`·`simulationTick`.
- **게임 내 모니터:** 통계 키(`MiscFps`) 순환에 "런타임 모니터"를 더했습니다. 오른쪽 아래에 같은 스냅샷을 0.5초마다 보입니다. `OTS_MONITOR=1`이면 처음부터 켭니다.
- **종단 시험:** `tests/Diagnostics.sh`(CTest `diagnostics`)가 런타임을 띄우고 `phxctl`로 읽은 뒤 원격으로 내립니다.

**8단계 결과 [사실·측정]:**
- **할당기 등록부** (`kernel/Memory`, `abi/Memory.h`): 할당기는 `HAllocator` 객체입니다. 종류는 general(정렬 머리말), arena, pool, page(OSAL 가상 메모리 예약·커밋), external(프로브로 보고)입니다. 각 할당기는 통계(사용량, 최고치, 개수, 누적)와 예산을 가집니다. 예산을 넘으면 진단 이벤트와 IPC 토픽 `phx.memory.pressure`로 알립니다. 게임은 GPU 메모리(VMA 사용량, 텍스처, 기하와 용도별 합계)를 external로 등록하고 모듈 정지 시 등록을 해제합니다. 커널은 진단 요청 처리를 멈추고 자체 힙 프로브와 빈 기본 할당기를 해제한 뒤 남은 객체를 검사합니다. 기존 할당 방식(기본 할당기, VMA, `FrameArena`)은 바꾸지 않았습니다.
- **관리 힙과 GC** (`kernel/Gc`, `abi/Memory.h`): 비이동 증분 삼색 표시-쓸기입니다. 다음을 갖춥니다.
  - 루트, 고정, 약한 참조
  - Dijkstra 삽입 쓰기 장벽: 장벽을 끄면 시험이 실패하는 것으로 시험이 장벽을 실제로 검사함을 확인
  - 순환 회수, 논리적 파괴(핸들 무효 + finalizer)와 물리적 회수(다음 주기)의 분리
  - 예산 단위 단계: 최장 단계 15–29 µs
  - `mem` 스레드(옛 GC 스레드): 요청이 있거나 8 MB 넘게 할당되면 주기를 돌림
  - 시뮬레이션 상태는 관리 힙에 두지 않습니다. 게임은 아직 관리 힙을 쓰지 않습니다(선택적 GC).
- **v1에서 하지 않은 것:** 병렬 표시(잡 분할), 할당기별 스레드 로컬 캐시, 커스텀 가상 메모리 관리자. 설계상 다음 단계입니다.
- **최종 같은 세션 A/B(8회씩 번갈아):** 단일 실행 파일 2.557 ± 0.045 ms, 런타임 2.598 ± 0.034 ms. 차이 +1.6%(t ≈ 2.1)로 2% 목표 안이지만 0이라고 할 수 없습니다. 6단계 A/B는 +0.2%였습니다. 진단·GC 스레드의 깨어남을 줄여도 그대로였습니다. 뒤의 조사에서는 재현되지 않았습니다([프로파일러](#프로파일러)).

**공통 기준:**
- `tools/Baseline.sh`의 모든 검사가 통과해야 합니다.
- 성능은 기준선과 같은 장면·설정(vsync 끔)으로 5회 이상 잽니다. 2% 차이를 분간할 수 없으면 "판정 불가"로 적습니다. 측정 없이 성능 향상을 주장하지 않습니다.

### 기준선 [측정]
- **환경:** 2026-12-06, Linux, RelWithDebInfo, `safety-test` 1,388 m, 1600×900, MSAA 4x, vsync 끔, 5회
- **프레임 시간:** 평균 2.546 ms(표준편차 0.025 ms, 1.0%). 2% 변화는 분간 가능합니다.
- **1% low:** 평균 164 fps
- **첫 프레임:** 프로세스 시작부터 첫 게임 프레임의 present 반환까지 1.55–1.64 s(캐시 웜)
- **2단계 뒤:** 평균 2.522 ms(표준편차 0.9%, 기준선 대비 −0.9%: 측정 잡음 안), 1% low 162 fps, 첫 프레임 1.55–1.60 s. 모든 검사 통과. 성능 향상은 주장하지 않습니다(같은 계약을 커널 스케줄러로 옮긴 것).
- **3단계 뒤:** 2.587 ms, 다시 재서 2.547 ms. 세션 사이 변동(약 ±1.5%)이 세션 안 표준편차(약 1%)보다 커서, 2% 판정에는 같은 세션에서 기준·변경을 번갈아 재야 합니다. 세계 모드 장시간 주행(3000프레임, 8배속)에서 재질 105개 생성·8개 해제·재사용, 오래된 핸들 접근 0.
- **4단계 IPC [측정]:** 포트 1.56 M 메시지/s(보내는 스레드 1, 받는 스레드 1), 요청 왕복 중앙값 5.4 µs·p99 7.8 µs, 채널(SPSC) 25.9 M 요소/s. 응답·취소 경합 300회에서 이중 완료 0, 공유 버퍼 20만 회 읽기에서 찢긴 스냅샷 0.
- **vsync 주의:** vsync를 켜면 Wayland 컴포지터가 가려진 창을 20 fps로 묶어 측정이 무의미합니다.

## 사용법

- **빌드:** `cmake -S . -B build -G Ninja && cmake --build build`. `OTS_RUNTIME=ON`(기본)이면 `build/openTrainSim`은 부트로더이고 게임은 `build/libOpenTrainSim.so`입니다. `OTS_RUNTIME=OFF`면 예전 단일 실행 파일입니다.
- **부트로더 옵션** (`--phx-`로 시작하는 것만 가로채고 나머지는 앱에 넘김):
  - `--phx-app <모듈>`
  - `--phx-osal <라이브러리>`, `--phx-kernel <라이브러리>`
  - `--phx-headless`
  - `--phx-workers <n>`
- **환경 변수:**
  - `PHX_DIAG_PORT=<포트|off>`: 진단 접속 포트
  - `OTS_MONITOR=1`: 게임 내 모니터를 처음부터 켬
  - `PHX_PROFILE=off|counters|trace`, `PHX_PROFILE_EVENTS=<링 크기>`, `PHX_PROFILE_ALLOC=1`(할당 이벤트), `PHX_PROFILE_CPU=1`(범위별 CPU 시간): 프로파일러([프로파일러](#프로파일러))
  - `OTS_PROFILER_PANEL=1`, `OTS_PROFILE_REPORT=<파일>`: 게임 내 패널을 처음부터 켬, 종료할 때 통계 기록
  - `PHX_GC_THREAD=off`, `OTS_POOL=local`, `OTS_SNAPSHOT=off`: 오버헤드 조사용 제거 스위치
- **실행 중 들여다보기:** `build/phxctl ps`, `phxctl top`, `phxctl threads`, `phxctl memory`, `phxctl shutdown` 등.
- **프로파일:** `phxctl profile capture --frames 300`, `phxctl profile export trace.json`(Perfetto로 엶), `phxctl profile top`, `phxctl profile spike 20`.
- **A/B 측정:** `tools/Ablation.py <회수> 이름=실행파일[,변수=값...] ...`
- **시험:**
  - `ctest --test-dir build`: ABI, 부팅(트레이스 켠 부팅 포함), 스케줄러, ThreadPool 계약(단독·커널 위), Executive, IPC, 메모리·GC, 프로파일러, 진단 종단 시험
  - `tools/Baseline.sh`: 모든 검사와 벤치마크

## 프로파일러

PHX 통합 프로파일러(`engine/phx/profile`, `abi/Profiler.h`)의 구조, 사용법, 측정값입니다. 이 작업 동안 다른 구조 확장은 하지 않았습니다.

### 구조 [사실]
- **기록:** 스레드마다 미리 할당한 링(기본 32,768개 × 40바이트, `PHX_PROFILE_EVENTS`로 변경)에 그 스레드만 씁니다. 잠금, 이벤트별 할당, 문자열 포맷을 하지 않습니다. 이름은 호출 위치마다 한 번 인턴된 정수 ID입니다. 시계는 `steady_clock`(Linux에서 CLOCK_MONOTONIC) 하나입니다.
- **모드:**
  - off: 범위 하나가 원자 읽기 한 번과 분기 하나입니다.
  - counters: 이름별 호출 수, 포함 시간, 자체 시간, 최대 시간을 스레드별로 셉니다.
  - trace: counters에 더해 모든 이벤트를 링에 씁니다.
  - CMake `PHX_PROFILE=OFF`면 매크로가 컴파일 단계에서 사라집니다. 실행 중 모드는 `PHX_PROFILE=off|counters|trace` 또는 `phxctl profile mode`로 정합니다.
- **이벤트:** 범위, 순간, 카운터, 프레임, 시뮬레이션 tick, 스케줄러 작업 제출·실행(상관 ID와 큐 대기), 잡 시스템 잡 실행·카운터 완료·`submitAfter` 의존, 대기, 잠금 경합, IPC 송신·수신(흐름 ID, 큐 깊이, 지연), 할당·해제(크기와 주소), GC 단계, GPU 구간(그래픽 큐, 업로드)이 있습니다.
- **벽시계 시간과 CPU 시간:**
  - 범위의 기본 시간은 벽시계 시간입니다. 대기는 `WAIT`, 잠금 획득 대기는 `LOCK` 이벤트로 따로 표시해 일과 구분합니다.
  - 실제 CPU 실행 시간은 두 가지로 잽니다. trace 모드에서는 수집기가 50 ms마다 스레드마다 CPU 시계(`pthread_getcpuclockid`)를 읽어 `cpu.<스레드>` 카운터(한 코어 대비 %)를 남깁니다. `PHX_PROFILE_CPU=1`이면 범위마다 스레드 CPU 시간도 재서 통계의 `cpuNs`와 트레이스의 `cpuUs`에 넣습니다.
  - 범위별 CPU 시간은 비쌉니다. Linux에서 스레드 CPU 시계 읽기가 vDSO가 아닌 시스템 호출이라 범위 하나가 약 1.15 µs가 됩니다. 그래서 기본은 꺼 두는 선택 기능입니다.
- **잠금 경합:** `profile::lock`, `ProfiledLock`, `lockInto`는 먼저 `try_lock`을 하고, 실패할 때만 획득까지 걸린 시간을 `LOCK` 이벤트와 `lock.<이름>` 통계로 남깁니다. 경합이 없으면 `try_lock` 한 번입니다. 스케줄러(`lock.scheduler`), IPC(`lock.ipc`), 잡 주입 큐(`lock.jobs.injection`)에 적용했습니다.
- **잡 의존성:** 잡 시스템의 잡 실행은 신호할 카운터와 함께 기록합니다. 카운터가 0이 되는 순간, `submitAfter`로 걸린 의존, 카운터를 기다린 `wait`도 기록합니다. 내보낸 트레이스에서 카운터 완료부터 그 카운터를 기다린 대기의 끝까지 화살표(`dependency`)로 이어집니다.
- **보는 쪽이 기록을 막지 않음:** 이벤트 조회(`events`)는 버퍼 목록만 잠금 아래 복사하고 링은 잠금 없이 읽습니다. 스레드는 이벤트를 끝날 때 쓰므로 링이 끝난 시각 순이라, 최신 쪽부터 거꾸로 읽다가 창보다 2초 넘게 이른 데서 멈춥니다. `intern`은 스레드마다 받은 id를 기억해 두 번째부터 잠금을 잡지 않습니다(프레임마다 GPU 패스 이름을 인턴하던 게임 스레드가 패널의 조회에 막혀 10 ms 넘게 서던 원인). 모듈 사본의 `names()`는 새 id만 받아 붙입니다.
- **프로세스당 하나:** 커널의 사본이 마스터입니다. 모듈의 사본은 `PhxKernelApi::profiler`(커널 ABI 1.1)에 붙어 이름을 인턴하고 링을 등록합니다. 수집·캡처·내보내기도 커널을 거칩니다. 런타임이 없으면 프로그램이 스스로 마스터입니다. 한 OS 스레드가 링 두 개(커널 사본과 모듈 사본)를 가질 수 있어서, 내보낼 때 OS 스레드 ID로 한 줄에 합칩니다.
- **수집:** 수집기 스레드(`phx-profiler`)가 캡처 중에 20 ms마다 링을 묶어서 복사합니다. 직렬화는 내보내기를 부른 쪽(진단 스레드, 패널의 백그라운드 스레드)에서 합니다. 쓰는 쪽이 앞지른 이벤트는 `dropped`로 셉니다. 모드가 off가 아니면 수집기는 새로 쓰인 이벤트 중 프레임(최근 1024개)과 카운터 샘플(최근 2만 개)을 따로 모아 둡니다. 보는 쪽은 링 전체를 훑지 않고 이것만 받습니다(`recentFrames`, `counterHistory`, ABI 1.1 `copyFrames`·`copyCounters`). trace 모드에서는 50 ms마다 샘플러가 할당기 사용량, 관리 힙, 스케줄러 큐, IPC 포트 깊이를 카운터로 남깁니다.
- **캡처:**
  - 수동(start/stop), 프레임 수(정확히 N프레임에서 자름), 시간, 스파이크(지정한 ms보다 긴 프레임 직전 구간)를 지원합니다.
  - 내보내기는 Chrome Trace Event 형식이고 Perfetto와 chrome://tracing에서 열립니다. `otherData`에 완료 여부와 버린 이벤트 수가 들어갑니다.
  - 프레임 수나 시간을 정한 캡처를 일찍 멈추면 `complete:false`로 표시합니다.
- **계측 위치:**
  - 스케줄러(제출·실행·상관 ID·큐 대기·프레임 예산 사용), JobSystem(워커 유휴 대기, 카운터 대기, 훔치기), 스레드 이름·역할(ThreadManager 등록)
  - IPC(송신·수신·지연·드롭·채널 가득 참·요청 왕복·수신 대기), 커널 ABI 진입점(`abi.ipc.*`, `abi.sched.submit`·`parallelFor`), 게임 서비스(`svc.*`)
  - 메모리(예산 초과 이벤트, `PHX_PROFILE_ALLOC=1`일 때만 할당·해제마다 크기와 주소를 담은 이벤트), GC(`gc.roots`·`gc.mark`·`gc.sweep` 범위, 단계별 정지, 주기 전체와 회수 수)
  - 게임 프레임 단계(`frame.*`)와 프레임 경계(`FrameProfiler`), GPU 패스(`GPUProfiler`)
  - 게임 코드: `Simulation::update`·`interpolate`·`updatePlugin`·`updateRemotes`·`separateTrains`·`grantStretches`·`routeSidings`·`lockStretchSignals`, `Renderer::prepare`·`submit`·`updateStats`, `TaskThread::wait`, `IOThread::task`, `Simulation::steps`, 패스 기록(`record.*`), `MeshCache::update`, `TextureCache::update`, `SoundManager::update`, `TrainSounds::update`
  - 한 번에 1 µs도 안 걸리며 프레임마다 수십 번 불리는 함수(`TrainSim::update`, `updateTraffic`, `updateSections`)에는 범위를 넣지 않습니다. 넣었더니 trace 모드에서 +1.6%(t 2.1)가 나왔고, 빼니 잡음 수준으로 돌아왔습니다.
- **GPU:** 기존 `GPUProfiler`를 확장했습니다.
  - 슬롯의 펜스가 지난 뒤 읽으므로 대기를 넣지 않습니다. `timestampValidBits`로 값을 자르고 `timestampPeriod`로 환산합니다.
  - `VK_KHR/EXT_calibrated_timestamps`가 있으면 CPU 시계로 보정하고, 없으면 읽은 시각으로 추정합니다(큐 지연만큼 어긋날 수 있음).
  - 업로드는 "GPU uploads" 줄에 따로 나옵니다. 프레임마다 스트리밍 업로드(`UploadQueue::record`)를 감싸는 구간은 HUD가 순서로 읽는 패스 목록 밖의 보조 구간(`beginSide`)입니다. 시작할 때 쓰는 즉시 업로드(`ImmediateSubmitter`)는 이미 기다리는 펜스 뒤에 타임스탬프를 읽습니다.
  - 이 엔진은 아직 전송 전용 큐에 제출하지 않습니다. 업로드는 모두 그래픽 큐에서 돌고, 그 시간을 위 줄에서 봅니다.
- **보기:**
  - `phxctl profile status|mode|start|stop|capture --frames N|--duration 10s|spike <ms> [창 ms]|top [N]|reset|export <파일>`: 기존 진단 연결을 씁니다.
  - 게임 내 "PHX 프로파일러 패널"(`src/render/ProfilerPanel`, 통계 키 순환의 마지막 단계, `OTS_PROFILER_PANEL=1`이면 처음부터)이 보여 주는 것:
    - 이동·크기 조절·닫기가 가능한 작업 관리자 창. Performance에서 프레임 시간 그래프, 등록된 할당기 합계와 관리 힙, 스레드 목록을 보고 Details를 눌러 상세 보기로 바꿉니다. 할당기 합계는 중복될 수 있으며 프로세스 총 메모리가 아닙니다.
    - 프레임 시간 기록과 프레임 선택
    - 스레드별 타임라인: 중첩 범위, 스케줄러 작업과 큐 대기, 잡 시스템 잡, 대기, 잠금 경합, IPC, GC, GPU 큐 줄, GPU 업로드 줄
    - 함수 통계(포함·자체 시간, `PHX_PROFILE_CPU=1`이면 CPU 시간 열), 메모리 줄
  - 패널 조작은 Alt+키입니다: 일시정지, 확대·이동, 스레드 역할 거르기, 정렬, 중첩 깊이(4/8/16), 이름 거르기(Alt+F 후 입력, Enter/Esc로 끝냄), 캡처, 내보내기(`<사용자 데이터>/profiles/`), 가장 최근에 내보낸 트레이스 다시 열기(Alt+O, 다시 누르면 실시간).
  - 패널을 열면 trace 모드로 바꾸고, 닫으면 원래 모드로 돌립니다.
  - 패널의 데이터는 패널 스레드(`profiler-panel`, Service)가 초당 4번 가져오고, 게임 스레드는 다 된 것만 받아 그립니다. 게임 스레드에서 가져올 때는 프레임 기록 때문에 링 전체를 두 번 복사·정렬하고, 메모리 줄 때문에 10초치 이벤트를 복사해 카운터를 이름 문자열로 골랐습니다. 그래서 패널을 열면 끊겼습니다(Debug 네이티브, 패널 열고: 84 fps, 최악 277 ms, 끊김 54번 → 190 fps, 1% low 115–122 fps(패널 닫고 약 110), 끊김 0번).
  - `OTS_PROFILE_REPORT=<파일>`: 종료할 때 이름별 통계를 파일로 씁니다. 빌드끼리 단계별로 비교하는 데 씁니다.
  - 헤드리스: 진단 종단 시험이 그래픽 없는 런타임에서 캡처하고 내보냅니다.

### 시험 [사실]
`ctest`의 `profiler`, `boot_traced`, `diagnostics`가 다음을 확인합니다.
- 시계 단조성, 중첩 범위의 포함·자체 시간과 깊이
- 8스레드 동시 기록에서 손실 0, 스레드 종료 표시
- 링 넘침 집계: 1,024개 링에 2만 개를 쓰면 1,024개를 남기고 18,976개를 버린 것으로 셈
- 잡 제출과 실행의 상관 ID와 큐 대기, IPC 흐름 ID와 지연
- 캡처: 수동, 정확한 N프레임, 시간, 미완료 표시
- 내보내기가 올바른 JSON인지, 이스케이프가 맞는지
- GC 단계 이벤트, off 모드와 컴파일 제거 시 기록 없음
- 스레드 CPU 시간: 자면서 보낸 시간은 CPU 시간에 들지 않음, 바쁜 스레드는 한 코어의 99%로 샘플됨
- 잠금 경합: 경합이 없으면 기록 없음, 5 ms 잡혀 있던 잠금은 `LOCK` 이벤트와 통계로 남음
- 잡 의존성: 의존 잡은 카운터 완료 뒤에 실행되고, 대기는 그 카운터 완료 뒤에 끝남
- 할당 이벤트의 크기와 주소
- 트레이스를 켠 채 부팅부터 종료까지, 헤드리스 캡처·내보내기

선택 기능(`PHX_PROFILE_CPU=1`, `PHX_PROFILE_ALLOC=1`)은 `profiler_cpu_alloc` 시험이 켜고 돌립니다. 전체 CTest 16개가 통과합니다.

### 비용 [측정]
- **범위 하나(마이크로벤치):** off 0.7–1.0 ns, counters 33–35 ns, trace 36–40 ns. 시계를 두 번 읽는 비용이 대부분입니다. `PHX_PROFILE_CPU=1`이면 약 1.15 µs입니다.
- **한계 개선 뒤 다시 잼(8회씩):**
  - off 2.547 ms, 컴파일 제거 2.545(−0.1%, t −0.1), counters 2.580(+1.3%, t 1.9), trace 2.554(+0.2%, t 0.3)
  - counters가 trace보다 느리게 나와 모드 순서와 맞지 않습니다. 잡음으로 봅니다. 다만 counters의 t 1.9는 경계에 가까워서, "비용 없음"이 아니라 "이 장면에서 2% 판정 불가"로 적습니다.
- **프레임 시간(같은 세션, 10회씩 번갈아, 600프레임 중 앞 200 제외):**

| 구성 | 평균 ms | 표준편차 | 차이 | t | 중앙값 | P95 | P99 | 최대 |
|---|---|---|---|---|---|---|---|---|
| 런타임, 프로파일 off | 2.585 | 0.036 | 기준 | | 2.323 | 4.437 | 5.950 | 13.557 |
| 런타임, 컴파일 제거 | 2.565 | 0.038 | −0.8% | −1.3 | 2.316 | 4.431 | 5.875 | 9.122 |
| 단일 실행 파일 | 2.592 | 0.034 | +0.3% | 0.4 | 2.325 | 4.444 | 6.025 | 19.030 |
| 런타임, counters | 2.589 | 0.035 | +0.1% | 0.2 | 2.325 | 4.486 | 5.963 | 13.168 |
| 런타임, trace | 2.556 | 0.069 | −1.1% | −1.2 | 2.312 | 4.374 | 5.846 | 10.198 |

- 세 모드 사이 차이는 모두 측정 잡음 안입니다(|t| < 1.5). 이 장면에서 프레임당 범위는 20개 남짓이라, 33 ns × 20 ≈ 0.7 µs(0.03%)로 예상과 맞습니다. 오버헤드가 0이라고 주장하지는 않습니다. 범위를 수천 개 넣는 계측에서는 범위 하나의 비용 × 개수만큼 늡니다.

### +1.6% 런타임 오버헤드 조사 [측정]
이전 보고: 단일 실행 파일 2.557 ms, 런타임 2.598 ms(+1.6%, t ≈ 2.1, 8회씩).

1. **계측 전 같은 세션 기준선과 제거 실험(8회씩 번갈아):** 프로파일러를 넣기 전에 쟀습니다. 제거 스위치는 `PHX_GC_THREAD=off`, `PHX_DIAG_PORT=off`, `OTS_POOL=local`(커널 스케줄러 대신 모듈 자체 스케줄러), `OTS_SNAPSHOT=off`(프레임 스냅샷 발행)입니다.

| 구성 | 평균 ms | 차이 | t |
|---|---|---|---|
| 단일 실행 파일 | 2.570 | 기준 | |
| 단일 실행 파일 + PIC | 2.577 | +0.3% | 0.4 |
| 런타임 | 2.556 | −0.6% | −0.6 |
| 런타임, 로컬 스케줄러 | 2.583 | +0.5% | 0.9 |
| 런타임, GC 스레드·진단 끔 | 2.566 | −0.1% | −0.2 |
| 런타임, 스냅샷 끔 | 2.579 | +0.4% | 0.6 |
| 런타임, 모두 끔 | 2.578 | +0.3% | 0.4 |
| 단일 실행 파일, 스냅샷 끔 | 2.576 | +0.2% | 0.5 |

2. **순서를 바꾼 2자 비교(8회씩):** 단일→런타임 순서에서 +0.2%(t 0.3), 런타임→단일 순서에서 단일이 +0.9%(t 1.4) 느렸습니다.
3. **계측 후 10회 비교:** 위 표에서 단일 실행 파일이 런타임보다 +0.3%(t 0.4)입니다.
4. **단계별 비교(counters, 4회씩, `OTS_PROFILE_REPORT`):** 런타임은 CPU 단계에서 프레임당 약 10 µs를 더 씁니다(gather +7.3, sim +3.4, input +2.1, build +2.0, hud +1.4 µs). 대신 GPU 대기(`frame.wait`)가 6.6 µs, record가 5.3 µs 짧아 프레임 시간 합계는 같습니다. 4회뿐이라 단계별 차이가 유의한지는 확인하지 못했습니다.

**결론:**
- 이번 세션에서는 +1.6%가 재현되지 않았습니다. 여러 번 비교한 차이가 모두 ±1.1% 안이고 부호도 바뀝니다.
- PIC, 스케줄러 어댑터, GC 스레드, 진단 폴링, 스냅샷 발행은 하나씩 꺼도 측정 가능한 차이를 만들지 않았습니다. 따라서 이들 중 하나가 원인이라는 증거는 없습니다.
- 이전의 +1.6%(t ≈ 2.1)는 세션 사이·순서 변동(약 ±1%)으로 설명되는 범위입니다. 다만 원인을 증명한 것은 아니고 "재현 안 됨"이 측정 사실입니다.
- 단계별 CPU 시간의 작은 증가(약 10 µs)가 GPU에 묶인 이 장면에서 대기로 흡수되는지는 미결입니다. CPU에 묶인 장면에서 단계별로 다시 재야 판정할 수 있습니다.

### 한계와 남은 일
처음 보고한 한계 중 다음은 고쳤습니다.
- CPU 실행 시간: 스레드별 사용률 샘플, 선택적인 범위별 CPU 시간
- 잠금 경합: 프로파일 잠금
- 잡 의존성: 카운터 완료, `submitAfter`, 대기 화살표
- GPU 업로드 시간: 업로드 줄
- 할당 주소
- 패널: 깊이 16까지, 이름 거르기, 내보낸 트레이스 다시 열기, CPU 시간 열
- 게임 코드 계측
- Darwin 스레드 ID: `pthread_threadid_np`

남은 것:
- **범위별 CPU 시간의 비용:** Linux에서 범위 하나가 약 1.15 µs라 선택 기능으로만 둡니다. 스레드별 사용률 샘플은 항상 켜지지만(trace 모드), 50 ms 단위라 짧은 구간의 CPU 시간은 알 수 없습니다. OS 문맥 전환 추적(perf, ETW)과는 연결하지 않았습니다.
- **잠금:** 프로파일 잠금을 적용한 곳만 보입니다. 다른 `std::mutex`는 경합이 있어도 나오지 않습니다.
- **GPU:** 전송 전용 큐를 쓰지 않으므로 큐 사이 겹침은 볼 것이 없습니다. 보정 타임스탬프가 없는 장치에서는 GPU 시각이 추정값입니다. 즉시 업로드 시각은 펜스가 풀린 시점을 끝으로 놓은 상한입니다.
- **트레이스 다시 열기:** 패널은 자기가 내보낸 형식(Chrome Trace JSON)만 읽습니다. 다시 열면 범위·대기·잠금·잡·GPU를 보여 주지만, IPC 화살표와 카운터는 보여 주지 않습니다(Perfetto에서는 보입니다).
- **Windows:** CPU 시간(`GetThreadTimes`)과 스레드 ID 경로는 작성만 했고, 이 기기에 Windows 헤더·컴파일러가 없어 빌드도 해 보지 못했습니다. 사용률 샘플은 Linux에서만 동작합니다.
- **+1.6% 런타임 오버헤드:** 재현되지 않았고 원인도 증명하지 못했습니다(위 조사).

## 창 시스템과 DWM

창 관리(Window Manager)와 화면 합성(DWM)을 엔진 서브시스템으로 정리한 기록입니다. OS를 흉내 내는 것이 아니라 역할을 나눈 것입니다. 창 관리자는 창을 갖고, UI 프레임워크는 위젯과 배치를 갖고, 렌더러는 장면을 만들고, DWM은 그 위에 창들을 합성합니다. 응용은 `createWindow()`로 창을 만들고 합성기를 알 필요가 없습니다.

### 이전 구조 [사실]
- `phx::ui::UI`가 창 목록(`windows_`, 뒤가 앞), 포커스, 포인터 캡처, 히트 테스트, 콤보 드롭다운, 입력 라우팅을 모두 가졌습니다. 창 핸들은 없고 `addWindow()`가 `ui::Window&`를 돌려줬습니다. 모달 플래그는 저장만 하고 쓰지 않았습니다.
- 무효화는 **UI 전체 단위**였습니다. 어느 위젯이든 `repaint()`하면 `UI::dirty_`가 켜지고, `UI::build()`가 보이는 창 전부를 다시 배치·도형화했습니다. 창을 1픽셀 끌어도 모든 창을 다시 만들었습니다.
- 게임(`Game::hud`)은 HUD 정점, 프로파일러 패널, `UI::build()` 결과를 벡터 하나에 이어 붙였습니다. HUD는 30 Hz로 다시 만들었지만, 창이 하나라도 보이면 매 프레임 HUD까지 다시 만들었습니다. 런타임 모니터는 HUD 안에 그렸습니다.
- `UIRenderer`는 그 벡터를 매 프레임 슬롯 버퍼에 복사하고, 톤 매핑 뒤 최종 이미지 위에 그리기 호출 한 번으로 그렸습니다. 중간 이미지는 없습니다(프레임 생성일 때만 UI 단독 이미지).
- 메인 메뉴는 `UIPresenter`로 UI만 있는 화면을 띄웁니다.

### 구조 [사실]
- **Window Manager = `phx::ui::UI`**(별칭 `ui::WindowManager`). 기존 포커스·캡처·히트 테스트·입력 라우팅을 그대로 쓰고 창의 수명과 상태를 맡습니다. GPU는 만지지 않습니다.
  - 창은 `HWindow`(`abi/Handle.h`, `PHX_KIND_WINDOW`)로 다룹니다. 저장소는 Executive의 `HandleTable`이고 카운터는 Object Manager에 "Window"(소유자 ui)로 등록합니다. 두 번째 핸들 레지스트리는 없습니다. 오래된 핸들은 `PHX_E_STALE_HANDLE`로 거절하고 Object Manager가 셉니다.
  - API: `createWindow(WindowDesc)`, `destroyWindow`, `showWindow`, `hideWindow`, `moveWindow`, `resizeWindow`, `setWindowTitle`, `setWindowOpacity`, `setWindowFocus`, `setWindowUpdateInterval`, `setWindowFlags`, `invalidateWindow`. 같은 이름의 자유 함수가 `UI::current()`(처음 만든 UI 또는 `setCurrent`)에 작용합니다.
  - 역할(`WindowRole`, 배타적): `TopLevel`(위젯 창), `Popup`(부모 기준 위치, 다른 곳을 누르면 숨음, 부모와 함께 움직이고 숨음), `Overlay`(콜백으로 그리는 창: HUD, 도구 오버레이), `Native`(호스트의 OS 창, OSAL 창을 백엔드로 연결).
  - 동작 플래그(`WindowFlags`, 조합 가능): `Visible`, `Resizable`(오른쪽 아래 손잡이와 네 변(위는 얇게, 닫기 버튼 옆 오른쪽 위는 제외)을 마우스로 끌어 조절. 창의 내용이 덮고 있어도 테두리는 창이 먼저 받음. `WindowDesc`와 `addWindow`의 기본값. 막을 창은 만들 때 빼거나 `addWindow(title, false)`, 나중에 `setWindowFlags(w, None, Resizable)`), `Closable`, `Modal`(보이는 동안 아래 창은 포인터를 못 받음), `Movable`, `Surface`(DWM 표면 경로), `NoInput`, `FillScreen`.
  - 만들기 순서: 검증 → 객체 → `HWindow` → 상태 등록 → (Native면 백엔드 연결, 실패하면 핸들을 돌려주고 아무것도 남기지 않음) → 위젯 트리 → 쌓기 순서 → `Created` 알림(DWM이 합성 노드를 붙임).
  - 없애기: 자식 먼저 → 입력 라우팅(호버, 캡처, 포커스, 드롭다운) → `Destroyed` 알림(DWM이 노드를 떼고, 표면은 렌더러가 GPU가 끝낸 뒤 해제) → 네이티브 분리 → 핸들 무효화. 숨기기(`hideWindow`, 닫기 버튼)는 없애기와 다릅니다.
  - 쌓기 순서: 레이어(`Base` < `GameUI` < `Window` < `Overlay` < `Cursor`), 그 안에서 앞으로 올라온 순서. 팝업은 부모를 앞으로 올리면 같이 올라옵니다.
  - 기존 API는 어댑터로 남깁니다: `addWindow(title, resizable = true)`은 `createWindow`로 만든 위젯 창을 돌려주고, `UI::build(out)`은 내부 합성기(표면 끔)로 합성해 돌려줍니다. 메인 메뉴와 `UIDemo`가 이 길을 씁니다.
- **DWM = `phx::ui::Compositor`**(`engine/phx/ui/Compositor.*`). 창마다 합성 노드(`CompositionNode`: 창, 레이어, 위치, 클립, 이동량, 불투명도, 순서, 보임)와 도형 캐시를 둡니다. 창 상태의 권위는 창 관리자에 있고 DWM은 읽기만 합니다. 렌더 스레드(이 엔진에서는 메인 스레드)에서 돌며 별도 스레드·프로세스는 없습니다. CPU만 쓰므로 헤드리스 프로그램도 GPU 없이 씁니다.
  - 창이 만들어지면 리스너로 자동 등록됩니다. 응용이 DWM에 등록하는 일은 없습니다.
  - 3D 장면이 Base 레이어입니다. DWM은 장면·조명·후처리를 하지 않고, 톤 매핑이 끝난 최종 이미지 위에 합성 결과를 그립니다(기존 UI 위치 그대로).
- **무효화 [사실]:** `InvalidationFlags`가 `Layout`, `Content`, `Transform`, `Surface`를 나눕니다.
  - 위젯의 `repaint()`/`revalidate()`는 이제 **그 위젯이 든 창**만 무효화합니다(`Content`, `Layout|Content`).
  - 창 이동(제목 표시줄 끌기, `moveWindow`)은 `Transform`입니다. 위젯 트리의 절대 좌표를 한꺼번에 옮기고(다시 배치하지 않음), DWM은 캐시한 정점과 클립 사각형을 정수 픽셀만큼 옮겨 다시 씁니다. 옮긴 결과는 새로 만든 것과 정점 단위로 같습니다(시험). 화면에 잘린 채 만든 도형이거나, 이동량이 정수가 아니거나, 옮긴 뒤 화면을 벗어나면 다시 만듭니다.
  - 불투명도는 합성할 때 정점 알파에 곱합니다. 다시 만들지 않습니다.
  - 글꼴 아틀라스가 비워지면(`fonts().generation()`) 모든 창의 캐시를 버립니다. 그리다가 아틀라스가 비워지면 한 번 더 만듭니다.
  - 화면 크기가 바뀌면 모든 창이 `Layout|Content`입니다.
  - 상세한 손상 영역(damage region) 분할은 하지 않았습니다. 창 단위 캐싱이 먼저입니다.
- **갱신 주기 [사실]:** 창마다 `updateInterval`(초)을 둡니다. 그 안에 들어온 `Content` 무효화는 미루고 캐시를 그립니다. `Layout`·`Surface`(크기 변화)는 미루지 않습니다. 숨은 창은 만들지 않고, 다시 보일 때 만듭니다. 응용 로직은 창이 숨어도 멈추지 않습니다.
  - 게임: HUD는 `GameUI` 레이어의 Overlay 창, 30 Hz(툴팁이 마우스를 따라갈 때만 매 프레임). PHX 프로파일러 패널은 `Window` 레이어의 위젯 창이며 30 Hz로 갱신합니다. 런타임 모니터("System Monitor")는 다른 창처럼 옮기고 크기를 바꾸고 닫을 수 있는 위젯 창으로, 모니터 내용이 바뀔 때(2 Hz)만 다시 그립니다. 설정 창·관제 콘솔·세계 관제반은 위젯 창으로, 자기가 바뀔 때만 다시 만듭니다. 시뮬레이션 시간과 결정성은 바뀌지 않습니다(결정성 검사 통과).
- **두 가지 합성 경로 [사실]:**
  - **직접(기본):** 창의 삼각형을 합성 목록에 그대로 넣습니다. 직접 창은 모두 합쳐 그리기 호출 하나이고, 전체 화면 중간 이미지는 없습니다. 아무것도 바뀌지 않은 프레임은 `update()`가 합성하지 않고 `false`를 돌려주며, `UIRenderer`는 슬롯이 이미 가진 합성 리비전이면 정점 복사도 건너뜁니다.
  - **표면(`WindowFlags::Surface`, 선택):** 창 내용을 그 창만의 GPU 이미지(최종 이미지와 같은 UNORM 형식, 그림자 여백 포함)에 내용이 바뀔 때만 그리고, 합성할 때는 사각형 하나(미리 곱한 알파, 불투명도는 색조로)를 그립니다. 이동·불투명도 변화에 내용을 다시 그리지 않습니다. 표면 내용 정점도 같은 슬롯 버퍼에 들어가므로 따로 수명을 관리할 버퍼가 없습니다. 표면을 다시 쓸 때는 앞선 프레임의 샘플링 뒤로 장벽을 겁니다. 합성에서 빠진 표면은 그 표면을 마지막으로 쓴 프레임의 펜스가 지난 뒤에 해제합니다(고정 프레임 수를 가정하지 않음). `vkDeviceWaitIdle`은 쓰지 않습니다. 화면에 잘린 창은 그동안 직접 경로로 그립니다.
  - 기본은 직접 경로이고, 표면은 창마다 켭니다. `OTS_UI_SURFACES=1`이면 게임의 모든 위젯 창을 표면 경로로 그립니다(시험·A/B용). `PHX_DWM_SURFACES=off`는 표면을 끄고, `PHX_DWM_CACHE=off`는 예전처럼 한 창이 바뀌면 모든 창을 다시 만듭니다(A/B용).
- **입력 [사실]:** 기존 `feedUi`가 창 관리자로 넘기는 길 그대로입니다. Overlay 창은 입력을 받지 않습니다. 모달 창이 보이면 그 아래 창은 포인터를 받지 않습니다. 팝업 창 밖을 누르면 팝업이 숨습니다.
- **프로파일러 [사실]:** CPU 범위 `WindowManager::InputDispatch`, `WindowManager::Update`, `UI::Layout`, `UI::GeometryBuild`, `DWM::Update`, `DWM::Composition`, `DWM::Upload`, `DWM::SurfaceUpdate`, `DWM::Present`. GPU는 기존 "ui" 패스(직접 UI와 표면 합성)와, 표면을 다시 그린 프레임의 보조 구간 "ui.surfaces". 카운터(off 모드가 아닐 때): `dwm.windows`, `dwm.visibleWindows`, `dwm.dirtyWindows`, `dwm.cachedWindows`, `dwm.nodes`, `dwm.surfaces`, `dwm.surfaceBytes`, `ui.vertices`, `ui.geometryRebuilds`, `ui.geometryCacheHitPct`, `dwm.drawCalls`, `dwm.skippedUpdates`. 게임은 종료할 때 DWM 통계를 한 줄 남깁니다(`DWM: … windows …`).

### 시험 [사실]
- `phx_window_tests`(CTest `window_system`, CPU만, 헤드리스): 만들기·없애기, 잘못된 인자·오래된 핸들(Object Manager 카운트 포함), 네이티브 백엔드 없음·연결 실패 뒤 상태 없음, 보임·숨김·닫기, 쌓기 순서와 레이어, 포커스 이동, 포인터 캡처 해제, 모달, 부모-자식 수명, 팝업(상대 위치, 함께 이동, 바깥 누르면 숨음), 창 단위 무효화, 이동 시 캐시 재사용(새로 만든 것과 정점 단위로 같음), 소수 픽셀·화면 밖 이동은 다시 만듦, 갱신 주기, 숨은 창, 글꼴 아틀라스 세대, 합성 순서, 클립, 불투명도, 표면(크기, 이동해도 내용 리비전 유지, 불투명도, 없애면 빠짐, 끄면 직접 경로), 기존 어댑터, 헤드리스.
- 기존 `phx_ui_tests`(위젯 동작)는 바꾸지 않고 통과합니다.
- 게임: HUD·설정 창·프로파일러 패널이 보이는 장면을 기본, `PHX_DWM_CACHE=off`, `OTS_UI_SURFACES=1`로 찍어 비교했습니다. 표면 경로가 실제로 쓰였고(표면 1개, 1370 KiB, 그리기 호출 3), 설정 창 영역 326,400픽셀의 채널 차이는 최대 2/255입니다(미리 곱한 알파의 반올림).

### 성능 [측정]
같은 세션, 같은 기계(RTX 5070), 교차 실행입니다.

**게임 프레임 시간** (`tools/Ablation.py` 8회, safety-test 1388 m, 1600×900, vsync 끔, 600프레임 중 앞 200 버림). "before"는 이 작업 직전 소스(UI 파일과 `UIRenderer`는 HEAD, 나머지는 이 작업의 수정을 되돌림)를 따로 빌드한 것입니다. 차이는 before-nohud 기준입니다.

| 구성 | 평균 ms | sd | 차이 | t | P50 | P95 | P99 |
|---|---|---|---|---|---|---|---|
| before, HUD 없음 | 2.654 | 0.119 | 0 | 0 | 2.406 | 4.378 | 5.766 |
| after, HUD 없음 | 2.642 | 0.111 | −0.5% | −0.2 | 2.392 | 4.399 | 5.870 |
| before, HUD | 2.649 | 0.098 | −0.2% | −0.1 | 2.432 | 4.456 | 5.763 |
| after, HUD | 2.641 | 0.129 | −0.5% | −0.2 | 2.417 | 4.350 | 5.658 |
| before, HUD+설정 창+프로파일러 패널+모니터 | 2.721 | 0.107 | +2.5% | 1.2 | 2.411 | 4.450 | 6.726 |
| after, 같은 창들 | 2.749 | 0.089 | +3.6% | 1.8 | 2.433 | 4.592 | 7.073 |
| after, 같은 창들, `PHX_DWM_CACHE=off` | 2.744 | 0.119 | +3.4% | 1.5 | 2.418 | 4.705 | 7.873 |
| after, 같은 창들, 표면 경로 | 2.688 | 0.069 | +1.3% | 0.7 | 2.389 | 4.487 | 7.004 |

- 창 없음·HUD만: before와 after의 차이(−0.3% 안팎)는 잡음 범위입니다(|t| < 0.3).
- 도구 창을 모두 연 장면: after가 before보다 평균 +1.0%(2.749 대 2.721 ms)입니다. 두 구성의 표준편차가 0.09~0.11 ms라 이 차이는 판정할 수 없습니다(Welch t ≈ 0.6). P99는 after가 0.35 ms 높습니다. 이 장면의 비용은 대부분 프로파일러 패널(trace 모드)이 차지합니다. "회귀 없음"이 아니라 "이 측정으로는 2% 미만 차이를 가릴 수 없음"입니다.
- 표면 경로가 직접 경로보다 낮게 나왔지만(−2.2%) 역시 t가 작아 판정하지 않습니다.
- GPU: 표면 경로는 설정 창 하나에 1370 KiB VRAM을 더 씁니다. 직접 경로는 추가 VRAM이 없습니다. 프로세스 RAM(RSS)은 재지 않았습니다.

**UI CPU 비용** (`phx_window_bench 2000`, µs/프레임, 위젯 창 360×520 여덟 개, 1920×1080). 같은 소스를 before 트리에서도 빌드했습니다.

| 시나리오 | before `UI::build` P50 / P99 | after `Compositor` P50 / P99 | 할당/프레임 before → after |
|---|---|---|---|
| 1 보이는 창 없음 | 0.0 / 0.0 | 0.0 / 0.0 | 0 → 0 |
| 3 정적인 창 8개 | 0.0 / 0.0 | 0.1 / 0.3 | 0 → 0 |
| 4 8개 중 1개 갱신 | 523 / 708 | 115 / 202 | 1261 → 170 |
| 5 8개 중 4개 갱신 | 544 / 685 | 335 / 587 | 1280 → 675 |
| 6a 8개 중 1개 끌기 | 468 / 621 | 61 / 83 | 1211 → 1 |
| 6b 8개 중 1개 크기 바꾸기 | 467 / 745 | 116 / 200 | 1211 → 169 |
| 7 겹친 8개, 10프레임마다 앞으로 | 0 / 455 | 0.1 / 102 | 60 → 9 |
| 9a 정적 8개, 표면 | — | 0.1 / 0.4 | — |
| 9b 1개 끌기, 표면 | — | 85 / 141 | — |

- 바뀐 창이 하나일 때 4.5배, 끌기는 7.6배 빨라졌습니다. 끌기는 배치·도형화 없이 정점 이동과 합성뿐입니다.
- after의 `UI::build` 어댑터는 출력 정점을 한 번 더 복사하므로 `Compositor`를 바로 쓰는 것보다 40~50 µs 느립니다(메뉴만 씀).
- 표면 경로 끌기(85 µs)가 직접 경로(61 µs)보다 느린 것은 합성할 때 표면 내용 정점도 슬롯 버퍼로 넘기기 때문입니다. 대신 GPU에서는 끄는 동안 창 내용을 다시 그리지 않습니다.
- 입력 지연과 GPU UI 패스 시간은 따로 재지 않았습니다. 창 단위 GPU 시간은 프로파일러 "ui"/"ui.surfaces" 구간으로 볼 수 있습니다.

### 한계와 남은 일
- **네이티브 창은 하나:** `Native` 역할은 OSAL이 만든 게임 창을 Base 레이어로 등록하는 데까지입니다. 두 번째 OS 창(스왑체인 둘)은 만들지 않습니다. 백엔드가 거절합니다(`PHX_E_BUSY`).
- **3D 표면:** 편집기 뷰포트·보조 카메라 같은 3D 표면은 만들지 않았습니다. 합성 모델(표면 사각형)은 그것을 받을 수 있지만 렌더러가 표면에 장면을 그리는 길이 없습니다.
- **가림:** 완전히 가려진 창을 건너뛰는 처리는 없습니다. 지금 창들은 반투명 배경과 그림자가 있어 불투명 창으로 볼 수 없습니다.
- **커서 레이어:** 레이어는 있지만 게임은 OS 커서를 씁니다.
- **Overlay 창의 입력:** Overlay 창은 입력을 받지 않습니다. 프로파일러는 일반 창에서 마우스 입력을 받고, 상세 조작 키(Alt+…)는 게임이 패널로 넘깁니다.
- **메인 메뉴:** `UIPresenter`와 `UI::build` 어댑터를 그대로 씁니다(직접 경로).
- **검증하지 못한 것:** Vulkan 검증 계층(`[render] validation = 1`)은 이 기기에 `VK_LAYER_KHRONOS_validation`이 설치되어 있지 않아 돌리지 못했습니다. Windows·macOS는 빌드·실행하지 못했습니다. 창 크기 바꾸기·스왑체인 재생성은 기존 경로(`setScreenSize` → 전체 `Layout`)를 쓰고 CPU 시험으로만 확인했습니다.

## UI 스레드

창 관리자와 DWM의 CPU 일을 게임 스레드(Supervisor)에서 떼어 UI 스레드에서 돌리는 선택 기능입니다. `[ui] thread = 1` 또는 `OTS_UI_THREAD=1`로 켭니다. 기본은 꺼져 있습니다(아래 측정). 같은 코드가 두 모드에서 돌고, A/B로 비교할 수 있습니다.

### 나눔 [사실]
| 일 | 스레드 |
|---|---|
| 네이티브 창 생성·제거, GLFW 이벤트 수신 | Supervisor |
| 논리적 창 관리자, 포커스·히트 테스트, 위젯 이벤트, 배치, 도형 만들기, 글꼴 아틀라스(CPU), DWM 합성 데이터 | UI |
| 글꼴 아틀라스 GPU 올리기, DWM 표면(GPU), 최종 합성 | Render |

- **`phx::UIHost`**(`engine/phx/platform/UIHost.*`): `ui::UI`와 `ui::Compositor`를 가지고, 인라인이나 UI 스레드(역할 `UI`, 이름 `ui`)에서 돌립니다. 게임은 로딩 화면이 끝난 뒤 `start()`로 스레드를 켭니다(창과 위젯은 그 전에 인라인으로 만듦).
- **깨어나는 방식:** 고정 주기로 돌지 않습니다. 명령(`run`), 입력, 그리고 갱신 주기에 걸려 미뤄진 창이 때가 될 때(`Compositor::nextDue`)만 깹니다. 아무 일도 없으면 잡니다(시험: 100 ms 동안 깨어남 없음).
- **갱신 주기:** 창별 `updateInterval`을 그대로 씁니다. 마우스·창 이동은 이벤트로, 일반 위젯은 무효화될 때, HUD 30 Hz(툴팁이 마우스를 따라가는 동안 매번), 관제반 모델 2 Hz, 프로파일러 패널 30 Hz(자료는 패널 스레드가 4 Hz로), 시스템 모니터 2 Hz, 정적인 창은 갱신하지 않습니다.

### 규칙 [사실]
- **Supervisor → UI:** `run(fn)`. 위젯은 `fn` 안에서만 만집니다. 필요한 값은 값으로 담아 보냅니다. 인라인이면 바로 실행합니다.
- **UI → Supervisor:** 위젯 리스너는 게임 상태를 직접 바꾸지 않습니다. `toSupervisor(fn)`로 넘기고, 게임 스레드가 프레임마다 `drainSupervisor()`로 실행합니다. 설정 창(렌더러·설정 파일·창), 세계 관제반(신호 누름·전철기 전환), 관제 콘솔(지시 송신), 네이티브 창 제목이 이 길을 씁니다. 창 닫기처럼 UI 자신의 일은 그 자리에서 합니다.
- **게임 상태를 그리는 창:** 그리는 쪽은 게임 스레드가 만든 모델만 읽습니다. HUD는 `makeHudModel`(게임 스레드: 시뮬레이션을 읽어 문자열·값)과 `paintHud`(UI: 배치·도형)로 나눴고, 세계 관제반은 `BoardModel`(점유·진로·전철기·현시·열차 위치, 2 Hz)을 그립니다. 관제반 배치와 컴파일된 철도처럼 바뀌지 않는 것은 그대로 읽습니다.
- **입력 소비:** `UIHost::input(e)`가 바로 답합니다. 스레드 모드에서는 UI가 마지막으로 발행한 라우팅(입력을 받는 창의 사각형과 모달 여부, 캡처, 드롭다운, 키보드 포커스, 맨 앞 창)으로 정합니다. UI가 받은 이벤트는 게임이 쓰지 않고, 마우스 이벤트는 모두 UI로 보냅니다(호버, 끌기 끝). 라우팅은 UI 갱신 한 번만큼 늦을 수 있습니다.
- **글꼴 아틀라스와 스냅숏 수명:** UI 스레드가 아틀라스를 가집니다. 발행하는 스냅숏(`UIFrame`)은 합성 결과와, 렌더러가 아직 받지 않은 아틀라스 행(마지막으로 가져간 스냅숏 이후 바뀐 행, 아틀라스를 비웠으면 전부)을 함께 담은 불변 객체입니다. 렌더러는 스냅숏만 읽고(`UIRenderer::upload(..., atlas)`), UI 스레드는 다음 것을 따로 만듭니다. 그래서 글리프 위치와 아틀라스 텍셀이 언제나 같은 세대에서 옵니다.
- **한계:** UI 스레드가 따로 있어도 Supervisor가 GLFW 이벤트를 못 펌프하거나 렌더 스레드가 멈추면 화면의 UI 응답은 보장되지 않습니다.

### A/B [측정]
Debug, 1600×900 네이티브(vsync·DLSS·FG 끔), 경부선 운행표 333편성, 2000프레임 × 3회 평균. 이 장면은 GPU(약 4.7 ms)가 상한입니다.

| 장면 | 모드 | fps | P99 | Supervisor CPU | HUD 단계 | UI 작업 | UI 반영 지연 평균 / 최대 |
|---|---|---|---|---|---|---|---|
| 운전 HUD | inline | 197.1 | 10.97 ms | 1.65 ms | 0.59 ms | 0.31 ms/프레임 | 0 |
| 운전 HUD | thread | 204.6 | 7.93 ms | 1.24 ms | 0.26 ms | 1.90 ms/깨어남 | 1.9 / 7.9 ms |
| 설정 창 + 프로파일러 패널 | inline | 207.1 | 8.38 ms | 1.53 ms | 0.52 ms | 0.27 ms/프레임 | 0 |
| 설정 창 + 프로파일러 패널 | thread | 194.9 | 9.50 ms | 1.36 ms | 0.27 ms | 1.96 ms/깨어남 | 2.0 / 10.0 ms |

- Supervisor CPU는 두 장면 모두 0.2~0.4 ms 줄었습니다(HUD 단계 절반 이하).
- fps와 P99는 두 장면에서 방향이 반대이고 실행 사이 차이보다 작습니다. 이 측정으로는 판정할 수 없습니다.
- UI에 보낸 명령·입력이 화면용 스냅숏에 들어가기까지 평균 2 ms, 최대 약 1프레임이 더 걸립니다(인라인은 같은 프레임).
- UI 스레드의 일은 깨어날 때마다 약 2 ms(Debug)이고 대부분 잡니다. 워커 수(하드웨어 스레드 − 3)는 그대로 두었습니다. UI 부하가 계속 높은 응용(에디터, 관제)이면 워커 몫을 하나 더 빼는 것을 검토합니다.
- 세계 관제반을 연 세계 모드(대전조차장, 400프레임): 관제반이 보이는 1.5 km만이 아니라 철도 전체(정점 78만 개)를 그려 UI 정점 버퍼(39만)를 넘었고, 그래서 UI가 통째로 안 보였습니다(인라인 116 fps, 최악 274 ms). 화면 밖 선로와 그 위의 신호·전철기·승강장·열차를 그리지 않게 하자 정점 6만 4천 개, 인라인 294 fps(최악 13 ms), UI 스레드 244 fps로 둘 다 정상입니다.
- 결론: GPU가 상한인 운전 장면에서는 이득이 Supervisor CPU뿐이라 기본은 끕니다. CPU가 상한인 장면, UI가 큰 응용(에디터, 관제)에서 켜는 것을 권합니다.

### 시험 [사실]
`ctest`의 `ui_host`(`engine/tests/UIHostTests.cpp`)가 인라인과 스레드 모드 모두에서 다음을 확인합니다: 창 위·밖의 입력 라우팅, 버튼 클릭의 리스너 명령이 UI 스레드가 아니라 Supervisor에서 실행됨, 키보드 포커스에 따른 키 소비, 첫 스냅숏이 아틀라스 전체를 담음, `run()`으로 바꾼 내용이 새 스냅숏에 나옴, 일이 없을 때 깨어나지 않음, `stop()` 뒤 인라인으로 돌아감.

## 측정 기반 최적화와 GPU 장치 손실 수정 [측정]

프로파일러(`PHX_PROFILE=counters`, `OTS_PROFILE_REPORT`)로 장면마다 시간이 가장 많이 드는 곳을 찾아 고친 기록입니다.

- **세계 신호(`WorldSignals::update`):** 경부선 세계에서 프레임당 3.72 ms(CPU 프레임 시간의 90% 이상)였습니다. 고친 뒤 0.074 ms입니다. 결과는 같고, 세계·레일 selftest와 결정성 검사를 통과합니다.
  - 신호기마다 진로 전체를 훑던 것을 신호기별 진로 목록(`routesFrom_`)으로 바꿨습니다.
  - 자기 열차를 뺀 두 번째 계산(수신기용 현시)은 첫 계산에서 자기 열차를 만난 신호기만 다시 합니다.
  - 열차가 놓인 구간과 전철기가 지난번과 같으면 계산하지 않습니다(스텝이 없는 프레임).
  - 경부선 세계(테스트 열차, 자동운전, MSAA, vsync 끔): 시뮬레이션 단계 3.54 → 0.23 ms, 평균 3.91 → 3.56 ms(이제 GPU 병목), 1% low 160 → 225 fps.
- **지오메트리 힙이 꽉 찼을 때(`MeshCache::upload`):** 업로드를 기다리는 메시마다 매 프레임 전체 객체를 훑고 하나씩만 내보내던 것(대기 수 × 객체 수)을, 한 프레임에 한 번 훑어 그 메시가 들어갈 만큼 오래 안 쓴 객체를 내보내는 것으로 바꿨습니다. 보이는 메시가 힙보다 크면 여전히 내보내고 다시 올리기를 되풀이합니다(48 MB로 줄여 시험: 평균 10.3 ms, p99 53 ms). 그럴 때는 `[render] vertexHeapMB`·`indexHeapMB`를 올립니다.
- **GPU 장치 손실(`VK_ERROR_DEVICE_LOST`, NVIDIA Xid 109) 수정:** `RayScene`의 객체 표(객체마다 BLAS 주소)가 CPU에 매핑된 버퍼 하나였고, CPU가 프레임 N을 기록하면서 곧바로 고쳐 썼습니다. GPU가 아직 프레임 N−1을 실행 중이면 그 프레임의 TLAS가 프레임 N에서야 빌드될 BLAS를 가리켜 광선 순회가 쓰레기 메모리를 읽었습니다. CPU가 GPU보다 앞설 때(GPU 병목)만 생겨서, 위 신호 최적화 뒤 경부선 세계에서 실행의 절반가량이 14초 안에 장치 손실로 끝났습니다. 이제 표는 장치 메모리이고, 바뀐 항목은 그 프레임의 커맨드 버퍼(`vkCmdUpdateBuffer`)로 기록합니다(`RayScene::flushObjects`). 수정 뒤 18번(GI 끔 12, GI 켬 6) 모두 정상입니다.
- **진단 도구(새로 넣음):**
  - 장치 손실 때 `VK_EXT_device_fault`가 있으면 잘못 접근한 GPU 주소와 종류를 stderr에 씁니다(`phxVkReportDeviceFault`).
  - `PHX_GPU_CHECKPOINTS=1`: NVIDIA 진단 체크포인트를 렌더 그래프 패스와 GPU 프로파일러 구간마다 찍고, 장치 손실 때 GPU가 마지막으로 지난 패스를 씁니다.
  - `PHX_LOG_BUFFERS=1`: 버퍼를 만들고 없앨 때마다 디바이스 주소 범위를 stderr에 씁니다. 장치 손실 주소가 어느 버퍼였는지 찾는 데 씁니다.
- **컴파일된 세계를 노선으로 달릴 때의 로딩(`buildNativeRoute`):** 경부선 세계 + KTX에서 메뉴로 시작하면 경고 뒤 약 16초 동안 창이 멈췄습니다. 블록(25 m, 6440개)마다 부르는 곡선·기울기 조회(`Align::curveAt`·`gradeAt`·`meanCurvature`)가 매번 노선 처음부터 모든 변화점을 훑었기 때문입니다(본선 곡선 변화 59,718개). 변화점 시작 위치의 앞쪽 최댓값과 이진 탐색으로 O(log n)에 같은 값을 냅니다. 옛 구현과 모든 선에서 0.37 m 간격으로 비교해 차이 0이었습니다. 노선 만들기 약 15.8초 → 1.9초, 첫 프레임 20.4초 → 6.0초입니다. 설계 규칙 경고는 선마다 5개만 쓰고 나머지는 개수로 줄였습니다(88,008줄 → 451줄).
- **KTX + 경부선 세계, 3440×1382 DLAA에서 10 fps:** 원인이 둘이었습니다.
  - 지오메트리 힙(512 MB 고정)이 처음부터 차서, 스트리머가 보는 범위의 객체를 매 프레임 내보내고 다시 올렸습니다(600프레임 중 329프레임). 당시 시험에서는 힙을 GPU 메모리에 맞췄습니다(현재 자동 크기는 [렌더러 구조](architecture.md) 참조). 정점 VRAM의 1/12(512 MB–1.5 GB, 12 GB 카드에서 약 1 GB), 인덱스는 그 1/4, 설정값보다 작지 않게(`MeshCache` `sized`). 1/8로 잡았더니 로딩 중 음성 인식(whisper, 같은 GPU)의 할당이 실패했습니다. 객체 내보내기 0회, CPU 11.0 → 4.2 ms(1600×900 DLSS 품질).
  - 전조등 두 개의 광선 추적 그림자가 장면 패스를 20.3 ms로 만들었습니다(끄면 6.0 ms). 전조등 빛은 날이 어두워져야 보이므로, 그림자 광선은 해 고도가 승강장 램프가 켜지는 기준(sun.y < 0.10) 아래일 때만 쏩니다. 낮 GPU 27.4 → 12.8 ms(36 → 77 fps). 밤에는 전조등을 램프 하나(발광점 셋: 아래 좌우 둘, 위 가운데 하나, `Lamp::pairHalf`·`top`)로 바꿔 그림자 광선을 램프 가운데로 한 번만 쏩니다. 밤 GPU 25.7 → 19.1 ms(38.6 → 52 fps). 밤 화면 회귀 기준 이미지는 이 변화로 새로 만들었습니다.
- **GI·전조등 그림자 뒤 프레임 반토막(경부선 세계, 1600×900 DLSS 품질, RTX 5070):** GI를 켜면 177 fps, 끄면 291 fps였습니다. GI 패스가 2.8 ms(프로브 약 1만 2천 개 × 광선 64개를 매 프레임), 밤에는 운전실 전조등 그림자 광선이 장면 패스에 2.7 ms를 더했습니다. 고친 것:
  - 프로브 갱신 주기 2·3·6 → 4·8·16프레임, 이동 평균 최대 0.97 → 0.94(빛을 따라가는 시간은 그대로): GI 2.81 → 1.59 ms.
  - 차례인 프로브만 목록으로 모아 간접 디스패치(전에는 약 11만 작업 그룹 대부분이 빈손): 1.59 → 1.41 ms.
  - 눈에서 40 m 안의 전조등은 그림자 광선을 쏘지 않음(보는 자리에서 비춘 그림자는 보이지 않음): 밤 장면 패스 3.84 → 1.01 ms.
  - 결과: 낮 176.8 → 233.5 fps(GPU 5.52 → 4.08 ms), 밤 136.2 → 252.3 fps(GPU 7.11 → 3.11 ms). `--frames` 벤치마크가 이제 GPU 패스별 시간도 남깁니다(`Benchmark: GPU passes`).
- **Debug 빌드에서 경부선 세계 62 fps(KTX, 1600×900 DLSS 품질):** CPU에 묶여 있었습니다(시뮬레이션 단계 10.6 ms, 모으기 3.6 ms).
  - 관제실 표시반(`ControlCenter::update`)이 선로 조각마다 전철기 전부를 훑어(조각 수 × 전철기 수) 매 프레임 9–11 ms를 썼습니다. 조각마다 그 조각을 갈래로 가진 전철기 목록을 처음 한 번 만들어 둡니다: 0.4 ms.
  - 관제실이 보이지 않을 때도(운전 중) 표시반 항목 수천 개를 하나씩 `emitStatic`에 넣었습니다. 이제 방 전체의 경계 구(`DynamicScene::ctcRadius_`)로 먼저 거릅니다: 모으기 3.6 → 2.0 ms.
  - 결과: Debug 61.8 → 155.9 fps, RelWithDebInfo 212 fps. 참고: 커널과 앱 모듈이 프로파일러 이름표를 따로 가져(`intern`) `OTS_PROFILE_REPORT`의 구간 이름이 어긋날 수 있으므로, 이번 측정은 임시 타이머로 확인했습니다.
- **열차 수가 많을 때(경부선, 운행표 333편성, Debug, 1600×900 DLAA):** 시뮬레이션이 렌더 스레드에서 돌았고, 열차 수에 비례 이상으로 커지는 곳이 여럿이었습니다. CPU 6.04 → 4.63 ms/프레임, 1% low 28.4 → 35.0 fps.
  - 시뮬레이션 스텝을 전용 스레드(지금은 `TaskThread`, Physics)로 옮겼습니다. `Renderer::render`를 `prepare`(시뮬레이션을 읽음)와 `submit`(읽지 않음)으로 나누고, 그 사이에 스텝을 맡겨 기록·제출·vsync 대기와 겹칩니다. 메인 스레드의 시뮬레이션 시간은 대기뿐(0.04 ms).
  - `Simulation::interpolate`가 화면 밖(meso) 열차까지 매 프레임 차량 자세를 계산했습니다. 이제 meso 열차는 건너뛰고, meso 판정은 그 열차 차례(4스텝마다)에 앞머리의 선로 자세로 합니다.
  - `routeSidings`가 스텝마다 열차마다 역마다 `sidingSwitch`(전철기 전부 + 갈래 추적)를 불렀습니다. 노선만으로 정해지므로 처음 한 번 계산해 둡니다: 3.98 → 0.19 s(워밍업 포함).
  - 관제실 표시반: 열차번호 창이 열차마다 운행 열차 전부를 훑고(N²) 문자열을 만들었고, 선로 조각마다 열차 전부를 검사했습니다. 번호는 한 번 만들어 두고, 열차의 선로 사슬로 점유 조각을 한 번에 표시하며, 그리기는 20 Hz로 합니다: 1.86 → 0.26 ms/프레임.
  - 지장점(fouling) 검사가 지장점마다 열차 쌍 전부(F·N²)였습니다. 엣지별 열차 목록으로 바꿨습니다. 폐색 갱신(`updateSections`)은 열차의 선로 목록을 선로·방향마다가 아니라 갱신마다 한 번 만듭니다.
  - 런타임 서비스 스냅숏(`phx.physics` 열차 목록)은 20 Hz로 만듭니다(프레임 카운터는 매 프레임).
- **네이티브(vsync·DLSS·FG 끔, Debug, 1600×900, 운행표 333편성) 로딩과 끊김:** 첫 프레임까지 34.7 → 14.4 s, 1% low 41 → 약 99 fps(평균 175 → 약 197 fps, 이제 GPU 4.7 ms가 상한).
  - 로딩: 세계를 노선으로 바꿀 때 옆 선로 찾기(`sideTracks`)가 세계의 모든 엣지를 5 m마다 투영했습니다. 격자 셀로 먼 엣지를 먼저 거르고, 반 넘게 벗어나면 그만둡니다. 분기기 곡선 반경(`leadRadius`)은 노드 60 m 안의 엣지만 봅니다: 8.7 → 3.5 s. 지선 블록마다 본선 블록 전부를 찾던 것(`hostBlock`)은 격자 색인으로: `buildNativeRoute` 5.5 → 2.7 s.
  - 로딩: 파일 통째 읽기가 바이트 단위 스트림 반복자였습니다(디버그에서 매우 느림). `readBinaryFile`(한 번에 읽기)로 모두 바꿨습니다: 세계 캐시 읽기 1.9 → 0.5 s, CJK 폰트(19 MB를 두 번 읽던 것을 한 번으로) 2.85 s → 8 ms.
  - 로딩: 지형 DEM 타일 디코딩, 타일과 건물의 선로 투영을 모든 코어로(`util/Parallel.hpp` `parallelFor`): 지형 7.0 → 2.1 s.
  - 로딩: 궤도 블록 메시의 키에 경로의 주소가 들어가 실행마다 키가 달라졌고, 절차 객체는 디스크 캐시 대상도 아니었습니다(디버그에서 블록 하나 0.3–2 s). 키를 경로 내용의 해시(`TrackPath::contentHash`)와 분기기 부속으로 만들고 `kBlockMeshVersion`을 넣어 궤도 블록만 디스크 캐시합니다: 초기 스트리밍 5.0 s(진척 없음 시한) → 1.1 s.
  - 로딩: 시작 전 운행 열차 워밍업(약 9800스텝)에서, 열차가 없는 선로·방향의 폐색은 지난번과 같으면 다시 계산하지 않고(`updateSections`), 본선 구간은 열차가 지날 수 있는 범위 밖이면 열차를 보지 않으며, 지장점은 열차 아래 엣지의 것만 봅니다: 2.5 → 1.6 s.
  - 끊김: `MeshCache`가 30프레임마다 객체 표 전체(수십만)를 훑어 LRU 제거를 했습니다(14 ms). 상주 메시 목록을 두고 매 프레임 1/30씩 봅니다. 제거 때 `GPUScene`·`RayScene`이 대기열을 선형 탐색하던 것도 O(1)로. 텍스처·메시 업로드는 프레임당 시간 예산(`[render] streamBudgetMs`, 기본 2 ms, 로딩 화면은 무제한) 안에서.
  - 끊김: 출발을 기다리는 세계 열차마다 모든 열차의 선로 사슬을 훑던 것(`WorldDriver::startClear`)을 스텝마다 한 번 만드는 엣지 점유표(`EdgeOccupancy`, `Simulation::trafficEpoch`)로.
- **노선 장면(safety-test):** CPU 일은 프레임당 약 0.7 ms이고 나머지는 GPU 대기입니다(GPU 2.29 ms). 더 줄이려면 셰이더 쪽을 봐야 합니다.

## 9. 위험과 대응
- **DSO 경계의 전역 상태:** 정적 라이브러리를 커널과 앱이 각각 링크하면 상태가 두 벌이 됩니다(예: `JobSystem`의 thread_local, `phx::log`). 공유하는 기능은 커널에만 두고 앱은 `PhxKernelApi`를 거칩니다. 로그는 커널 싱크로 보냅니다.
- **PIC와 LTO:** 공유 라이브러리용 PIC는 x86-64에서 비용이 작다고 봅니다[가정]. 6단계 기준선 비교로 확인합니다.
- **GLFW 메인 스레드 제약:** 창·입력은 Supervisor 스레드 전용으로 계약에 적습니다.
- **결정성:** 커널 스케줄은 시뮬레이션 스텝 안의 계산 순서를 바꾸지 않습니다(스텝은 Supervisor에서 순차 실행). IPC 입력은 tick 경계에서만 적용합니다.
- **검증 못 한 백엔드:** Windows·Darwin은 이 기기에서 실행하지 못했습니다. 그렇다고 표시하고, CI(`.github/workflows/windows.yml`)로 빌드만 확인합니다.
- **AGENTS.md와의 관계:**
  - "런타임은 C++와 C# 플러그인 호스트뿐": 관리 힙과 GC는 C++ 메모리 서브시스템이지 스크립트 런타임이 아니므로 충돌하지 않습니다.
  - "커밋은 요청 시에만": 지킵니다(이번 이행은 커밋하지 않음).
  - "문서는 한국어": 지킵니다.
  - 파일 이름: PascalCase(`Osal.h`, `HandleTable.hpp`)를 씁니다.

## 10. 수정·이동·보존 파일
- **보존:**
  - `engine/phx/jobs/*`(확장), `core/TripleBuffer.hpp`(IPC 공유 버퍼로 재사용)
  - `gpu/*`, `render/*`(그래픽 서비스 안)
  - `rail/*`(스냅샷 인덱스 핸들 유지), VMA, `FrameArena`
- **수정:**
  - `CMakeLists.txt`, `engine/CMakeLists.txt`(새 타깃, PIC, 테스트)
  - `src/Main.cpp`(앱 모듈 진입으로)
  - `src/util/ThreadPool.*`(어댑터 → 제거), `src/render/TextureCache.*`(`MaterialTable` 핸들)
  - `src/voice/STT.*`·`TTS.*`, `src/terrain/Geo.cpp`(서비스 스레드)
  - `engine/phx/platform/Window.*`(OSAL Window 경유)
- **새로 만듦:** `engine/phx/{abi,boot,osal,kernel,executive}/*`, `tests/*`, `tools/Phxctl.cpp`
- **프로파일러 작업에서 새로 만듦:** `engine/phx/abi/Profiler.h`, `engine/phx/profile/Profiler.*`, `engine/tests/ProfilerTests.cpp`·`ProfilerDisabledTU.cpp`, `src/render/ProfilerPanel.*`, `tools/Ablation.py`
- **창 시스템·DWM 작업에서 새로 만듦:** `engine/phx/ui/Compositor.*`, `engine/tests/WindowSystemTests.cpp`, `engine/tests/WindowBench.cpp`
- **창 시스템·DWM 작업에서 수정:** `engine/phx/ui/{UI.hpp,UI.cpp,Widgets.cpp,Font.hpp}`, `engine/phx/render/UIRenderer.*`, `engine/phx/platform/UIInput.cpp`, `engine/CMakeLists.txt`, `src/render/{Renderer,HUD}.*`, `src/game/Game.cpp`, `tools/Ablation.py`
- **프로파일러 작업에서 수정:** `abi/Kernel.h`(1.1: `profiler`), `kernel/{Kernel,Scheduler,ThreadManager,Ipc,IpcApi,ExecApi,Memory,Gc,Diagnostics}`, `jobs/JobSystem.*`, `gpu/{GPUProfiler,VulkanContext,Resources}`, `host/Host.cpp`, `src/util/Profiler.hpp`, `src/game/{Game,RuntimeServices}.cpp`, `src/render/{Renderer,FrameRecorder,MeshCache,TextureCache}.cpp`, `src/sim/World.cpp`, `src/audio/{SoundManager,TrainSounds}.cpp`, `tools/Phxctl.cpp`, `tests/Diagnostics.sh`
