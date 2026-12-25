#!/usr/bin/env bash
# El reproductor precompilado de punta a punta con una ROM sintética (propia, de unas instrucciones): gba-port lo compila, TinyCC hace
# la biblioteca del juego y el resultado se ejecuta. Linux y Windows (Git Bash con gcc de MinGW-w64).
#   GBA_PORT_CC=<tcc> GBA_PORT_SDL2=<carpeta> tools/test_player.sh      antes: cargo build --release
# La ROM se reinicia tres veces con SoftReset desde dos funciones de profundidad (el longjmp atraviesa el código de TinyCC) y luego
# deja la pantalla en verde: se comprueba en la captura que hace el reproductor en el fotograma 900.
set -eu
cd "$(dirname "$0")/.."
export SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy SDL_RENDER_DRIVER=software # Direct3D sin pantalla da la captura en negro
w=target/test-player
rm -rf "$w"; mkdir -p "$w/games"
py=$(command -v python3 || command -v python)
"$py" - "$w" <<'PY'
import struct, sys, zlib
b = lambda op, at, to: op | ((to - at - 2) & 0xFFFFFF)
ldr = lambda rd, at, lit: 0xE59F0000 | rd << 12 | (lit - at - 2) * 4
code = [
    ldr(0, 0, 21), 0xE5901000, 0xE3510003, b(0xAA000000, 3, 8),  # r1 = [0x02000000]; si r1 >= 3, a 8
    0xE2811001, 0xE5801000, b(0xEB000000, 6, 15), b(0xEA000000, 7, 7),  # [..] = r1 + 1; llama a 15
    ldr(0, 8, 22), ldr(1, 9, 23), 0xE1C010B0,  # color de fondo: verde
    0xE3A00301, 0xE3A01000, 0xE1C010B0, b(0xEA000000, 14, 14),  # DISPCNT = 0 y bucle
    0xE52DE004, b(0xEB000000, 16, 19), 0xE49DF004, 0xE1A00000,  # 15: llama a 19
    0xEF000000, 0xE12FFF1E,  # 19: SWI 0 (SoftReset)
    0x02000000, 0x05000000, 0x000003E0,
]
rom = bytearray(0x10000)
rom[0:4] = struct.pack("<I", b(0xEA000000, 0, 0x30))
rom[0xC0:0xC0 + 4 * len(code)] = struct.pack("<%dI" % len(code), *code)
open(sys.argv[1] + "/test.gba", "wb").write(rom)
open(sys.argv[1] + "/games/test.toml", "w").write('[game]\nid = "test"\ntitle = "Test"\ncrc32 = "%08X"\n' % zlib.crc32(rom))
PY
port=target/release/gba-port
"$port" --build-player --games "$w/games"
exe=$("$port" "$w/test.gba" --games "$w/games" --cache "$w/cache" --no-launch | tail -1 | tr -d '\r' | tr '\\' '/')
dir=$(dirname "$exe")
ls "$dir"
[ -f "$dir/game.so" ] || [ -f "$dir/game.dll" ] || { echo "no se usó el reproductor precompilado"; exit 1; }
timeout 60 "$exe" "$w/test.gba" --saves "$w" --nolimit --main-shot "$w/shot.ppm" || { echo "el reproductor falló: $?"; exit 1; }
"$py" - "$w/shot.ppm" <<'PY'
import sys
d = open(sys.argv[1], "rb").read()
w, h = map(int, d.split(None, 3)[1:3])
p = d[-w * h * 3:]
i = (h // 2 * w + w // 2) * 3
r, g, b = p[i:i + 3]
sys.exit(0 if g > 200 and r < 60 and b < 60 else "color inesperado: %d,%d,%d" % (r, g, b))
PY
# la ventana del lanzador (Linux): una ROM que no es, el aviso, otra ROM y a jugar; zenity es un guion que contesta por la persona
if [ "$(uname)" = Linux ]; then
    mkdir -p "$w/bin"; cp "$w/test.gba" "$w/otra.gba"; printf x >> "$w/otra.gba"; rm -f "$w/shot.ppm"
    abs=$(cd "$w" && pwd)
    printf '#!/bin/sh\n[ -e "%s/preguntado" ] && echo "%s/test.gba" || { : > "%s/preguntado"; echo "%s/otra.gba"; }\n' "$abs" "$abs" "$abs" "$abs" > "$w/bin/zenity"
    chmod +x "$w/bin/zenity"
    env LC_ALL=es_ES.UTF-8 DISPLAY="${DISPLAY:-:0}" GBA_PORT_DIALOG=zenity PATH="$abs/bin:$PATH" GBA_PORT_LAUNCHER_SCRIPT=lang,lang,main,third,main GBA_PORT_LAUNCHER_SHOT="$w/launcher.ppm" \
        timeout 60 "$port" --launcher --games "$w/games" --cache "$w/cache2" -- --nolimit --main-shot "$w/shot.ppm" || { echo "el lanzador falló: $?"; exit 1; }
    [ -e "$w/preguntado" ] && [ -f "$w/shot.ppm" ] && [ -f "$w/launcher.ppm" ] && grep -q 'test.gba' "$w/cache2/last-rom.txt" && grep -qx 'language=es' "$w/saves/config.ini" || { echo "el lanzador no llegó a jugar"; exit 1; }
    echo "ventana del lanzador: bien"
fi
rm -rf player/test
echo "reproductor precompilado: bien"
