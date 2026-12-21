cmake_minimum_required(VERSION 3.28)
# Phx engine: Vulkan 1.3 core (context, swapchain, bindless, jobs, window), post-processing
# (DLSS SR/DLAA/FG + Reflex, TAA, FSR 1, SSAA, FXAA, bloom) and a retained-mode UI library.
# Use it from a game with add_subdirectory(engine) (or FetchContent), then
#   add_executable(MyGame ...)  phx_engine_executable(MyGame)
#   phx_add_shaders(my_shaders SOURCES ... INCLUDE_DIRS ...)
project(PhxEngine LANGUAGES C CXX)

if (PROJECT_IS_TOP_LEVEL)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
endif ()

option(PHX_BUILD_TESTS "Build unit tests" ${PROJECT_IS_TOP_LEVEL})
option(PHX_BUILD_EXAMPLES "Build the engine examples (engine/examples)" ON)
option(PHX_DLSS "NVIDIA DLSS Super Resolution / DLAA / Frame Generation via NGX" ON)

set(PHX_ENGINE_SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders" CACHE INTERNAL "Engine GLSL include root")
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/PhxShaders.cmake)

# ---------------------------------------------------------------- dependencies
include(FetchContent)

# Only the Vulkan headers are needed: volk loads the loader (vulkan-1.dll / libvulkan.so.1) at run
# time. Taken from the Vulkan SDK / system, else fetched (e.g. cross builds).
find_package(Vulkan QUIET GLOBAL)
if (NOT TARGET Vulkan::Headers)
    FetchContent_Declare(vulkan-headers URL https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.4.304.tar.gz)
    FetchContent_MakeAvailable(vulkan-headers)
    set(VULKAN_HEADERS_INSTALL_DIR ${vulkan-headers_SOURCE_DIR} CACHE PATH "Vulkan headers for volk" FORCE)
endif ()
find_package(Threads REQUIRED GLOBAL)
find_package(glm QUIET GLOBAL)
if (NOT glm_FOUND AND NOT TARGET glm::glm)   # e.g. Windows without vcpkg: header-only, fetched
    FetchContent_Declare(glm URL https://github.com/g-truc/glm/archive/refs/tags/1.0.3.tar.gz)
    set(GLM_BUILD_LIBRARY OFF CACHE BOOL "" FORCE)
    set(GLM_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(GLM_BUILD_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(glm)
endif ()

find_package(glfw3 3.4 QUIET GLOBAL)
if (NOT glfw3_FOUND AND NOT TARGET glfw)
    FetchContent_Declare(glfw
        URL https://github.com/glfw/glfw/archive/refs/tags/3.4.tar.gz)
    set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(glfw)
endif ()

FetchContent_Declare(volk
    URL https://github.com/zeux/volk/archive/refs/tags/1.4.304.tar.gz)
FetchContent_Declare(vma   # header-only: SOURCE_SUBDIR keeps its CMake project out of our build
    URL https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/archive/refs/tags/v3.3.0.tar.gz
    SOURCE_SUBDIR _none)
set(VOLK_PULL_IN_VULKAN ON CACHE BOOL "" FORCE)
FetchContent_Declare(stb URL https://github.com/nothings/stb/archive/f58f558c120e9b32c217290b80bad1a0729fbb2c.tar.gz SOURCE_SUBDIR _none)
FetchContent_MakeAvailable(volk vma stb)
if (NOT TARGET stb)
    add_library(stb INTERFACE)
    target_include_directories(stb SYSTEM INTERFACE ${stb_SOURCE_DIR})
endif ()
if (NOT TARGET vma)
    add_library(vma INTERFACE)
    target_include_directories(vma SYSTEM INTERFACE ${vma_SOURCE_DIR}/include)
endif ()

# AMD FidelityFX Super Resolution 1 (EASU + RCAS, MIT): two headers shared by C++ (constants)
# and GLSL (shaders); fetched at configure time.
set(PHX_FSR1_DIR ${CMAKE_BINARY_DIR}/_deps/fidelityfx-fsr1-1.0.2)
foreach (f ffx_a.h ffx_fsr1.h)
    if (NOT EXISTS ${PHX_FSR1_DIR}/${f})
        message(STATUS "FidelityFX FSR 1.0.2: downloading ${f}")
        file(DOWNLOAD https://raw.githubusercontent.com/GPUOpen-Effects/FidelityFX-FSR/v1.0.2/ffx-fsr/${f}
             ${PHX_FSR1_DIR}/${f} STATUS st TLS_VERIFY ON)
        list(GET st 0 code)
        if (NOT code EQUAL 0)
            file(REMOVE ${PHX_FSR1_DIR}/${f})
            message(FATAL_ERROR "FidelityFX FSR download failed (${f}): ${st}")
        endif ()
    endif ()
endforeach ()

# NVIDIA DLSS (NGX SDK, "NVIDIA RTX SDKs" licence: LICENSE.txt in the SDK). Linux x86_64 and
# Windows x64 (MSVC); headers, the static NGX loader and the DLSS runtime are fetched at
# configure time.
set(PHX_DLSS_VERSION 310.9.16)
set(PHX_DLSS_AVAILABLE OFF)
set(PHX_RUNTIME_FILES)
set(PHX_DLSS_PLATFORM)
if (PHX_DLSS AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    set(PHX_DLSS_PLATFORM Linux)
    set(PHX_DLSS_LIBS lib/Linux_x86_64/libnvsdk_ngx.a)
    set(PHX_DLSS_RUNTIME lib/Linux_x86_64/rel/libnvidia-ngx-dlss.so.${PHX_DLSS_VERSION}
                         lib/Linux_x86_64/rel/libnvidia-ngx-dlssg.so.${PHX_DLSS_VERSION})
elseif (PHX_DLSS AND WIN32 AND MSVC AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    # nvsdk_ngx_d: dynamic CRT (/MD); _dbg: debug CRT (/MDd)
    set(PHX_DLSS_PLATFORM Windows)
    set(PHX_DLSS_LIBS lib/Windows_x86_64/x64/nvsdk_ngx_d.lib lib/Windows_x86_64/x64/nvsdk_ngx_d_dbg.lib)
    set(PHX_DLSS_RUNTIME lib/Windows_x86_64/rel/nvngx_dlss.dll lib/Windows_x86_64/rel/nvngx_dlssg.dll)
endif ()
if (PHX_DLSS_PLATFORM)
    set(PHX_DLSS_DIR ${CMAKE_BINARY_DIR}/_deps/dlss-sdk-${PHX_DLSS_VERSION})
    set(PHX_DLSS_URL https://raw.githubusercontent.com/NVIDIA/DLSS/v${PHX_DLSS_VERSION})
    set(PHX_DLSS_FILES LICENSE.txt ${PHX_DLSS_LIBS} ${PHX_DLSS_RUNTIME})
    foreach (h nvsdk_ngx.h nvsdk_ngx_defs.h nvsdk_ngx_defs_dlssd.h nvsdk_ngx_defs_dlssg.h nvsdk_ngx_defs_vk.h
               nvsdk_ngx_helpers.h nvsdk_ngx_helpers_vk.h nvsdk_ngx_helpers_dlssd.h nvsdk_ngx_helpers_dlssd_vk.h
               nvsdk_ngx_helpers_dlssg.h nvsdk_ngx_helpers_dlssg_vk.h nvsdk_ngx_params.h nvsdk_ngx_params_dlssd.h
               nvsdk_ngx_params_dlssg.h nvsdk_ngx_vk.h)
        list(APPEND PHX_DLSS_FILES include/${h})
    endforeach ()
    set(PHX_DLSS_OK ON)
    foreach (f ${PHX_DLSS_FILES})
        if (NOT EXISTS ${PHX_DLSS_DIR}/${f})
            message(STATUS "DLSS SDK ${PHX_DLSS_VERSION}: downloading ${f}")
            file(DOWNLOAD ${PHX_DLSS_URL}/${f} ${PHX_DLSS_DIR}/${f}.part STATUS st TLS_VERIFY ON)
            list(GET st 0 code)
            if (code EQUAL 0)
                file(RENAME ${PHX_DLSS_DIR}/${f}.part ${PHX_DLSS_DIR}/${f})
            else ()
                file(REMOVE ${PHX_DLSS_DIR}/${f}.part)
                message(WARNING "DLSS SDK download failed (${f}): ${st}; building without DLSS")
                set(PHX_DLSS_OK OFF)
                break()
            endif ()
        endif ()
    endforeach ()
    if (PHX_DLSS_OK)
        add_library(phx_ngx STATIC IMPORTED)
        set_target_properties(phx_ngx PROPERTIES INTERFACE_INCLUDE_DIRECTORIES ${PHX_DLSS_DIR}/include)
        if (PHX_DLSS_PLATFORM STREQUAL "Linux")
            set_target_properties(phx_ngx PROPERTIES
                IMPORTED_LOCATION ${PHX_DLSS_DIR}/lib/Linux_x86_64/libnvsdk_ngx.a
                INTERFACE_LINK_LIBRARIES "${CMAKE_DL_LIBS};stdc++")
        else ()
            set_target_properties(phx_ngx PROPERTIES
                IMPORTED_CONFIGURATIONS "DEBUG;RELEASE"
                IMPORTED_LOCATION_RELEASE ${PHX_DLSS_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib
                IMPORTED_LOCATION_DEBUG ${PHX_DLSS_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_d_dbg.lib
                MAP_IMPORTED_CONFIG_RELWITHDEBINFO RELEASE
                MAP_IMPORTED_CONFIG_MINSIZEREL RELEASE)
        endif ()
        # The DLSS runtime ("snippet") is loaded by NGX from the application directory:
        # phx_engine_executable() copies it next to the executable.
        foreach (rt ${PHX_DLSS_RUNTIME})
            list(APPEND PHX_RUNTIME_FILES ${PHX_DLSS_DIR}/${rt})
        endforeach ()
        set(PHX_DLSS_AVAILABLE ON)
    endif ()
endif ()

# Compiler flags: GCC / Clang and MSVC (cl / clang-cl).
if (MSVC)
    # /utf-8: sources and string literals are UTF-8. Implicit narrowing (C4244/4267/4305) is not
    # what -Wall warns about either.
    set(PHX_WARNINGS /W3 /wd4244 /wd4267 /wd4305 /wd4996)
    set(PHX_NO_FIELD_INIT)
    if (PROJECT_IS_TOP_LEVEL) # a game sets these itself, before add_subdirectory(engine)
        add_compile_options(/utf-8 /bigobj /Zc:preprocessor "$<$<COMPILE_LANGUAGE:CXX>:/permissive-;/Zc:__cplusplus;/EHsc>")
    endif ()
else ()
    set(PHX_WARNINGS -Wall -Wextra)
    set(PHX_NO_FIELD_INIT -Wno-missing-field-initializers)
endif ()
if (WIN32 AND PROJECT_IS_TOP_LEVEL)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
endif ()

# ---------------------------------------------------------------- core (logging, PNG, types)
add_library(phx_core STATIC
    phx/core/Log.cpp
    phx/core/PNG.cpp
    phx/core/WAV.cpp)
add_library(phx::core ALIAS phx_core)
target_include_directories(phx_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(phx_core PUBLIC cxx_std_20)
target_compile_options(phx_core PRIVATE ${PHX_WARNINGS})
target_link_libraries(phx_core PUBLIC Threads::Threads) # (the logging thread)

# ---------------------------------------------------------------- jobs (no GPU deps, testable alone)
add_library(phx_jobs STATIC
    phx/jobs/JobSystem.cpp)
add_library(phx::jobs ALIAS phx_jobs)
target_link_libraries(phx_jobs PUBLIC phx_core phx_profile Threads::Threads)
target_compile_options(phx_jobs PRIVATE ${PHX_WARNINGS})

# ---------------------------------------------------------------- runtime (docs/engine-kernel.md)
# The OS-inspired runtime: C ABI headers (phx/abi), the bootloader (phxboot), one OSAL backend per
# host built as a dynamically loaded module (phxosal), and the kernel + Executive as a shared
# library (phxkernel). They all land next to the executables (PHX_RUNTIME_DIR), where phxboot
# looks for them.
set(PHX_RUNTIME_DIR ${CMAKE_BINARY_DIR} CACHE PATH "Where phxboot, phxosal, phxkernel and modules are built")
# code that goes into shared libraries
set_target_properties(phx_core phx_jobs PROPERTIES POSITION_INDEPENDENT_CODE ON)
add_library(phx_abi INTERFACE)
add_library(phx::abi ALIAS phx_abi)
target_include_directories(phx_abi INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
# phx_runtime_library(<target> SHARED|MODULE sources...): a runtime binary with hidden symbols
# (only PHX_EXPORT is visible), placed in PHX_RUNTIME_DIR.
function(phx_runtime_library name kind)
    add_library(${name} ${kind} ${ARGN})
    target_link_libraries(${name} PRIVATE phx_abi)
    set_target_properties(${name} PROPERTIES CXX_VISIBILITY_PRESET hidden C_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
                          LIBRARY_OUTPUT_DIRECTORY ${PHX_RUNTIME_DIR} RUNTIME_OUTPUT_DIRECTORY ${PHX_RUNTIME_DIR})
    target_compile_options(${name} PRIVATE ${PHX_WARNINGS})
endfunction()
# the OSAL's virtual memory as plain functions (mmap / VirtualAlloc): the OSAL backends' ABI table
# points at them, and the heap uses them before any OSAL module is loaded. Optimised in every
# build type (it sits under every allocation).
add_library(phx_osal_vm STATIC phx/osal/VirtualMemory.cpp phx/osal/SecureRandom.cpp)
if (WIN32)
    target_link_libraries(phx_osal_vm PUBLIC bcrypt)
endif ()
target_include_directories(phx_osal_vm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(phx_osal_vm PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(phx_osal_vm PRIVATE ${PHX_WARNINGS} $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-O2>)
if (WIN32)
    phx_runtime_library(phxosal MODULE phx/osal/Windows.cpp)
    target_link_libraries(phxosal PRIVATE ws2_32)
elseif (APPLE)
    phx_runtime_library(phxosal MODULE phx/osal/Darwin.cpp)
else ()
    phx_runtime_library(phxosal MODULE phx/osal/Linux.cpp)
    target_link_libraries(phxosal PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
endif ()
set_target_properties(phxosal PROPERTIES OUTPUT_NAME phxosal)
target_link_libraries(phxosal PRIVATE phx_osal_vm)
# ---------------------------------------------------------------- the general-purpose heap
# (docs/engine-kernel.md "범용 힙"): PHX_HEAP=phx builds phxheap, a shared library every program
# links; on Linux (glibc) it is the process's malloc. system: the C library's malloc. Sanitizer
# builds keep the system's (the sanitizer must see every allocation).
if (CMAKE_CXX_FLAGS MATCHES "sanitize" OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(PHX_HEAP_DEFAULT system)
else ()
    set(PHX_HEAP_DEFAULT phx)
endif ()
set(PHX_HEAP ${PHX_HEAP_DEFAULT} CACHE STRING "General-purpose heap: phx (the PHX heap as malloc) or system")
set_property(CACHE PHX_HEAP PROPERTY STRINGS phx system)
add_library(phxheap SHARED phx/memory/Heap.cpp phx/memory/HeapMalloc.cpp phx/memory/Pool.cpp)
target_include_directories(phxheap PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(phxheap PRIVATE phx_osal_vm Threads::Threads ${CMAKE_DL_LIBS})
set_target_properties(phxheap PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
                      LIBRARY_OUTPUT_DIRECTORY ${PHX_RUNTIME_DIR} RUNTIME_OUTPUT_DIRECTORY ${PHX_RUNTIME_DIR})
target_compile_options(phxheap PRIVATE ${PHX_WARNINGS} $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-O2 -fno-exceptions -fno-omit-frame-pointer>)
# Release builds lock the heap's security policy: PHX_HEAP=system and PHX_HEAP_HARDEN below the
# default are ignored there (development and benchmark builds keep both switches).
# (a benchmark build turns it off on purpose: -DPHX_HEAP_POLICY_LOCKED=OFF)
if (CMAKE_BUILD_TYPE MATCHES "^(Release|MinSizeRel)$")
    set(PHX_HEAP_POLICY_LOCKED_DEFAULT ON)
else ()
    set(PHX_HEAP_POLICY_LOCKED_DEFAULT OFF)
endif ()
option(PHX_HEAP_POLICY_LOCKED "Ignore environment switches that weaken the heap (default on in Release)" ${PHX_HEAP_POLICY_LOCKED_DEFAULT})
if (PHX_HEAP_POLICY_LOCKED)
    target_compile_definitions(phxheap PRIVATE PHX_HEAP_POLICY_LOCKED=1)
endif ()
if (PHX_HEAP STREQUAL "phx" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(phxheap PRIVATE PHX_HEAP_REPLACE_MALLOC=1)
endif ()
# Windows: operator new / delete of a module through the heap (HeapNew.cpp; the CRT's malloc is
# per module and not replaced): an object library each program and DLL links (phx_link_heap)
if (WIN32)
    add_library(phx_heap_new OBJECT phx/memory/HeapNew.cpp)
    target_link_libraries(phx_heap_new PUBLIC phxheap)
endif ()
# phx_link_heap(<directory>...): every executable defined in those directories links phxheap (Linux:
# the programs bind malloc to it; Windows: programs and DLLs also take phx_heap_new); called at the
# end of the top-level CMakeLists, once all are made.
function(phx_link_heap)
    if (NOT PHX_HEAP STREQUAL "phx")
        return()
    endif ()
    foreach (dir IN LISTS ARGN)
        get_property(targets DIRECTORY ${dir} PROPERTY BUILDSYSTEM_TARGETS)
        foreach (t IN LISTS targets)
            get_target_property(type ${t} TYPE)
            if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND type STREQUAL "EXECUTABLE")
                target_link_libraries(${t} PRIVATE phxheap)
            elseif (WIN32 AND (type STREQUAL "EXECUTABLE" OR type STREQUAL "SHARED_LIBRARY" OR type STREQUAL "MODULE_LIBRARY") AND NOT t STREQUAL "phxheap")
                target_link_libraries(${t} PRIVATE phx_heap_new)
            endif ()
        endforeach ()
    endforeach ()
endfunction()
# the unified profiler (docs/engine-kernel.md "프로파일러"); PHX_PROFILE OFF compiles the macros away
option(PHX_PROFILE "Compile the profiler's instrumentation in" ON)
add_library(phx_profile STATIC phx/profile/Profiler.cpp)
add_library(phx::profile ALIAS phx_profile)
target_link_libraries(phx_profile PUBLIC phx_abi phx_core Threads::Threads)
target_compile_definitions(phx_profile PUBLIC PHX_PROFILE_ENABLED=$<BOOL:${PHX_PROFILE}>)
set_target_properties(phx_profile PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(phx_profile PRIVATE ${PHX_WARNINGS})
# the kernel's execution core (scheduler, thread registry): a static library that goes into
# phxkernel, and — until applications run as modules (docs/engine-kernel.md 8 "6") — into
# programs that host it in-process
add_library(phx_kernel_exec STATIC
    phx/kernel/Scheduler.cpp
    phx/kernel/ThreadManager.cpp
    phx/kernel/Ipc.cpp
    phx/kernel/Memory.cpp
    phx/kernel/Gc.cpp
    phx/executive/ObjectManager.cpp
    phx/executive/ServiceManager.cpp
    phx/executive/ResourceManager.cpp)
add_library(phx::kernel_exec ALIAS phx_kernel_exec)
target_link_libraries(phx_kernel_exec PUBLIC phx_jobs phx_abi phx_profile phxheap)
set_target_properties(phx_kernel_exec PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(phx_kernel_exec PRIVATE ${PHX_WARNINGS})
# the OSAL backend linked into a program (phx/host falls back to it outside the runtime), and the
# host accessor every engine and application layer uses to reach the OS
if (WIN32)
    add_library(phx_osal_static STATIC phx/osal/Windows.cpp)
    target_link_libraries(phx_osal_static PRIVATE ws2_32)
elseif (APPLE)
    add_library(phx_osal_static STATIC phx/osal/Darwin.cpp)
else ()
    add_library(phx_osal_static STATIC phx/osal/Linux.cpp)
    target_link_libraries(phx_osal_static PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
endif ()
target_compile_definitions(phx_osal_static PRIVATE PHX_OSAL_STATIC=1)
target_link_libraries(phx_osal_static PUBLIC phx_abi PRIVATE glfw phx_osal_vm)
set_target_properties(phx_osal_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
add_library(phx_host STATIC phx/host/Host.cpp)
add_library(phx::host ALIAS phx_host)
target_link_libraries(phx_host PUBLIC phx_abi phx_profile PRIVATE phx_osal_static)
set_target_properties(phx_host PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(phx_host PRIVATE ${PHX_WARNINGS})
# the dynamic backend offers windows only if GLFW is one shared library for the whole process
get_target_property(PHX_GLFW_TYPE glfw TYPE)
if (PHX_GLFW_TYPE STREQUAL "SHARED_LIBRARY" OR (PHX_GLFW_TYPE STREQUAL "UNKNOWN_LIBRARY" AND NOT WIN32))
    target_compile_definitions(phxosal PRIVATE PHX_OSAL_GLFW_SHARED=1)
    target_link_libraries(phxosal PRIVATE glfw)
endif ()
message(STATUS "phx: GLFW is ${PHX_GLFW_TYPE}")
phx_runtime_library(phxkernel SHARED
    phx/kernel/Kernel.cpp
    phx/kernel/ExecApi.cpp
    phx/kernel/IpcApi.cpp
    phx/kernel/Diagnostics.cpp
    phx/kernel/DiagnosticsApi.cpp
    phx/kernel/MemoryApi.cpp
    phx/executive/ModuleManager.cpp
    phx/executive/ExecutiveApi.cpp)
target_link_libraries(phxkernel PRIVATE phx_core phx_kernel_exec)
target_link_libraries(phxkernel PRIVATE phxheap) # (the mem thread maintains it, diagnostics read it)
add_executable(phxboot phx/boot/Bootloader.cpp)
target_link_libraries(phxboot PRIVATE phx_abi ${CMAKE_DL_LIBS})
set_target_properties(phxboot PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PHX_RUNTIME_DIR})
target_compile_options(phxboot PRIVATE ${PHX_WARNINGS})
add_dependencies(phxboot phxosal phxkernel)
# A bootloader that runs that application without --phx-app (e.g. the game's own executable).
# phx_boot_executable(<name> <application module> [HEADLESS]): HEADLESS boots without window,
# graphics or audio services (as --phx-headless).
function(phx_boot_executable name app)
    add_executable(${name} ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/phx/boot/Bootloader.cpp)
    target_link_libraries(${name} PRIVATE phx_abi ${CMAKE_DL_LIBS})
    target_compile_definitions(${name} PRIVATE PHX_BOOT_DEFAULT_APP="${app}")
    if ("HEADLESS" IN_LIST ARGN)
        target_compile_definitions(${name} PRIVATE PHX_BOOT_DEFAULT_FLAGS=PHX_BOOT_HEADLESS)
    endif ()
    set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PHX_RUNTIME_DIR})
    add_dependencies(${name} phxosal phxkernel ${app})
endfunction()

# ---------------------------------------------------------------- UI (retained widgets → quads; GPU-free)
add_library(phx_ui STATIC
    phx/ui/Font.cpp
    phx/ui/Layout.cpp
    phx/ui/Painter.cpp
    phx/ui/Widgets.cpp
    phx/ui/UI.cpp
    phx/ui/Compositor.cpp)
add_library(phx::ui ALIAS phx_ui)
target_link_libraries(phx_ui PUBLIC phx_core phx_kernel_exec phx_profile stb)
target_compile_options(phx_ui PRIVATE ${PHX_WARNINGS})

# ---------------------------------------------------------------- engine (Vulkan, window, post-processing)
add_library(phx_engine STATIC
    phx/gpu/BlockCompress.cpp
    phx/gpu/GPUProfiler.cpp
    phx/gpu/Resources.cpp
    phx/gpu/MemoryLedger.cpp
    phx/gpu/Swapchain.cpp
    phx/gpu/Textures.cpp
    phx/gpu/Upload.cpp
    phx/gpu/RenderGraph.cpp
    phx/gpu/VMAImpl.cpp
    phx/gpu/VulkanContext.cpp
    phx/platform/UIInput.cpp
    phx/platform/UIHost.cpp
    phx/platform/Window.cpp
    phx/render/AntiAliasing.cpp
    phx/render/Bloom.cpp
    phx/render/ShadowCascades.cpp
    phx/render/SSAO.cpp
    phx/render/UIPresenter.cpp
    phx/render/UIRenderer.cpp
    phx/render/Upscaler.cpp)
add_library(phx::engine ALIAS phx_engine)
target_include_directories(phx_engine SYSTEM PRIVATE ${PHX_FSR1_DIR})
target_link_libraries(phx_engine PUBLIC phx_core phx_jobs phx_ui phx_host phx_profile volk vma glfw Vulkan::Headers glm::glm stb)
target_compile_definitions(phx_engine PUBLIC GLFW_INCLUDE_NONE)
target_compile_definitions(phx_engine PRIVATE PHX_SHADER_DIR="${PHX_SHADER_OUTPUT_DIR}")
if (PHX_DLSS_AVAILABLE)
    target_link_libraries(phx_engine PUBLIC phx_ngx)
    target_compile_definitions(phx_engine PUBLIC PHX_HAS_DLSS=1 PHX_DLSS_VERSION="${PHX_DLSS_VERSION}")
endif ()
set_property(TARGET phx_engine PROPERTY PHX_RUNTIME_FILES "${PHX_RUNTIME_FILES}")
# Vulkan structs are initialised as `T x{sType}`; the remaining members are zeroed by design.
target_compile_options(phx_engine PRIVATE ${PHX_WARNINGS} ${PHX_NO_FIELD_INIT})
# Third-party implementation TU: don't hold it to our warning level. Texture compression is
# optimised even in debug builds (GCC / Clang only: MSVC refuses /O2 with /RTC1).
if (MSVC)
    set_source_files_properties(phx/gpu/VMAImpl.cpp PROPERTIES COMPILE_OPTIONS "/w")
else ()
    set_source_files_properties(phx/gpu/VMAImpl.cpp PROPERTIES COMPILE_OPTIONS "-w")
    set_source_files_properties(phx/gpu/Textures.cpp PROPERTIES COMPILE_OPTIONS "$<IF:$<CONFIG:Debug>,-O2,-O3>;-Wno-unused-function")
    set_source_files_properties(phx/gpu/BlockCompress.cpp PROPERTIES COMPILE_OPTIONS "$<IF:$<CONFIG:Debug>,-O2,-O3>")
endif ()

# ---------------------------------------------------------------- audio (OpenAL output, 3D sounds)
# OpenAL Soft (LGPL): the system's, else (Windows) built from source as OpenAL32.dll — kept
# dynamically linked; phx_audio_executable() copies it next to the executable.
find_package(OpenAL QUIET)
if (NOT OpenAL_FOUND AND NOT TARGET OpenAL::OpenAL)
    FetchContent_Declare(openal-soft URL https://github.com/kcat/openal-soft/archive/refs/tags/1.25.2.tar.gz)
    if (MINGW) # the DLL must not need the MinGW C++ runtime DLLs
        set(ALSOFT_STATIC_LIBGCC ON CACHE BOOL "" FORCE)
        set(ALSOFT_STATIC_STDCXX ON CACHE BOOL "" FORCE)
        set(ALSOFT_STATIC_WINPTHREAD ON CACHE BOOL "" FORCE)
    endif ()
    foreach (opt ALSOFT_BACKEND_PIPEWIRE ALSOFT_BACKEND_PULSEAUDIO ALSOFT_BACKEND_ALSA ALSOFT_BACKEND_OSS ALSOFT_BACKEND_JACK
                 ALSOFT_BACKEND_SNDIO ALSOFT_BACKEND_PORTAUDIO ALSOFT_BACKEND_SDL2 ALSOFT_BACKEND_SDL3 ALSOFT_UTILS
                 ALSOFT_EXAMPLES ALSOFT_TESTS ALSOFT_INSTALL ALSOFT_INSTALL_CONFIG ALSOFT_INSTALL_HRTF_DATA
                 ALSOFT_INSTALL_AMBDEC_PRESETS ALSOFT_INSTALL_EXAMPLES ALSOFT_INSTALL_UTILS ALSOFT_UPDATE_BUILD_VERSION)
        set(${opt} OFF CACHE BOOL "" FORCE)
    endforeach ()
    FetchContent_MakeAvailable(openal-soft)
endif ()
add_library(phx_audio STATIC
    phx/audio/AudioSystem.cpp)
add_library(phx::audio ALIAS phx_audio)
target_link_libraries(phx_audio PUBLIC phx_core glm::glm PRIVATE OpenAL::OpenAL)
target_compile_options(phx_audio PRIVATE ${PHX_WARNINGS})

# ---------------------------------------------------------------- engine shaders → <shader dir>/phx/*.spv
file(GLOB PHX_ENGINE_SHADERS CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/phx/*.vert
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/phx/*.frag
    ${CMAKE_CURRENT_SOURCE_DIR}/shaders/phx/*.comp)
phx_add_shaders(phx_engine_shaders PREFIX phx SOURCES ${PHX_ENGINE_SHADERS} INCLUDE_DIRS ${PHX_FSR1_DIR})

# ---------------------------------------------------------------- examples
if (PHX_BUILD_EXAMPLES)
    add_executable(phx_ui_demo examples/UIDemo.cpp)
    phx_engine_executable(phx_ui_demo)
    target_compile_options(phx_ui_demo PRIVATE ${PHX_WARNINGS} ${PHX_NO_FIELD_INIT})
endif ()

# ---------------------------------------------------------------- tests
if (PHX_BUILD_TESTS)
    enable_testing()
    add_executable(phx_job_tests tests/JobSystemTests.cpp)
    target_link_libraries(phx_job_tests PRIVATE phx_jobs)
    add_test(NAME job_system COMMAND phx_job_tests)
    # runtime: ABI layouts (C and C++), the boot protocol end to end
    add_executable(phx_abi_tests_c tests/AbiTests.c)
    target_link_libraries(phx_abi_tests_c PRIVATE phx_abi)
    set_target_properties(phx_abi_tests_c PROPERTIES C_STANDARD 11)
    add_test(NAME abi_c COMMAND phx_abi_tests_c)
    add_executable(phx_abi_tests_cpp tests/AbiTests.cpp)
    target_link_libraries(phx_abi_tests_cpp PRIVATE phx_abi)
    add_test(NAME abi_cpp COMMAND phx_abi_tests_cpp)
    phx_runtime_library(phx_boot_test_app MODULE tests/BootTestApp.cpp)
    foreach (fake major short nosymbol)
        phx_runtime_library(phx_fake_osal_${fake} MODULE tests/FakeOsal.cpp)
    endforeach ()
    target_compile_definitions(phx_fake_osal_major PRIVATE PHX_FAKE_OSAL=1)
    target_compile_definitions(phx_fake_osal_short PRIVATE PHX_FAKE_OSAL=2)
    target_compile_definitions(phx_fake_osal_nosymbol PRIVATE PHX_FAKE_OSAL=3)
    add_executable(phx_boot_tests tests/BootTests.cpp)
    target_link_libraries(phx_boot_tests PRIVATE phx_abi)
    add_dependencies(phx_boot_tests phxboot phx_boot_test_app phx_fake_osal_major phx_fake_osal_short phx_fake_osal_nosymbol)
    add_test(NAME boot COMMAND phx_boot_tests ${PHX_RUNTIME_DIR})
    phx_runtime_library(phx_test_module_a MODULE tests/TestModules.cpp)
    phx_runtime_library(phx_test_module_b MODULE tests/TestModules.cpp)
    target_compile_definitions(phx_test_module_a PRIVATE PHX_TEST_MODULE=1)
    target_compile_definitions(phx_test_module_b PRIVATE PHX_TEST_MODULE=2)
    add_dependencies(phx_boot_tests phx_test_module_a phx_test_module_b)
    add_executable(phx_executive_tests tests/ExecutiveTests.cpp)
    target_link_libraries(phx_executive_tests PRIVATE phx_kernel_exec)
    add_test(NAME executive COMMAND phx_executive_tests)
    add_executable(phx_ipc_tests tests/IpcTests.cpp)
    target_link_libraries(phx_ipc_tests PRIVATE phx_kernel_exec)
    add_test(NAME ipc COMMAND phx_ipc_tests)
    add_executable(phx_memory_tests tests/MemoryTests.cpp)
    target_link_libraries(phx_memory_tests PRIVATE phx_kernel_exec phx_osal_static)
    add_test(NAME memory COMMAND phx_memory_tests)
    add_executable(phx_scheduler_tests tests/SchedulerTests.cpp)
    target_link_libraries(phx_scheduler_tests PRIVATE phx_kernel_exec)
    add_test(NAME scheduler COMMAND phx_scheduler_tests)
    add_executable(phx_profiler_tests tests/ProfilerTests.cpp tests/ProfilerDisabledTU.cpp)
    target_link_libraries(phx_profiler_tests PRIVATE phx_kernel_exec)
    add_test(NAME profiler COMMAND phx_profiler_tests)
    target_link_libraries(phx_profiler_tests PRIVATE phx_osal_static)
    # the opt-in parts: thread CPU time per scope, an event per allocation (with its address)
    add_test(NAME profiler_cpu_alloc COMMAND phx_profiler_tests)
    set_tests_properties(profiler_cpu_alloc PROPERTIES ENVIRONMENT "PHX_PROFILE_CPU=1;PHX_PROFILE_ALLOC=1")
    # the whole boot → run → shutdown path once more with the profiler tracing
    add_test(NAME boot_traced COMMAND phx_boot_tests ${PHX_RUNTIME_DIR})
    set_tests_properties(boot_traced PROPERTIES ENVIRONMENT "PHX_PROFILE=trace")
    add_executable(phx_ui_tests tests/UITests.cpp)
    target_link_libraries(phx_ui_tests PRIVATE phx_ui)
    add_test(NAME ui COMMAND phx_ui_tests)
    add_executable(phx_window_bench tests/WindowBench.cpp) # (a measurement, not a test)
    target_link_libraries(phx_window_bench PRIVATE phx_ui)
    add_executable(phx_window_tests tests/WindowSystemTests.cpp)
    target_link_libraries(phx_window_tests PRIVATE phx_ui)
    add_test(NAME window_system COMMAND phx_window_tests)
    add_executable(phx_heap_tests tests/HeapTests.cpp)
    target_link_libraries(phx_heap_tests PRIVATE phxheap Threads::Threads)
    add_test(NAME heap COMMAND phx_heap_tests)
    add_executable(phx_heap_bench tests/HeapBench.cpp) # (a benchmark, not a test: docs/engine-kernel.md "범용 힙")
    target_link_libraries(phx_heap_bench PRIVATE phxheap Threads::Threads)
    add_executable(phx_allocator_tests tests/AllocatorTests.cpp)
    target_link_libraries(phx_allocator_tests PRIVATE phxheap Threads::Threads)
    add_test(NAME allocators COMMAND phx_allocator_tests)
    add_executable(phx_gpu_heap_tests EXCLUDE_FROM_ALL tests/GPUHeapTests.cpp)
    target_link_libraries(phx_gpu_heap_tests PRIVATE phx_engine)
    add_executable(phx_ui_host_tests tests/UIHostTests.cpp)
    target_link_libraries(phx_ui_host_tests PRIVATE phx_engine)
    add_test(NAME ui_host COMMAND phx_ui_host_tests)
endif ()
