cmake_minimum_required(VERSION 3.18)
project(ChrysalisDaemon LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(DEVKITPRO "/opt/devkitpro" CACHE PATH "devkitPro root")

set(THIRD_PARTY_ROOT  "${CMAKE_CURRENT_SOURCE_DIR}/../third_party")
set(APP_ROOT          "${CMAKE_CURRENT_SOURCE_DIR}/../app")
set(COMMON_INCLUDE    "${THIRD_PARTY_ROOT}/common/include")
set(STRATOSPHERE_ROOT "${THIRD_PARTY_ROOT}/Atmosphere-libs/libstratosphere")
set(VAPOURS_ROOT      "${THIRD_PARTY_ROOT}/Atmosphere-libs/libvapours")

add_executable(chrysalis-daemon
    src/app_manager.cpp
    src/ecs.cpp
    src/library_applet_runner.cpp
    src/main.cpp
)

target_compile_definitions(chrysalis-daemon PRIVATE
    __SWITCH__
    CHRYSALIS_QLAUNCH=1
    ATMOSPHERE
    ATMOSPHERE_IS_STRATOSPHERE
    ATMOSPHERE_OS_HORIZON
    ATMOSPHERE_BOARD_NINTENDO_NX
    ATMOSPHERE_ARCH_ARM64
    ATMOSPHERE_ARCH_ARM_V8A
    _GNU_SOURCE
)

# Strict include priority:
# 1. daemon/include (isolated ChrysalisNX FileLog path)
# 2. app/source/discord_stack (ChrysalisNX tls_roots.hpp)
# 3. app/third_party (nlohmann/json.hpp for presence.hpp)
# 4. third_party/common/include (smi_protocol, ns_ext, control_cache, pctl_honor, sd_commit, hekate_rtc)
# 5. libstratosphere & libvapours
target_include_directories(chrysalis-daemon PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${APP_ROOT}/source/discord_stack
    ${APP_ROOT}/third_party
    ${COMMON_INCLUDE}
    ${STRATOSPHERE_ROOT}/include
    ${VAPOURS_ROOT}/include
    ${DEVKITPRO}/libnx/include
    ${DEVKITPRO}/portlibs/switch/include
)

target_compile_options(chrysalis-daemon PRIVATE
    -O2 -ffast-math -ffunction-sections -fdata-sections
    -fno-rtti -fexceptions -std=gnu++23
    -Wno-unused-parameter -Wno-missing-field-initializers -Wno-deprecated-declarations
)

target_link_directories(chrysalis-daemon PRIVATE
    ${STRATOSPHERE_ROOT}/lib/nintendo_nx_arm64_armv8a/release
    ${DEVKITPRO}/libnx/lib
    ${DEVKITPRO}/portlibs/switch/lib
)

target_link_options(chrysalis-daemon PRIVATE -Wl,--gc-sections)

target_link_libraries(chrysalis-daemon PRIVATE
    -Wl,--start-group
    stratosphere
    curl
    mbedtls
    mbedx509
    mbedcrypto
    z
    nx
    m
    -Wl,--end-group
)

set(EXEFS_DIR "${CMAKE_CURRENT_BINARY_DIR}/exefs")
set(MAIN_NSO  "${EXEFS_DIR}/main")
set(MAIN_NPDM "${EXEFS_DIR}/main.npdm")
set(EXEFS_NSP "${CMAKE_CURRENT_BINARY_DIR}/exefs.nsp")

add_custom_command(
    OUTPUT ${MAIN_NSO}
    DEPENDS chrysalis-daemon
    COMMAND ${CMAKE_COMMAND} -E make_directory ${EXEFS_DIR}
    COMMAND ${DEVKITPRO}/tools/bin/elf2nso $<TARGET_FILE:chrysalis-daemon> ${MAIN_NSO}
    COMMENT "Generating chrysalis-daemon ExeFS main (NSO)"
)

add_custom_command(
    OUTPUT ${MAIN_NPDM}
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/daemon.json
    COMMAND ${CMAKE_COMMAND} -E make_directory ${EXEFS_DIR}
    COMMAND ${DEVKITPRO}/tools/bin/npdmtool ${CMAKE_CURRENT_SOURCE_DIR}/daemon.json ${MAIN_NPDM}
    COMMENT "Generating chrysalis-daemon ExeFS main.npdm"
)

add_custom_command(
    OUTPUT ${EXEFS_NSP}
    DEPENDS ${MAIN_NSO} ${MAIN_NPDM}
    COMMAND ${DEVKITPRO}/tools/bin/build_pfs0 ${EXEFS_DIR} ${EXEFS_NSP}
    COMMENT "Packaging chrysalis-daemon exefs.nsp (0100000000001000)"
)

add_custom_target(daemon_nsp ALL DEPENDS ${EXEFS_NSP})
