# Hoja de ruta: port nativo que aproveche el equipo

Volver a [plan.md](../plan.md). Análisis del 2026-12-24. Meta del dueño: un port nativo que use bien los componentes de cada equipo (Linux, Windows, Android...) y, encima, funciones nuevas. Aquí va el orden de trabajo del motor; lo propio de *Minish Cap* sigue en el `plan.md` de `minishcap-recomp`.

## Mediciones (2026-12-24)

*Minish Cap*, sin ventana, 4500 fotogramas, i5-13420H. No incluyen ventana, audio ni rebobinado.

| Configuración | ms por fotograma | fps |
|---|---|---|
| PC hoy: runtime y juego con TinyCC | 8,72 | 115 |
| Runtime con GCC `-O2`, juego con TinyCC | 2,44 | 410 |
| Lo anterior y prototipo de PPU optimizada | 1,19 | 839 |
| Todo con GCC `-O2`, PPU actual | 2,30 | 434 |
| PC hoy, sin dibujar | 0,21 | 4674 |

- El cuello de botella es la PPU (cerca del 98 % del tiempo), no el código del juego.
- Compilar el C del juego con GCC tarda más de 3 min y apenas aporta; con TinyCC, 1,5 s. **Decisión técnica: TinyCC solo para el C del juego; el runtime y el reproductor, precompilados.** Android ya funciona así.
- Prototipo de PPU (no está en el repositorio): lee una vez por línea los registros, las ventanas y el orden de prioridades, y usa una tabla para pasar a RGB. Imagen idéntica en 3 fotogramas comparados; falta una comparación amplia.

## 1. Que no falle (rama `robustez`)

- [x] CI del motor (`.github/workflows/ci.yml`, `tools/test_runtime.sh`): pruebas de Rust en Linux y Windows, compilación de todo el runtime (también `play.c`) y pruebas C con GCC y TinyCC. Sin estrenar en GitHub hasta el primer push.
- [x] Guardado seguro (`runtime/gba_save.c`, `save_test.c`): el `.sav` se sustituye entero al final del fotograma que guarda; `<rom>.sav.bak` es la partida con la que empezó la sesión y se usa si el `.sav` está cortado.
- [x] Estados guardados por secciones (formato 2, `runtime/gba_state.c`); los del formato 1 se siguen leyendo (comprobado con un estado del motor anterior: misma memoria 300 fotogramas después). Un motor anterior no lee los nuevos.
- [x] Intérprete ARM/Thumb de respaldo (`runtime/gba_interp.h`): una dirección sin traducir se interpreta, en vez de cerrar el juego, y se anota en `saves/<rom>.roots.txt`; esas líneas se copian a `dynamic_roots.txt` del juego. `run_headless` sigue parando ahí (lo necesita `tools/complete.sh`) salvo con `--interpret`.
  - Contra el código traducido (`tools/interp_diff.c`): 0 diferencias en unos 199 000 casos con 6 semillas; unas 6400 de las 7193 funciones con algún caso comparado en cada una. Se descartan los casos que no terminan, los que saltan a direcciones sin traducir y los que escriben sobre código.
  - *Minish Cap* sin sus 93 raíces dinámicas: memoria idéntica a la versión normal tras 9000 fotogramas. Interpretado entero: misma imagen final, con otra temporización.
  - Límite: un punto de estado guardado (`[resume]`) dentro de código interpretado no se atiende.
- [x] **Lecturas de la BIOS y de memoria vacía** (rama `bus-abierto`, 2026-12-24). Los juegos leen a través de punteros nulos y a veces dependen de lo que sale. Antes salía 0; ahora, como en la consola: la BIOS da la última instrucción que leyó ella (`rt_bios_bus`) y donde no hay nada sale la instrucción que la CPU está precargando (`OB(...)`, constante en el C generado; el intérprete la pone en cada paso). El DMA no puede leer la BIOS y `CpuSet` se niega. En Minish Cap esto quitaba tres congelaciones del prólogo (245, 122 y 122 fotogramas; en mGBA, 17 como mucho) y un cierre en el exterior del castillo final. Sin coste medible (3,0 s frente a 3,1 s en 13 000 fotogramas). No se guarda en los estados.
- [x] **Fondos afines cambiados a mitad de imagen** (misma rama): escribir `BG2X/Y` o `BG3X/Y` cuenta desde la línea siguiente. Antes solo se leían en la línea 0, y el barril giratorio de Minish Cap salía torcido.
  - Comprobado con mGBA 0.10.5 en 1130 destinos de Minish Cap: con la misma memoria de vídeo, 1027 imágenes idénticas; el resto son mezclas que difieren en un nivel de color de 31 (mGBA redondea de otra forma) o efectos por línea que una sola copia de la memoria no reproduce. De estos se miraron ocho salas en marcha: siete iguales salvo a lo sumo un sprite y la octava era el barril, ya corregido.

## 2. Reproductor nativo por sistema

- [~] Reproductor precompilado (`-O2`) por sistema; TinyCC compila solo el C del juego.
  - [x] **Linux** (2026-12-24): `gba-port --build-player` deja `player/<id>/play` (runtime, C propio del juego y `runtime/game_so.c`) y `tag`, la huella de sus fuentes; si no coincide, no se usa. En el equipo de la persona TinyCC solo hace `game.so`, sin cabeceras ni libc de desarrollo. Si el reproductor no arranca allí (`play --probe`), se compila todo como antes. `GBA_PORT_PLAYER=0` lo ignora.
  - *Minish Cap*: **0,6 ms por fotograma** (1,6 todo con TinyCC); misma imagen y memoria en 3 recorridos de 13 000 fotogramas; construido y arrancado con las cabeceras, `crt1.o`, `libc.so`, `gcc` y `ld` ocultos. Solo probado en x86_64.
  - [x] **Windows** (2026-12-24): mismo esquema con `game.dll` (`runtime/game_dll.c`), que TinyCC enlaza con lo que exporta `play.exe` (`runtime/play.def`; si el código generado pasa a usar otra función o variable del runtime, hay que añadirla ahí). `--build-player` necesita el `gcc` de MinGW-w64 (o `CC`); quien juega, no.
  - *Minish Cap* en Wine: **0,27 ms por fotograma** (0,8 todo con TinyCC, sin ventana); mismas huellas de memoria, imagen final y estado guardado en 3 recorridos de 13 000 fotogramas, uno con reinicio a mitad. **Sin jugar todavía en un Windows real.**
  - `tools/test_player.sh` lo prueba de punta a punta con una ROM sintética (también en la CI, en Linux y Windows).
- [x] PPU optimizada (2026-12-24, `runtime/gba_ppu.c`): baldosas enteras, orden de capas y ventanas calculados una vez por línea. Con las mismas condiciones de las mediciones de arriba: **1,8 ms por fotograma con TinyCC** (antes 9,6 en la misma tanda) y **0,6 ms con GCC `-O2`**. Otro hilo ya no hace falta.
  - `tools/ppu_check.c` la compara con la anterior (`tools/ppu_ref.c`): 0 diferencias en 720 000 líneas aleatorias y en 13 000 fotogramas de *Minish Cap* por cada recorrido (todos por la misma zona inicial).
- [x] Mosaico de fondos y sprites (2026-12-24), comprobado por propiedades en `tools/ppu_check.c`, no contra una consola: *Minish Cap* no lo usó en los fotogramas medidos.

## 3. Aprovechar el equipo

- [ ] SDL3 y su API de GPU (Vulkan, Direct3D 12, Metal): shaders CRT/LCD, escalado xBRZ.
- [ ] VSync y pantallas de más de 60 Hz; audio de baja latencia con mejor remuestreo (hoy, orden cero); vibración del mando.
- [ ] macOS y Steam Deck, cuando el paso 2 esté hecho.

## 4. Ganchos dentro de las funciones del juego

- [ ] El generador emite llamadas a C propio en direcciones que da el perfil. Hoy `game_frame()` solo actúa entre fotogramas.

## 5. Funciones nuevas

- Fáciles: autoguardado en PC, velocidad ajustable, capturas PNG, avisos en pantalla.
- Con ganchos: más botones para objetos, cambio rápido de equipo, registro de Kinstones y figuras, menú de trucos (pendiente por decisión del dueño, ver el plan del juego).
- Difícil: pantalla ancha real (el juego solo carga el mapa visible).
