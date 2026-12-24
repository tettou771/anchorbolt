# Shared CMake for both TrussC projects in this repository, included by
# venue/local.cmake (anchorbolt) and server/local.cmake (anchorbolt-server).
# Runs inside trussc_app(), after the app target ${PROJECT_NAME} exists. Adds:
#   - the shared sources in common/ (the repository root is an include root,
#     so they are included as "common/X.h"),
#   - the console subsystem on Windows,
#   - the E2E crypto libraries (TF-PSA-Crypto, Monocypher, mlkem-native,
#     mldsa-native), statically linked with their symbols kept out of the
#     dynamic symbol table.

get_filename_component(AB_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# The binary name (anchorbolt / anchorbolt-server), from the including
# local.cmake. trussc_app() applies TC_OUTPUT_NAME itself only from TrussC
# v0.9.1 on (and then records it for trusscli run / dist); an older core
# would name the binary after the folder (bin/venue, bin/server). Setting it
# here as well gives the right file name on either; on a newer core both set
# the same value.
if(NOT "${TC_OUTPUT_NAME}" STREQUAL "")
    set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME "${TC_OUTPUT_NAME}")
endif()

file(GLOB AB_COMMON_SOURCES CONFIGURE_DEPENDS "${AB_ROOT}/common/*.cpp")
target_sources(${PROJECT_NAME} PRIVATE ${AB_COMMON_SOURCES})
target_include_directories(${PROJECT_NAME} PRIVATE "${AB_ROOT}")

# anchorbolt is a console tool, not a GUI app. TrussC.h forces the Windows GUI
# subsystem (/subsystem:windows) in Release so a double-clicked app doesn't flash
# a console — but for a console tool that detaches it from its launcher: no
# stdout in cmd, `anchorbolt start` returns to the prompt immediately (as if run
# via `start`), and closing the console window sends no CTRL_CLOSE, so the
# supervisor never stops and keeps restarting the app in the background.
# TRUSSC_SHOW_CONSOLE keeps the console subsystem, exactly like trusscli's own
# build. No effect on macOS/Linux.
if(WIN32)
    target_compile_definitions(${PROJECT_NAME} PRIVATE TRUSSC_SHOW_CONSOLE)
    target_link_libraries(${PROJECT_NAME} PRIVATE bcrypt)
endif()

# --- E2E crypto (docs/ARCHITECTURE.md, "E2E encryption") ----------------------
# TF-PSA-Crypto 1.1 LTS (the crypto half of Mbed TLS 4.1, Apache-2.0): SHA-256,
# HMAC, AES-GCM and the OS-seeded RNG through the PSA Crypto API. Monocypher
# 4.0.3 (BSD-2 / CC0, vendored in third_party/monocypher): X25519, Ed25519 and
# SHA-512. mlkem-native 2.1.0 (commit 4d69d6b0358e678e3a694ea1bb8404a41770f68e)
# and mldsa-native 2.1.0 (commit c9999d77599a9f0f0281ad745ad59a83f177b22c), both
# Apache-2.0 OR ISC OR MIT, vendored unchanged in third_party/ without their
# assembly backends (src/native, src/fips202/native): ML-KEM-768, SHA-3, ML-DSA-44.
# All are static and hidden: the Linux process also loads the system
# libmbedcrypto.so (Mbed TLS 2.28, via ffmpeg -> librist) and libsodium, whose
# psa_* / crypto_* names must never bind to ours or ours to theirs. Never link
# TrussC's tcxTls (all of Mbed TLS) into either binary as well: two PSA cores would
# define every psa_* twice.
include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
FetchContent_Declare(tfpsacrypto
    URL https://github.com/Mbed-TLS/TF-PSA-Crypto/releases/download/tf-psa-crypto-1.1.2/tf-psa-crypto-1.1.2.tar.bz2
    URL_HASH SHA256=799764c15cebd0d8cc161c71f9601009b2992f471828739fb4d72573b87f8298
)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(TF_PSA_CRYPTO_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(USE_SHARED_TF_PSA_CRYPTO_LIBRARY OFF CACHE BOOL "" FORCE)
set(DISABLE_PACKAGE_CONFIG_AND_INSTALL ON CACHE BOOL "" FORCE)
# Only the algorithms the E2E core uses (see the file).
set(TF_PSA_CRYPTO_USER_CONFIG_FILE
    "${AB_ROOT}/third_party/tf-psa-crypto/anchorbolt_crypto_config.h"
    CACHE FILEPATH "TF-PSA-Crypto user config" FORCE)
# Applies to the targets created below only (this file runs inside
# trussc_app(), from local.cmake, after the app target exists).
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
if(EXISTS "${TRUSSC_DIR}/cmake/tc_fetch_quiet.cmake")
    include("${TRUSSC_DIR}/cmake/tc_fetch_quiet.cmake")
    tc_fetch_quiet(tfpsacrypto)
else()
    FetchContent_MakeAvailable(tfpsacrypto)
endif()

add_library(ab_monocypher STATIC
    "${AB_ROOT}/third_party/monocypher/monocypher.c"
    "${AB_ROOT}/third_party/monocypher/monocypher-ed25519.c")
target_include_directories(ab_monocypher PUBLIC "${AB_ROOT}/third_party/monocypher")
# The two PQ libraries, each compiled as one C file behind the few functions of
# common/pqc/pqc.h.
add_library(ab_pqc STATIC
    "${AB_ROOT}/common/pqc/mlkem768.c"
    "${AB_ROOT}/common/pqc/mldsa44.c")
target_include_directories(ab_pqc PRIVATE
    "${AB_ROOT}/third_party/mlkem-native"
    "${AB_ROOT}/third_party/mldsa-native")
unset(CMAKE_C_VISIBILITY_PRESET)
unset(CMAKE_CXX_VISIBILITY_PRESET)
unset(CMAKE_VISIBILITY_INLINES_HIDDEN)

target_link_libraries(${PROJECT_NAME} PRIVATE tfpsacrypto ab_monocypher ab_pqc)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT _TC_HOT_RELOAD)
    # Keep every symbol from a static archive out of the dynamic symbol table.
    # (A hot-reload build exports the TrussC archive to its guest on purpose,
    # so there only the crypto archives are named.)
    target_link_options(${PROJECT_NAME} PRIVATE "LINKER:--exclude-libs,ALL")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(${PROJECT_NAME} PRIVATE
        "LINKER:--exclude-libs,libtfpsacrypto.a:libab_monocypher.a:libab_pqc.a")
endif()
