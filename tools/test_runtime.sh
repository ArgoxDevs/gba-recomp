#!/usr/bin/env bash
# Compila todo el runtime y ejecuta las pruebas C, sin ROM. El reproductor y el ejecutable sin ventana solo se compilan.
#   tools/test_runtime.sh [compilador y opciones] (gcc)      SDL2_INC: carpeta de SDL.h (/usr/include/SDL2)
set -eu
cd "$(dirname "$0")/.."
cc=${*:-gcc}
sdl=${SDL2_INC:-/usr/include/SDL2}
w=$(mktemp -d); trap 'rm -rf "$w"' EXIT
rt="runtime/gba_cpu.c runtime/gba_bus.c runtime/gba_sys.c runtime/gba_ppu.c runtime/gba_apu.c runtime/gba_state.c runtime/gba_save.c runtime/gba_bios.c"
$cc -Iruntime -c runtime/run_headless.c -o "$w/run.o"
$cc -Iruntime -c runtime/gba_test.c -o "$w/gba_test.o"
$cc -Iruntime -c tools/interp_diff.c -o "$w/interp_diff.o"
$cc -DSDL_DISABLE_IMMINTRIN_H -Iruntime -I"$sdl" -c runtime/play.c -o "$w/play.o"
$cc -DSDL_DISABLE_IMMINTRIN_H -DRT_GAME_SO -Iruntime -I"$sdl" -c runtime/play.c -o "$w/play_so.o"
$cc -Iruntime -c runtime/game_so.c -o "$w/game_so.o" # en Windows la prueba es tools/test_player.sh
for t in bios state save interp; do
    $cc -Iruntime -o "$w/$t" "runtime/${t}_test.c" $rt -lm
    echo "$t: $(cd "$w" && "./$t" 2>&1 | tail -1)"
    (cd "$w" && "./$t" >/dev/null 2>&1)
done
$cc -Iruntime -o "$w/ppu" tools/ppu_check.c -lm
"$w/ppu" 300
