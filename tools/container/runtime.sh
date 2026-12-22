#!/bin/bash
# Turns daytona2.exe (mounted at /exe) into the objects of the title: the exe's image as assembly, the runtime (Microsoft-convention
# shims over the console's libc and SDL2), compiled for Prospero.
source "$(dirname "$0")/common.sh"
install_crt
SDK=$PS5_SDK_DIR
W=$OUT/runtime
mkdir -p "$W"
[ -f /work/build/shaders/sr_shaders.h ] || { echo "build/shaders/sr_shaders.h missing: ./build.sh runtime makes it" >&2; exit 1; }
[ -f /exe/daytona2.exe ] || { echo "no daytona2.exe in the exe folder (EXE_DIR, see README)" >&2; exit 1; }
[ -f "$OUT/sdl2-inc/SDL2/SDL.h" ] || { echo "SDL2 headers missing: run the sdl2 step first" >&2; exit 1; }
python3 -c 'import capstone' 2>/dev/null || pip3 install -q capstone 2>/dev/null || pip3 install -q --break-system-packages capstone
log "exe image"
python3 /work/tools/mkimage.py /exe/daytona2.exe --out "$W/img" | tail -8
python3 /work/tools/gen_sdl_shims.py "$W/img/sr_imports.h" "$OUT/sdl2-inc/SDL2" "$W/sr_sdl_gen.c"
log "compile"
# The console's own clang target (x86_64-sie-ps5) refuses the Microsoft calling convention the exe's code uses (ms_abi), so the runtime is
# compiled for the plain FreeBSD target instead, with the SDK's headers and flags (the machine code is the same x86-64).
CC="clang -target x86_64-unknown-freebsd13 -isysroot $SDK -isystem $SDK/target/include -fno-stack-protector -fno-plt -femulated-tls -fdenormal-fp-math=ieee"
CF="-O2 -g -fPIE -Wall -Wno-unused-function -Wno-unused-variable -Wno-incompatible-pointer-types -Wno-pointer-to-int-cast -I$OUT/sdl2-inc/SDL2 -I$W/img -I/work/ps5/runtime -I/work/build/shaders -I$VK/.deps/native/radv-release/include"
$CC -c -fPIE -I"$W/img" "$W/img/sr_image.S" -o "$W/sr_image.o"
for f in sr_core sr_win sr_crt sr_sdl sr_d3d11; do
    $CC $CF -c /work/ps5/runtime/$f.c -o "$W/$f.o" || exit 1
done
$CC $CF -c "$W/sr_sdl_gen.c" -o "$W/sr_sdl_gen.o" || exit 1
printf '%s\n' "sr_image.o sr_core.o sr_win.o sr_crt.o sr_sdl.o sr_d3d11.o sr_sdl_gen.o" > "$W/objects.txt"
ls -la "$W"/*.o
