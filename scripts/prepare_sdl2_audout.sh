#!/usr/bin/env bash
# Fetch or build Switch SDL2 2.28.5-3 using the audout backend (zero audren!).
#
# Modern devkitPro switch-sdl2 (2.30+) switched from audout:u to audren:u
# (OpenAudioRenderer). On Horizon OS 20-21+, opening an audren session from a
# QLaunch LibraryApplet while a retail game is suspended (especially right after
# waking from sleep) causes Horizon's audio sysmodule (0100000000000014) to
# abort with fatal 2162-0002 (0x4A2). Using SDL2's audout backend eliminates
# OpenAudioRenderer completely, matching CardsNX's battle-tested audio setup.
set -euo pipefail

SDK="${1:-${DEVKITPRO:-/opt/devkitpro}}"
DEST="${2:?Usage: prepare_sdl2_audout.sh <devkitpro_root> <output_dir>}"

NM="${SDK}/devkitA64/bin/aarch64-none-elf-nm"
ARCHIVE="${DEST}/lib/libSDL2.a"

PKG_NAME="switch-sdl2-2.28.5-3-any.pkg.tar.zst"
PKG_URL="https://wii.leseratte10.de/devkitPro/switch/sdl2/${PKG_NAME}"
PKG_SHA256="b554bde32201f32f93a5be1a6561cf2abb9fd7755e00ebbce8a692b89cf0646e"

SDL_TAR_URL="https://www.libsdl.org/release/SDL2-2.28.5.tar.gz"
SDL_TAR_SHA256="332cb37d0be20cb9541739c61f79bae5a477427d79ae85e352089afdaf6666e4"
SDL_PATCH_URL="https://raw.githubusercontent.com/devkitPro/pacman-packages/0ae8790/switch/SDL2/SDL2-2.28.5.patch"
SDL_PATCH_SHA256="f5cf0336980c88559594cc30205022bdcf84be00e437e8b28f43a15dcbe0a58d"

verify_audout_archive() {
    local lib="$1"
    if [ ! -f "$lib" ]; then
        return 1
    fi
    local has_audout has_audren
    has_audout="$("${NM}" -g "$lib" 2>/dev/null | grep -c "audoutInitialize" || true)"
    has_audren="$("${NM}" -g "$lib" 2>/dev/null | grep -c "audren" || true)"
    if [ "${has_audout}" -lt 1 ]; then
        echo "ERROR: $lib is missing audoutInitialize!" >&2
        return 1
    fi
    if [ "${has_audren}" -gt 0 ]; then
        echo "ERROR: $lib unexpectedly references audren!" >&2
        return 1
    fi
    return 0
}

if verify_audout_archive "${ARCHIVE}" 2>/dev/null; then
    echo "Using cached SDL2 audout archive: ${ARCHIVE}"
    exit 0
fi

mkdir -p "${DEST}"
PKG_PATH="${DEST}/${PKG_NAME}"

# Fast path: verified devkitPro switch-sdl2 2.28.5-3 prebuilt package (audout)
if [ ! -f "${PKG_PATH}" ]; then
    echo "Downloading verified SDL2 2.28.5-3 (audout) package..."
    TMP_PKG="${PKG_PATH}.tmp"
    rm -f "${TMP_PKG}"
    if curl -fsSL --connect-timeout 10 --max-time 60 "${PKG_URL}" -o "${TMP_PKG}"; then
        ACTUAL="$(sha256sum "${TMP_PKG}" | awk '{print $1}')"
        if [ "${ACTUAL}" = "${PKG_SHA256}" ]; then
            mv -f "${TMP_PKG}" "${PKG_PATH}"
        else
            echo "WARNING: checksum mismatch for ${PKG_NAME} (${ACTUAL}), falling back to source build..." >&2
            rm -f "${TMP_PKG}"
        fi
    else
        echo "WARNING: failed to download ${PKG_NAME}, falling back to source build..." >&2
        rm -f "${TMP_PKG}"
    fi
fi

if [ -f "${PKG_PATH}" ]; then
    ACTUAL="$(sha256sum "${PKG_PATH}" | awk '{print $1}')"
    if [ "${ACTUAL}" = "${PKG_SHA256}" ]; then
        echo "Extracting SDL2 2.28.5-3 (audout) into ${DEST}..."
        if command -v bsdtar >/dev/null 2>&1; then
            bsdtar -xf "${PKG_PATH}" --strip-components=4 -C "${DEST}" || true
        elif command -v zstd >/dev/null 2>&1; then
            tar --zstd -xf "${PKG_PATH}" --strip-components=4 -C "${DEST}" || true
        else
            echo "WARNING: neither bsdtar nor zstd found; falling back to source build..." >&2
        fi
    else
        rm -f "${PKG_PATH}"
    fi
fi

# Fallback: build SDL2 2.28.5 + devkitPro audout patch directly from source
if ! verify_audout_archive "${ARCHIVE}" 2>/dev/null; then
    echo "Building SDL2 2.28.5 (audout) from source..."
    WORK="$(mktemp -d)"
    trap 'rm -rf -- "${WORK}"' EXIT
    (
        cd "${WORK}"
        curl -fsSL --connect-timeout 10 --max-time 120 "${SDL_TAR_URL}" -o SDL2.tar.gz
        curl -fsSL --connect-timeout 10 --max-time 60 "${SDL_PATCH_URL}" -o SDL2.patch
        printf '%s  SDL2.tar.gz\n%s  SDL2.patch\n' "${SDL_TAR_SHA256}" "${SDL_PATCH_SHA256}" | sha256sum --check -
        tar -xf SDL2.tar.gz
        cd SDL2-2.28.5
        patch -s -p1 -i ../SDL2.patch

        PORTLIBS="${SDK}/portlibs/switch"
        export PATH="${SDK}/devkitA64/bin:${PORTLIBS}/bin:${PATH}"
        export CPPFLAGS="-D__SWITCH__ -I${PORTLIBS}/include -isystem ${SDK}/libnx/include"
        export CFLAGS="-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIC -fno-strict-aliasing -O2 -ffunction-sections -fdata-sections"
        export LDFLAGS="-L${PORTLIBS}/lib -L${SDK}/libnx/lib"
        export LIBS="-lnx"
        ./configure --prefix="${DEST}" --host=aarch64-none-elf \
            --disable-shared --enable-static --enable-audio --enable-joystick \
            --disable-power --disable-filesystem --enable-cpuinfo --enable-pthreads \
            --enable-timers --enable-video
        make -j"${JOBS:-$(nproc)}"
        make DESTDIR="${WORK}/install" install
        mkdir -p "${DEST}/include" "${DEST}/lib"
        cp -a "${WORK}/install${DEST}/include/." "${DEST}/include"
        cp "${WORK}/install${DEST}/lib/libSDL2.a" "${DEST}/lib/libSDL2.a.tmp"
        mv -f "${DEST}/lib/libSDL2.a.tmp" "${DEST}/lib/libSDL2.a"
    )
fi

if ! verify_audout_archive "${ARCHIVE}"; then
    echo "FATAL: SDL2 audout verification failed for ${ARCHIVE}" >&2
    exit 1
fi
echo "Verified SDL2 audout backend (audout present, zero audren): ${ARCHIVE}"
