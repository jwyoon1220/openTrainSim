cmake_minimum_required(VERSION 3.28)
# openTrainSim: an openBVE-compatible train simulator on the phx Vulkan engine (engine/).
project(openTrainSim LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif ()

# Compilers: GCC / Clang (Linux, MinGW) and MSVC (Windows). Set before the engine so it gets the
# same options.
if (MSVC)
    add_compile_options(/utf-8 /bigobj /Zc:preprocessor "$<$<COMPILE_LANGUAGE:CXX>:/permissive-;/Zc:__cplusplus;/EHsc>")
    set(OTS_WARNINGS /W3 /wd4244 /wd4267 /wd4305 /wd4996)
else ()
    set(OTS_WARNINGS -Wall -Wextra -Wno-missing-field-initializers)
endif ()
if (WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif ()

# Release / RelWithDebInfo: link-time optimisation across the engine and the game, and -O3 for
# hot loops (gather, function scripts, glm). OTS_NATIVE tunes for the build machine's CPU.
option(OTS_LTO "Link-time optimisation in optimised builds" ON)
option(OTS_NATIVE "Tune for the build machine (-march=native); the binary may not run elsewhere" OFF)
if (OTS_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT OTS_IPO_OK OUTPUT OTS_IPO_MSG LANGUAGES C CXX)
    if (OTS_IPO_OK)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO ON)
    endif ()
endif ()
if (NOT MSVC)
    add_compile_options("$<$<CONFIG:Release,RelWithDebInfo>:-O3>")
    if (OTS_NATIVE)
        add_compile_options(-march=native)
    endif ()
endif ()

# The game runs as an application module under the PHX runtime (phxboot → OSAL → kernel → module,
# docs/engine-kernel.md); off: the plain executable as before. Everything that goes into a module
# is position-independent code.
option(OTS_RUNTIME "Run openTrainSim as an application module under the PHX runtime" ON)
if (OTS_RUNTIME)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif ()

# Engine examples / tests are not needed; DLSS (SR / DLAA / frame generation) is.
set(PHX_DLSS ON CACHE BOOL "" FORCE)
set(PHX_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
# OTS_BUILD_TESTS: the engine's and the game's GPU-free unit tests under CTest (ctest --test-dir build).
option(OTS_BUILD_TESTS "Build the unit tests (engine and game) and register them with CTest" ON)
set(PHX_BUILD_TESTS ${OTS_BUILD_TESTS} CACHE BOOL "" FORCE)
if (OTS_BUILD_TESTS)
    enable_testing()
endif ()
add_subdirectory(engine)

if (NOT WIN32)
    find_package(Iconv REQUIRED) # legacy code pages (CP949, Shift_JIS); Windows uses its own API
endif ()

# GPU-free part: text/paths, openBVE parsers, simulation.
set(OTS_CORE_SOURCES
    src/util/Text.cpp
    src/util/Paths.cpp
    src/util/Config.cpp
    src/util/JSON.cpp
    src/util/Platform.cpp
    src/util/Image.cpp
    src/util/ThreadPool.cpp
    src/util/IOThread.cpp
    src/bve/FunctionScript.cpp
    src/bve/CSVB3DParser.cpp
    src/bve/XParser.cpp
    src/bve/AnimatedParser.cpp
    src/bve/GLTF.cpp
    src/bve/ObjectLibrary.cpp
    src/bve/AssetPack.cpp
    src/bve/RouteParser.cpp
    src/bve/TrainParser.cpp
    src/bve/Controls.cpp
    src/sim/Train.cpp
    src/sim/Plugin.cpp
    src/sim/World.cpp
    src/sim/Traffic.cpp
    src/safety/Safety.cpp
    src/safety/ATS.cpp
    src/safety/TVM430.cpp
    src/safety/ATP.cpp
    src/route/NativeRoute.cpp
    src/route/AssetLibrary.cpp
    src/route/WorldRoute.cpp
    src/world/WorldFollower.cpp
    src/world/WorldScene.cpp
    src/world/WorldCatenary.cpp
    src/bve/MeshSimplify.cpp
    src/world/WorldTurnouts.cpp
    src/world/WorldRun.cpp
    src/world/WorldSignals.cpp
    src/world/WorldDriver.cpp
    src/world/WorldDispatcher.cpp
    src/world/WorldService.cpp
    src/world/WorldSession.cpp
    src/world/WorldControl.cpp
    src/world/WorldSave.cpp
    src/world/WorldTerrain.cpp
    src/route/TrackBuilder.cpp
    src/route/BallastTexture.cpp
    src/route/ExternalAssets.cpp
    src/route/DesignRules.cpp
    src/bve/TrackNetwork.cpp
    src/bve/LegacyRouteAdapter.cpp
    src/rail/Topology.cpp
    src/rail/Frame.cpp
    src/rail/Alignment.cpp
    src/rail/LRS.cpp
    src/rail/Compiler.cpp
    src/rail/RailSnapshot.cpp
    src/rail/Cache.cpp
    src/rail/MacroRouting.cpp
    src/rail/PathFinder.cpp
    src/rail/Interlocking.cpp
    src/rail/Save.cpp
    src/rail/Schematic.cpp
    src/content/Address.cpp
    src/content/Source.cpp
    src/content/Package.cpp
    src/content/Macro.cpp
    src/content/PackageSet.cpp
    src/i18n/Catalog.cpp
    src/content/Zip.cpp
    src/terrain/Geo.cpp
    src/terrain/Track.cpp
    src/terrain/Model.cpp
    src/terrain/Mesh.cpp
    src/terrain/Terrain.cpp
    src/terrain/Buildings.cpp
    src/sky/Astronomy.cpp
    src/sky/Atmosphere.cpp
    src/audio/SoundCFG.cpp
    src/audio/VVVF.cpp
    src/audio/RailNoise.cpp
    src/audio/TrackSound.cpp
    src/audio/Ambience.cpp
)
# the running-sound synthesis runs per car on the audio thread: optimised in every build
set_source_files_properties(src/audio/RailNoise.cpp src/audio/TrackSound.cpp src/audio/Ambience.cpp PROPERTIES COMPILE_OPTIONS "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-O2>")
add_library(ots_core STATIC ${OTS_CORE_SOURCES})
target_include_directories(ots_core PUBLIC src)
target_include_directories(ots_core SYSTEM PRIVATE third_party/cgltf)
target_link_libraries(ots_core PRIVATE stb)
target_link_libraries(ots_core PUBLIC phx::core phx::kernel_exec phx::host glm::glm Threads::Threads glfw)
if (NOT WIN32)
    target_link_libraries(ots_core PUBLIC Iconv::Iconv)
endif ()
target_compile_definitions(ots_core PUBLIC GLFW_INCLUDE_NONE)
target_compile_options(ots_core PRIVATE ${OTS_WARNINGS})

# OpenEXR decoding for the NASA star map (tinyexr + its bundled miniz, BSD-3 / MIT).
include(FetchContent)
FetchContent_Declare(tinyexr URL https://github.com/syoyo/tinyexr/archive/refs/tags/v1.0.9.tar.gz SOURCE_SUBDIR _none)
FetchContent_MakeAvailable(tinyexr)
# miniz on its own: tinyexr's inflate, and the .otspkg content packages (src/content/Zip.cpp)
add_library(ots_miniz STATIC ${tinyexr_SOURCE_DIR}/deps/miniz/miniz.c)
target_include_directories(ots_miniz SYSTEM PUBLIC ${tinyexr_SOURCE_DIR}/deps/miniz)
if (NOT MSVC)
    target_compile_options(ots_miniz PRIVATE -w)
endif ()
target_link_libraries(ots_core PRIVATE ots_miniz)
add_library(ots_tinyexr STATIC src/sky/TinyEXR.cpp)
target_include_directories(ots_tinyexr SYSTEM PUBLIC ${tinyexr_SOURCE_DIR})
target_link_libraries(ots_tinyexr PUBLIC ots_miniz)
if (NOT MSVC)
    target_compile_options(ots_tinyexr PRIVATE -w)
endif ()

# Renderer + game (Vulkan).
add_library(ots_game STATIC
    src/render/TextureCache.cpp
    src/render/MeshCache.cpp
    src/render/GPUScene.cpp
    src/render/RayScene.cpp
    src/render/GlobalIllumination.cpp
    src/render/Exposure.cpp
    src/render/SkyEnvironment.cpp
    src/render/LightList.cpp
    src/render/HiZ.cpp
    src/render/Renderer.cpp
    src/render/VideoCapture.cpp
    src/render/RenderDevice.cpp
    src/render/RenderTargets.cpp
    src/render/ScenePipelines.cpp
    src/render/SceneStreamer.cpp
    src/render/DynamicScene.cpp
    src/render/FrameArena.cpp
    src/render/FrameLighting.cpp
    src/render/FrameRecorder.cpp
    src/render/FrameView.cpp
    src/render/HUD.cpp
    src/render/ProfilerPanel.cpp
    src/audio/TrainSounds.cpp
    src/audio/TrafficSounds.cpp
    src/audio/RailNoiseCars.cpp
    src/audio/SoundManager.cpp
    src/audio/Acoustics.cpp
    src/audio/Mic.cpp
    src/cab/Cab.cpp
    src/ctc/ControlCenter.cpp
    src/game/Game.cpp
    src/game/LoadingScreen.cpp
    src/game/WorldBoard.cpp
    src/game/Gamepad.cpp
    src/game/Autopilot.cpp
    src/game/Camera.cpp
    src/game/ControlDesk.cpp
    src/game/DispatcherConsole.cpp
    src/game/FrameBenchmark.cpp
    src/game/Player.cpp
    src/game/RadioLink.cpp
    src/game/SettingsWindow.cpp
    src/game/Setup.cpp
    src/game/TestHooks.cpp
    src/game/Catalogue.cpp
    src/game/Menu.cpp
    src/game/PlatformDoors.cpp
    src/game/ApproachAnnouncer.cpp
    src/game/RuntimeServices.cpp
    src/game/TaskThread.cpp)
target_link_libraries(ots_game PUBLIC ots_core phx::engine phx::audio)
target_link_libraries(ots_game PRIVATE ots_tinyexr)

include(cmake/Net.cmake)
# Opus (BSD) for radio voice: the system's, else built from source
find_package(PkgConfig QUIET)
if (PkgConfig_FOUND)
    pkg_check_modules(OPUS IMPORTED_TARGET opus)
endif ()
if (TARGET PkgConfig::OPUS)
    add_library(ots_opus INTERFACE)
    target_link_libraries(ots_opus INTERFACE PkgConfig::OPUS)
else ()
    set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(opus URL https://github.com/xiph/opus/archive/refs/tags/v1.6.1.tar.gz EXCLUDE_FROM_ALL SYSTEM)
    FetchContent_MakeAvailable(opus)
    add_library(ots_opus INTERFACE)
    target_link_libraries(ots_opus INTERFACE opus)
endif ()
# Mesh simplification for automatic LOD (render/MeshCache) and far stand-ins (bve/MeshSimplify): meshoptimizer.
include(FetchContent)
FetchContent_Declare(meshoptimizer URL https://github.com/zeux/meshoptimizer/archive/refs/tags/v0.22.tar.gz EXCLUDE_FROM_ALL SYSTEM)
FetchContent_MakeAvailable(meshoptimizer)
target_link_libraries(ots_game PRIVATE meshoptimizer)
target_link_libraries(ots_core PRIVATE meshoptimizer)

add_library(ots_net STATIC src/net/TLS.cpp src/net/QUIC.cpp src/net/Protocol.cpp src/net/Session.cpp src/net/Voice.cpp src/net/HTTPServer.cpp src/ctc/CTCWeb.cpp)
target_link_libraries(ots_net PUBLIC ots_core ots_ngtcp2 PRIVATE ots_opus)
target_compile_options(ots_net PRIVATE ${OTS_WARNINGS})
if (OTS_RUNTIME) # the dedicated server as a headless application module (docs/engine-kernel.md 7)
    add_library(OtsServer MODULE tools/Server.cpp tools/ServerModule.cpp)
    target_compile_definitions(OtsServer PRIVATE OTS_APP_MODULE=1)
    target_link_libraries(OtsServer PRIVATE ots_net phx_abi phx_host)
    set_target_properties(OtsServer PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR} RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
                          CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
    phx_boot_executable(ots_server OtsServer HEADLESS)
else ()
    add_executable(ots_server tools/Server.cpp ${OTS_WIN_RESOURCES})
    target_link_libraries(ots_server PRIVATE ots_net)
endif ()
target_link_libraries(ots_game PRIVATE ots_net)

# Radio: procedures, phrase composition, rule-based Korean NLP (content/radio, content/nlp)
add_library(ots_radio STATIC src/voice/NLP.cpp src/voice/TTS.cpp src/radio/Radio.cpp)
target_link_libraries(ots_radio PUBLIC ots_core ${CMAKE_DL_LIBS})
target_include_directories(ots_radio SYSTEM PRIVATE third_party) # sherpa-onnx C API (loaded at run time)
target_compile_definitions(ots_radio PUBLIC OTS_CONTENT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/content")
target_compile_options(ots_radio PRIVATE ${OTS_WARNINGS})
target_link_libraries(ots_game PRIVATE ots_radio)

include(cmake/Voice.cmake)
add_library(ots_stt STATIC src/voice/STT.cpp)
target_link_libraries(ots_stt PUBLIC ots_core ${CMAKE_DL_LIBS})
target_include_directories(ots_stt SYSTEM PRIVATE $<TARGET_PROPERTY:whisper,INTERFACE_INCLUDE_DIRECTORIES>)
add_dependencies(ots_stt whisper)
target_compile_definitions(ots_stt PRIVATE OTS_WHISPER_LIB="$<TARGET_FILE:whisper>")
target_compile_definitions(ots_stt PRIVATE OTS_CONTENT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/content")
target_compile_options(ots_stt PRIVATE ${OTS_WARNINGS})
if (NOT TARGET OpenAL::OpenAL)
    find_package(OpenAL REQUIRED) # imported in engine/ (directory scope): look it up here too
endif ()
target_link_libraries(ots_game PRIVATE ots_stt OpenAL::OpenAL)
target_compile_options(ots_game PRIVATE ${OTS_WARNINGS})

# Windows: the manifest makes UTF-8 the process code page, so the UTF-8 std::string paths used
# everywhere (Korean / Japanese file names) reach the file system intact.
set(OTS_WIN_RESOURCES)
if (WIN32)
    if (MSVC)
        set(OTS_WIN_RESOURCES src/platform/windows/openTrainSim.manifest)
    else ()
        set(OTS_WIN_RESOURCES src/platform/windows/openTrainSim.rc)
    endif ()
endif ()

if (OTS_RUNTIME)
    # the game as an application module (libOpenTrainSim.so / OpenTrainSim.dll) and openTrainSim as
    # the bootloader that runs it under the PHX runtime (docs/engine-kernel.md 7)
    add_library(OpenTrainSim MODULE src/Main.cpp src/AppModule.cpp)
    target_compile_definitions(OpenTrainSim PRIVATE OTS_APP_MODULE=1)
    target_link_libraries(OpenTrainSim PRIVATE ots_game phx_abi phx_host)
    set_target_properties(OpenTrainSim PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR} RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
                          CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
    phx_engine_executable(OpenTrainSim)
    phx_audio_executable(OpenTrainSim)
    phx_boot_executable(openTrainSim OpenTrainSim)
else ()
    add_executable(openTrainSim src/Main.cpp ${OTS_WIN_RESOURCES})
    target_link_libraries(openTrainSim PRIVATE ots_game)
    phx_engine_executable(openTrainSim)
    if (MINGW)
        target_link_options(openTrainSim PRIVATE -static) # no libstdc++ / libc++ / winpthread DLLs to ship
    endif ()
    phx_audio_executable(openTrainSim)
endif ()

file(GLOB OTS_SHADERS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.vert ${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.frag ${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.comp)
phx_add_shaders(ots_shaders SOURCES ${OTS_SHADERS} INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/shaders
                DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/Common.glsl ${CMAKE_CURRENT_SOURCE_DIR}/shaders/MeshBody.glsl
                        ${CMAKE_CURRENT_SOURCE_DIR}/shaders/Sky.glsl)
add_dependencies(openTrainSim ots_shaders)

# Headless route / train / object checker: parses everything and prints statistics.
add_executable(ots_check tools/Check.cpp tools/CheckWorld.cpp ${OTS_WIN_RESOURCES})
target_link_libraries(ots_check PRIVATE ots_core ots_net ots_radio ots_stt)
if (MINGW)
    target_link_options(ots_check PRIVATE -static)
endif ()

# Browser route editor (docs/route-format.md "브라우저 편집기").
add_executable(ots_editor tools/Editor.cpp)
target_link_libraries(ots_editor PRIVATE ots_core ots_net)
# the world (facility / section) editor: its page is tools/WorldEditorPage.inc
add_executable(ots_world_editor tools/WorldEditor.cpp)
target_link_libraries(ots_world_editor PRIVATE ots_core ots_net)
if (MINGW)
    target_link_options(ots_editor PRIVATE -static)
endif ()

# Surveyed line → detailed railway-world package (docs/world-export.md).
add_executable(ots_world_export tools/WorldExport.cpp)
target_link_libraries(ots_world_export PRIVATE ots_core)
if (MINGW)
    target_link_options(ots_world_export PRIVATE -static)
endif ()

# GIS survey: OpenStreetMap track centre lines + DEM → native route and terrain files (docs/survey.md).
add_executable(ots_survey tools/Survey.cpp)
target_link_libraries(ots_survey PRIVATE ots_core)
if (MINGW)
    target_link_options(ots_survey PRIVATE -static)
endif ()

# OpenStreetMap extract → macroscopic railway package (docs/osm-import.md).
add_executable(ots_osm_import tools/OSMImport.cpp)
target_link_libraries(ots_osm_import PRIVATE ots_core)
if (MINGW)
    target_link_options(ots_osm_import PRIVATE -static)
endif ()

# .NET train plugins (openBVE OpenBveApi.Runtime.IRuntime, e.g. ATS / ATC / ATP) run in a host
# process: Mono on Linux, the .NET Framework on Windows. Needs a C# compiler (mono's mcs, or csc
# from the .NET Framework / Visual Studio) and openBVE's OpenBveApi.dll (from an openBVE build or
# installation).
if (CMAKE_HOST_WIN32) # the compiler runs on the build machine (a cross build from Linux uses mcs)
    file(TO_CMAKE_PATH "$ENV{USERPROFILE}/OpenBVE/bin_release" OTS_OPENBVE_DEFAULT)
    file(TO_CMAKE_PATH "$ENV{WINDIR}/Microsoft.NET/Framework64/v4.0.30319" OTS_NETFX_DIR)
    find_program(OTS_MCS NAMES csc mcs HINTS ${OTS_NETFX_DIR})
else ()
    set(OTS_OPENBVE_DEFAULT "$ENV{HOME}/OpenBVE/bin_release")
    find_program(OTS_MCS NAMES mcs csc)
endif ()
set(OTS_OPENBVE_DIR "${OTS_OPENBVE_DEFAULT}" CACHE PATH "openBVE binaries (OpenBveApi.dll) for the plugin host")
if (OTS_MCS AND EXISTS "${OTS_OPENBVE_DIR}/OpenBveApi.dll")
    set(PH_OUT ${CMAKE_BINARY_DIR}/PluginHost.exe)
    add_custom_command(OUTPUT ${PH_OUT} ${CMAKE_BINARY_DIR}/OpenBveApi.dll
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${OTS_OPENBVE_DIR}/OpenBveApi.dll ${CMAKE_BINARY_DIR}/OpenBveApi.dll
        COMMAND ${OTS_MCS} -nologo -target:exe -optimize+ -out:${PH_OUT} -r:${CMAKE_BINARY_DIR}/OpenBveApi.dll
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/PluginHost/PluginHost.cs
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/PluginHost/PluginHost.cs
        COMMENT "C# PluginHost.exe (train plugins)" VERBATIM)
    add_custom_target(ots_plugin_host ALL DEPENDS ${PH_OUT})
    add_dependencies(openTrainSim ots_plugin_host)
else ()
    message(WARNING "Train plugins disabled: need a C# compiler (mcs / csc) and ${OTS_OPENBVE_DIR}/OpenBveApi.dll (set OTS_OPENBVE_DIR)")
endif ()

# ---------------------------------------------------------------- unit tests (GPU-free; ctest --test-dir build)
if (OTS_BUILD_TESTS)
    add_executable(ots_mesh_streaming_tests EXCLUDE_FROM_ALL tests/MeshStreamingTests.cpp)
    target_link_libraries(ots_mesh_streaming_tests PRIVATE ots_game)
    add_executable(ots_tile_coverage_tests tests/TileCoverageTests.cpp)
    target_include_directories(ots_tile_coverage_tests PRIVATE src)
    add_test(NAME tile_coverage COMMAND ots_tile_coverage_tests)
    add_executable(ots_thread_pool_tests tests/ThreadPoolTests.cpp)
    target_link_libraries(ots_thread_pool_tests PRIVATE ots_core)
    target_compile_options(ots_thread_pool_tests PRIVATE ${OTS_WARNINGS})
    add_test(NAME thread_pool COMMAND ots_thread_pool_tests)
    add_executable(ots_rail_noise_tests tests/RailNoiseTests.cpp)
    target_link_libraries(ots_rail_noise_tests PRIVATE ots_core)
    target_compile_options(ots_rail_noise_tests PRIVATE ${OTS_WARNINGS})
    add_test(NAME rail_noise COMMAND ots_rail_noise_tests)
    add_executable(ots_asset_pack_tests tests/AssetPackTests.cpp)
    target_link_libraries(ots_asset_pack_tests PRIVATE ots_core)
    target_compile_options(ots_asset_pack_tests PRIVATE ${OTS_WARNINGS})
    add_test(NAME asset_pack COMMAND ots_asset_pack_tests)
    # the same contract on the runtime kernel's scheduler (the pool as a module under phxboot)
    phx_runtime_library(ots_thread_pool_test_app MODULE tests/ThreadPoolTests.cpp)
    target_link_libraries(ots_thread_pool_test_app PRIVATE ots_core)
    target_compile_definitions(ots_thread_pool_test_app PRIVATE OTS_TEST_MODULE=1)
    add_dependencies(ots_thread_pool_test_app phxboot)
    add_test(NAME thread_pool_kernel_1 COMMAND phxboot --phx-app ots_thread_pool_test_app --phx-workers 1)
    add_test(NAME thread_pool_kernel_2 COMMAND phxboot --phx-app ots_thread_pool_test_app --phx-workers 2)
endif ()

# phxctl: looks into running PHX runtimes (docs/engine-kernel.md 6.9)
add_executable(phxctl tools/Phxctl.cpp)
target_link_libraries(phxctl PRIVATE ots_core phx_host)
target_compile_options(phxctl PRIVATE ${OTS_WARNINGS})
if (OTS_BUILD_TESTS AND NOT WIN32)
    add_test(NAME diagnostics COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/Diagnostics.sh ${CMAKE_BINARY_DIR})
endif ()

# the PHX heap as every program's malloc (engine/CMakeLists.txt "the general-purpose heap")
phx_link_heap(${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/engine)
