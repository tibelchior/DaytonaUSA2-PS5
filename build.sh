#!/bin/bash
# Daytona USA 2 for the PS5, from your own copy of the PC version (daytona2.exe) and the arcade ROM sets.
#   ./build.sh toolchain   once: the PS5 toolchain in a Docker volume (copied from another port's volume if there is one; 1-2 hours otherwise)
#   ./build.sh sdl2        SDL2 for the console
#   ./build.sh runtime     turn daytona2.exe into objects (needs EXE_DIR) and compile the runtime
#   ./build.sh title       link, convert and sign: dist/PPSA99811/eboot.bin
#   ./build.sh package     copy the ROM sets and the exe's ui/ folder into dist/PPSA99811/pc (needs EXE_DIR and ROM_DIR)
#   ./build.sh all         everything above
# Environment:
#   ROM_DIR=<folder>   your files, default rom/ (never committed): DaytonaUSA2-<version>-PC.zip, dayto2pe.zip, and
#                      optionally daytona2.zip and scud.zip
#   SCUD_ZIP=<file>    another place for the Scud Race set (the parent set)
#   EXE_DIR=<folder>   an already unpacked PC release (daytona2.exe, ui/), default build/pc/DaytonaUSA2 (unpacked from the release zip)
#   BUILD_VOLUME=<name>  the Docker volume (default daytona2-ps5-build)
#   SEED_VOLUME=<name>   a toolchain volume of another port to copy from when BUILD_VOLUME is new (optional)
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
source "$HERE/tools/pins.env"
IMAGE=daytona2-ps5-build
VOLUME=${BUILD_VOLUME:-daytona2-ps5-build}
SEED=${SEED_VOLUME:-}
ROM_DIR=${ROM_DIR:-"$HERE/rom"}
if [ -z "${EXE_DIR:-}" ]; then
    EXE_DIR="$HERE/build/pc/DaytonaUSA2"
    if [ ! -f "$EXE_DIR/daytona2.exe" ]; then
        ls "$ROM_DIR"/DaytonaUSA2-*-PC.zip > /dev/null 2>&1 || { echo "error: no DaytonaUSA2-<version>-PC.zip in $ROM_DIR" >&2; exit 1; }
        mkdir -p "$HERE/build/pc"; unzip -q -o "$ROM_DIR"/DaytonaUSA2-*-PC.zip -d "$HERE/build/pc"
    fi
fi
die() { echo "error: $*" >&2; exit 1; }
command -v docker > /dev/null || die "Docker is not installed."
docker info > /dev/null 2>&1 || die "Docker is not running."
docker image inspect $IMAGE > /dev/null 2>&1 || docker build -q -t $IMAGE "$HERE/docker" > /dev/null
in_volume() {   # step
    docker run --rm -v "$VOLUME":/build -v "$HERE":/work -v "$EXE_DIR":/exe:ro -e VOL=/build $IMAGE bash "/work/tools/container/$1.sh"
}
shaders() {   # the exe's Direct3D 11 shaders, translated to SPIR-V (build/shaders/sr_shaders.h, never committed)
    docker image inspect daytona2-shaders > /dev/null 2>&1 || {
        docker image inspect daytona2-host > /dev/null 2>&1 || docker build -q -t daytona2-host -f "$HERE/docker/Dockerfile.host" "$HERE/docker" > /dev/null
        docker build -q -t daytona2-shaders -f "$HERE/docker/Dockerfile.shaders" "$HERE/docker" > /dev/null
    }
    mkdir -p "$HERE/build/shaders"
    docker run --rm -v "$HERE":/work -v "$EXE_DIR":/exe:ro daytona2-shaders python3 -I /work/tools/gen_shaders.py /exe/daytona2.exe /work/build/shaders/sr_shaders.h
}
case ${1:-title} in
    toolchain)
        if ! docker volume inspect "$VOLUME" > /dev/null 2>&1 && [ -n "$SEED" ] && docker volume inspect "$SEED" > /dev/null 2>&1; then
            echo "copying the toolchain from $SEED"
            docker run --rm -v "$SEED":/seed:ro -v "$VOLUME":/build alpine sh -c 'cd /seed && cp -a PS5_Vulkan PS5_Mesa PS5_PayloadSDK crt-x86 /build/ && cp -a .toolchain-done /build/ 2>/dev/null || true'
        fi
        in_volume toolchain ;;
    sdl2) in_volume toolchain; in_volume sdl2 ;;
    runtime) in_volume toolchain; in_volume sdl2; shaders; in_volume runtime ;;
    title) in_volume toolchain; in_volume sdl2; shaders; in_volume runtime; mkdir -p "$HERE/dist"; in_volume title ;;
    package)
        OUT=$HERE/dist/$TITLE_ID
        [ -f "$OUT/eboot.bin" ] || die "no title yet: run ./build.sh title first"
        [ -f "$ROM_DIR/dayto2pe.zip" ] || die "no dayto2pe.zip in $ROM_DIR"
        [ -d "$EXE_DIR/ui" ] || die "no ui/ folder in $EXE_DIR"
        mkdir -p "$OUT/pc" "$OUT/data"
        rsync -a --exclude .DS_Store "$EXE_DIR/ui" "$OUT/pc/"
        cp "$ROM_DIR/dayto2pe.zip" "$OUT/pc/"
        [ -f "$ROM_DIR/daytona2.zip" ] && cp "$ROM_DIR/daytona2.zip" "$OUT/pc/" || echo "note: no daytona2.zip: its extra track stays away"
        # the exe takes the parent set (epr-19688.17 .. epr-19691.20) only: the scudau chips are refused
        SCUD=${SCUD_ZIP:-$ROM_DIR/scud.zip}
        [ -f "$SCUD" ] && cp "$SCUD" "$OUT/pc/scud.zip" || echo "note: no scud.zip: its extra track stays away"
        echo "done: copy $OUT to /data/homebrew/$TITLE_ID on the console ($(du -sh "$OUT" | cut -f1))" ;;
    all) "$0" title; "$0" package ;;
    *) die "unknown step '$1' (toolchain, sdl2, runtime, title, package, all)" ;;
esac
