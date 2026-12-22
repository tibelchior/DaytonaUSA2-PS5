#!/bin/bash
# Builds the Linux x86-64 test driver in the daytona2-run container (docker/Dockerfile.run; daytona2-shaders is made by build.sh).
#   tools/host/build-host.sh [path to daytona2.exe]
# The exe image is generated on this machine (needs the capstone python module: python3 -m venv ... ; pip install capstone)
set -euo pipefail
HERE=$(cd "$(dirname "$0")/../.." && pwd)
EXE=${1:-"$HERE/build/pc/DaytonaUSA2/daytona2.exe"}
B=$HERE/build/host
mkdir -p "$B"
docker image inspect daytona2-run > /dev/null 2>&1 || docker build -q --platform linux/amd64 -t daytona2-run -f "$HERE/docker/Dockerfile.run" "$HERE/docker" > /dev/null
PY=${PYTHON:-python3}
if $PY -c 'import capstone' 2>/dev/null; then $PY "$HERE/tools/mkimage.py" "$EXE" --out "$B/img"
else   # no capstone here: take the image the PS5 build's runtime step generated (the same files)
    docker run --rm -v daytona2-ps5-build:/build -v "$B":/out alpine sh -c 'rm -rf /out/img && cp -r /build/game-daytona2/runtime/img /out/img'
fi
mkdir -p "$HERE/build/shaders"
docker run --rm -v "$HERE":/work -v "$(dirname "$EXE")":/exe:ro daytona2-shaders python3 -I /work/tools/gen_shaders.py /exe/daytona2.exe /work/build/shaders/sr_shaders.h
docker run --rm -v "$HERE":/work daytona2-run bash -c '
set -e
cd /work/build/host
python3 /work/tools/gen_sdl_shims.py img/sr_imports.h /usr/include/SDL2 sr_sdl_gen.c
CF="-O2 -g -fPIE -Wall -Wno-unused-function -Wno-incompatible-pointer-types -Wno-pointer-to-int-cast -I/usr/include/SDL2 -Iimg -I/work/ps5/runtime -I/work/build/shaders"
clang -c -fPIE -Iimg img/sr_image.S -o sr_image.o
for f in sr_core sr_win sr_crt sr_sdl sr_d3d11 sr_gpu_host sr_host_main; do clang $CF -c /work/ps5/runtime/$f.c -o $f.o; done
clang $CF -c sr_sdl_gen.c -o sr_sdl_gen.o
clang -pie -o sr_host sr_image.o sr_core.o sr_win.o sr_crt.o sr_sdl.o sr_d3d11.o sr_gpu_host.o sr_sdl_gen.o sr_host_main.o -lSDL2 -lpthread -lm -ldl
ls -la sr_host
'
