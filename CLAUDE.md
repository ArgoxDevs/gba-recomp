# gba-recomp

Motor de recompilación estática de GBA (ARM7TDMI). Repositorio hermano de `..\snes-recomp` (mismo estilo: motor general + un repositorio por juego con su perfil y su C propio) y del primer juego, `..\minishcap-recomp`.

## Comandos

```
cargo build --release
cargo test                                            # decodificadores ARM y Thumb
./target/release/gba-recomp info <rom.gba>            # cabecera, comprobaciones, CRC32
./target/release/gba-recomp disasm <rom.gba> <dir> [n] [thumb]
./target/release/gba-recomp trace <rom.gba> [entrada] # descubrimiento de código desde la entrada
./target/release/gba-recomp gen <rom.gba> <out.c> --pointers # C de las funciones Thumb (spike; ver tools/spike.sh)
./target/release/gba-recomp map <rom.gba> [--pointers] [--overlay ..] # mapa: código, pools, tablas y huecos
./target/release/gba-port [<rom.gba>] [--games DIR] [--cache DIR] [--no-launch] [--choose-rom] [--launcher] [--language es|en|default] [--update]  # lanzador: sin argumentos y sin terminal (o con --launcher en Linux) abre la ventana
```

**Lanzador** (`gba-port`): `src/port.rs` (identifica la ROM por CRC32 con `games/*.toml`, genera el C, compila con TinyCC + `runtime/` + SDL2, caché por juego/CRC/versión, lanza; partidas en `saves/` junto a `games/`), `src/launcher.rs` (textos es/en, pantallas, tema y marca desde `[launcher]` del perfil, sin ventana: probable sin Win32), `src/launcher_win.rs` (la ventana Win32 sin dependencias), `src/launcher_window.rs` + `runtime/play_launcher.h` (la ventana de Linux: la dibuja el reproductor precompilado con `play --launcher`, con el tema y el `emblem.bmp` del juego, y habla por líneas con `gba-port`, que lleva los textos y las decisiones; `GBA_PORT_LAUNCHER_SHOT` y `GBA_PORT_LAUNCHER_SCRIPT` la prueban sin pantalla, ver `tools/test_player.sh`), `src/launcher_linux.rs` (diálogos de `zenity` o `kdialog`: elegir el archivo de la ROM, y todo lo demás si la ventana no puede abrirse), `src/update.rs` (aviso de versión nueva: apagado por defecto, GitHub + `SHA256SUMS`, `update.info` junto al exe; `GBA_PORT_UPDATE_API` apunta a un servidor local para probarlo), `build.rs` (icono y manifiesto de los exe; `GBA_PORT_ICON` pone el icono de un juego). El diseño sigue el de `..\snes-recomp` (`port.rs`, `launcher*.rs`, `update.rs`).

## Estado

El plan completo (pendiente, orden y riesgos) está en `plan.md`.

Decidido: motor propio y estático en Rust, sin dependencias por ahora (`docs/investigacion.md`). Hecho: `src/rom.rs` (cabecera, mapa de direcciones, CRC32), `src/arm.rs` y `src/thumb.rs` (decodificación: texto y `Flow`), `src/discover.rs` (sigue el flujo; resuelve `BX Rm` solo con un literal cargado justo antes; con `trace --pointers` añade como raíces los punteros Thumb impares de los datos que apuntan a un `PUSH {..,LR}`).

`src/discover.rs` reconoce también las tablas de `switch` de Thumb (`CMP Rx,#N` + `LDR Rt,=tabla` + `MOV PC,Rx`, mirando hacia atrás en el código porque el bloque puede empezar en el destino del `BLS`), `ADD Rd,PC,#imm` + `BX` (cambio a ARM/Thumb) y los espejos de la ROM (`0x0A000000`, `0x0C000000` se tratan como `0x08000000`). `src/rom.rs` tiene *overlays* (`--overlay RAM:ROM:LEN`): bloques que el arranque copia a RAM y se analizan con sus direcciones de RAM. Con *Minish Cap* USA y todo eso (`trace --pointers --overlay 030056F0:080B197C:135C --overlay 0300404C:080AF3A4:380`): 258 487 instrucciones (559 KB), 7088 funciones, 131 tablas de `switch` (1811 destinos) y 15 saltos indirectos sin resolver, que son dinámicos por naturaleza: los `__call_via_rN` (`bx r0..r12` en `0x08000EF2`), llamadas por tabla de punteros indexada (`ldr r1,[r2,r1]; bx r1`) y retornos tras `mov r12, lr`. El generador de C tendrá que emitir para ellos un despacho por dirección contra la tabla de funciones descubiertas (y un respaldo si no está).

Con *Minish Cap* USA: solo desde la entrada, 3998 instrucciones y 125 funciones; con `--pointers`, 246 773 instrucciones (533 KB), 7005 funciones y 142 saltos indirectos sin resolver, 4 «indefinidas» (falsos positivos en datos, regiones 0x084A.. a 0x0880..).

Hallazgos para lo que viene:
- El juego **copia funciones de la ROM a IWRAM** (código ARM en `0x030056F0`, `0x135C` bytes desde la ROM `0x080B197C`; el mezclador de sonido de M4A en `0x0300404C`, `0x380` bytes desde `0x080AF3A4`, copiado por `m4aSoundInit` en `0x080AFF48` con CpuSet; los dos ya cubiertos con `--overlay`) y las llama con `bx` desde pequeños trampolines en `0x0800029E`..: hay que saber de qué bloque de la ROM sale cada una (las copias las hace el arranque con CpuSet/DMA) y recompilarlas como código con dirección de RAM.
- `0x08000EF2`..`0x08000F00` son los `__call_via_rN` de libgcc (`bx r0`..`bx r12`): casi todas las llamadas por puntero pasan por ahí; el destino está en los datos.
- Pendiente del analizador: punteros a funciones ARM (pares), tablas de saltos de `switch`, validar los candidatos (decodificar un tramo entero válido) y desambiguar código y datos.

`discover_with` valida los candidatos de los datos (Thumb y punteros ARM a `STMFD ..,LR`): cada uno se recorre aparte y se descarta si llega a una indefinida o sale de la ROM. Con *Minish Cap* y `--pointers`: 258 976 instrucciones, 7095 funciones, 0 indefinidas, 7 candidatos descartados.

`map` (`src/map.rs`) da la cobertura: en el área de código de *Minish Cap* (`0x08000000..0x080B197A`, 727 KB) el 76,7 % es código, el 7,0 % pools y tablas, y quedan 108 KB de datos sin clasificar; a partir de `0x080B2A70` hay 16 MB de datos.

`gen` (`src/gen.rs`) traduce Thumb a C (spike): una función C por función, registros e indicadores como locales; 6782 de 7054 funciones, TinyCC compila los 14 MB en 1,4 s y `tools/spike_diff.py` no encuentra diferencias con Unicorn en 52 138 casos. Detalle y límites en `docs/generacion-c.md`. Falta: `switch`, saltos indirectos, ARM, `SWI`.

`runtime/` es el runtime en C (bus, E/S, DMA, temporizadores, BIOS HLE, PPU, ventana SDL2). Para jugar: `tools/complete.sh` (halla los saltos dinámicos ejecutando) y `tools/build_play.sh <rom> <dir> <SDL2>` (genera, compila con TinyCC y enlaza SDL2); el resultado es `<dir>/play.exe <rom>`. Guardado EEPROM en `<rom>.sav` (`runtime/gba_save.c`). `--profile games/<id>.toml` (`src/profile.rs`) da overlays y raíces dinámicas. Con una partida nueva el juego pasa la intro y se juega (diálogos, mundo) sin congelarse. Sonido en `runtime/gba_apu.c` (FIFO A/B, PSG; `run_headless --wav f.wav` para volcarlo; sin verificar a oído). Estados guardados (`runtime/gba_state.c`, F5/F8 en `play`; el perfil dice dónde con `[resume]`, solo en el bucle principal) y rebobinado (R mantenida; historial de diferencias XOR en memoria; `run_headless --rewind-test FRAME:PASOS` lo comprueba). Menú del reproductor en F1/Esc (`runtime/play_menu.h`: idioma, vídeo, sonido, controles, estados). Imagen (Vídeo): escalado entero o ajustado, filtro Ninguno/Suave/Nítido (nítido = entero con píxeles duros y solo se suaviza el borde, importa con Ajustado), colores de la pantalla GBA (`color=1`, gamma y mezcla suave de primarios) y efecto LCD Líneas/Rejilla (`lcd=1|2`, superposición 6x6 por píxel); `play --window WxH --main-shot f.ppm` captura la ventana tal como se presenta (pruebas).

Siguiente: lo anterior, la generación de C y el runtime (memoria, E/S, PPU, BIOS).

## Reglas

- Nunca la ROM ni nada derivado (`*.gba`, `*.srm`, volcados, C generado, capturas con gráficos): están en `.gitignore`. Antes de cada push se ejecuta `python tools/scan.py --history` (lo hace el hook `pre-push` que instala `sh tools/install_hooks.sh`): falla si hay ficheros `.gba/.sav/.wav...`, tablas de 64+ bytes en texto o 3+ trozos de 16 bytes de una ROM (busca en `--rom`, `../*/roms/*.gba` y `roms/`).
- C/Rust original (clean-room). `mstan/gbarecomp`, `999sian/tmc` y `zeldaret/tmc` no declaran una licencia clara: solo se usan como referencia de ideas, no se copia su código.
- Lo del juego va en el repositorio del juego; aquí solo lo general (traductor, PPU, sonido, runtime).
- Documentación y mensajes de commit en español.
