# Multiplayer transport: QUIC (ngtcp2, MIT) over TLS 1.3 with Encrypted Client Hello
# (BoringSSL, ISC / OpenSSL-style). Both are pinned to a commit; no cryptography of our own.
include(FetchContent)

set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
FetchContent_Declare(boringssl
    GIT_REPOSITORY https://boringssl.googlesource.com/boringssl
    GIT_TAG d3bf4795ad5b79d646cddf2fec687da5b9b502db # 0.20261020.0
    GIT_SHALLOW FALSE
    EXCLUDE_FROM_ALL SYSTEM)
FetchContent_MakeAvailable(boringssl)
# Windows x64: BoringSSL's .asm files are NASM. whisper.cpp (cmake/Voice.cmake) later enables the
# plain ASM language, which claims .asm too and stops the generate step, so name the language here.
if (WIN32)
    file(GLOB OTS_BORINGSSL_NASM ${boringssl_SOURCE_DIR}/gen/*/*.asm)
    set_source_files_properties(${OTS_BORINGSSL_NASM} DIRECTORY ${boringssl_SOURCE_DIR} PROPERTIES LANGUAGE ASM_NASM)
endif ()

FetchContent_Declare(ngtcp2
    GIT_REPOSITORY https://github.com/ngtcp2/ngtcp2
    GIT_TAG f9e9ff01ad2c8116bc09de4f644b0028a61486a6 # v1.25.0
    SOURCE_SUBDIR _none) # built below: its own CMake probes the TLS library at configure time
FetchContent_MakeAvailable(ngtcp2)

set(PACKAGE_VERSION 1.25.0)
set(PACKAGE_VERSION_NUM 0x011900)
configure_file(${ngtcp2_SOURCE_DIR}/lib/includes/ngtcp2/version.h.in ${CMAKE_BINARY_DIR}/ngtcp2/include/ngtcp2/version.h @ONLY)
file(GLOB OTS_NGTCP2_SOURCES ${ngtcp2_SOURCE_DIR}/lib/*.c)
add_library(ots_ngtcp2 STATIC ${OTS_NGTCP2_SOURCES} ${ngtcp2_SOURCE_DIR}/crypto/shared.c ${ngtcp2_SOURCE_DIR}/crypto/boringssl/boringssl.c)
target_include_directories(ots_ngtcp2 SYSTEM PUBLIC ${ngtcp2_SOURCE_DIR}/lib/includes ${ngtcp2_SOURCE_DIR}/crypto/includes ${CMAKE_BINARY_DIR}/ngtcp2/include)
target_include_directories(ots_ngtcp2 PRIVATE ${ngtcp2_SOURCE_DIR}/lib ${ngtcp2_SOURCE_DIR}/crypto)
target_compile_definitions(ots_ngtcp2 PUBLIC NGTCP2_STATICLIB PRIVATE BUILDING_NGTCP2)
if (WIN32)
    target_compile_definitions(ots_ngtcp2 PRIVATE WIN32_LEAN_AND_MEAN)
    target_link_libraries(ots_ngtcp2 PUBLIC ws2_32)
else ()
    target_compile_definitions(ots_ngtcp2 PRIVATE HAVE_ARPA_INET_H=1 HAVE_NETINET_IN_H=1 HAVE_UNISTD_H=1 HAVE_ENDIAN_H=1 HAVE_DECL_BE64TOH=1 HAVE_EXPLICIT_BZERO=1)
endif ()
target_compile_options(ots_ngtcp2 PRIVATE -w)
target_link_libraries(ots_ngtcp2 PUBLIC ssl crypto)
