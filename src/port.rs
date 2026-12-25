//! The port builder behind `gba-port`: from a ROM and a game profile (`games/<id>.toml`) to a running game.
//! Identify the ROM by CRC32 against the profiles, generate the C (`gba-recomp gen`), compile it with TinyCC (or the
//! compiler the machine has) together with the runtime and SDL2, keep the result in a cache keyed by game and version,
//! and start it. Messages go through `Ui`, so the console and the launcher window say the same things.
use crate::rom::{crc32, Rom};
use std::path::{Path, PathBuf};
use std::process::Command;

/// What the builder tells the person: progress, errors and the questions it needs answered.
pub trait Ui {
    fn status(&self, msg: &str);
    fn error(&self, msg: &str);
    /// A yes/no question (none yet; the console says no).
    fn confirm(&self, _question: &str) -> bool {
        false
    }
    /// The game is about to start: the launcher window gets out of the way.
    fn launching(&self) {}
}

pub const EXIT_FAILED: i32 = 1;
pub const EXIT_UNKNOWN_ROM: i32 = 3;
pub const EXIT_NO_TOOLCHAIN: i32 = 4;
pub const EXIT_BUILD_FAILED: i32 = 5;

/// Why a build stopped: an exit code (it says the kind) and the message the console prints.
#[derive(Debug)]
pub struct Failure {
    pub code: i32,
    pub message: String,
}

fn fail<T>(code: i32, message: impl Into<String>) -> Result<T, Failure> {
    Err(Failure { code, message: message.into() })
}

pub struct ConsoleUi;
impl Ui for ConsoleUi {
    fn status(&self, msg: &str) {
        eprintln!("{msg}");
    }
    fn error(&self, msg: &str) {
        eprintln!("error: {msg}");
    }
}

#[derive(Debug, Clone)]
pub struct Game {
    pub id: String,
    pub title: String,
    pub crc32: u32,
    /// the profile file (its directory holds the roots file)
    pub profile: PathBuf,
}

/// Reads `[game]` of a profile: `id`, `title` and `crc32`. Nothing else is needed to identify a ROM.
pub fn parse_game(text: &str, profile: &Path) -> Option<Game> {
    let (mut id, mut title, mut crc) = (None, None, None);
    let mut in_game = false;
    for raw in text.lines() {
        let l = raw.split('#').next().unwrap_or("").trim();
        if l.starts_with('[') {
            in_game = l == "[game]";
            continue;
        }
        if !in_game {
            continue;
        }
        let Some((k, v)) = l.split_once('=') else { continue };
        let v = v.trim().trim_matches('"').to_string();
        match k.trim() {
            "id" => id = Some(v),
            "title" => title = Some(v),
            "crc32" => crc = u32::from_str_radix(&v, 16).ok(),
            _ => {}
        }
    }
    Some(Game { id: id?, title: title?, crc32: crc?, profile: profile.to_path_buf() })
}

pub fn load_games(dir: &Path) -> Vec<Game> {
    let mut v = Vec::new();
    if let Ok(rd) = std::fs::read_dir(dir) {
        for e in rd.flatten() {
            let p = e.path();
            if p.extension().is_some_and(|x| x == "toml") {
                if let Some(g) = std::fs::read_to_string(&p).ok().and_then(|t| parse_game(&t, &p)) {
                    v.push(g);
                }
            }
        }
    }
    v.sort_by(|a, b| a.id.cmp(&b.id));
    v
}

pub fn identify(games: &[Game], crc: u32) -> Option<&Game> {
    games.iter().find(|g| g.crc32 == crc)
}

/// The folder of the package or checkout: the first ancestor of the executable with `runtime/gba_rt.h`.
pub fn root_dir(exe: &Path) -> Option<PathBuf> {
    exe.ancestors().skip(1).find(|d| d.join("runtime").join("gba_rt.h").is_file()).map(|d| d.to_path_buf())
}

pub fn exe_name() -> &'static str {
    if cfg!(windows) { "play.exe" } else { "play" }
}

pub fn cache_dir() -> PathBuf {
    if let Ok(d) = std::env::var("GBA_PORT_CACHE") {
        return PathBuf::from(d);
    }
    let base = std::env::var_os("LOCALAPPDATA").map(PathBuf::from).or_else(|| std::env::var_os("XDG_CACHE_HOME").map(PathBuf::from)).or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".cache")));
    base.unwrap_or_else(std::env::temp_dir).join("gba-port")
}

const RUNTIME: &[&str] = &["gba_cpu.c", "gba_bus.c", "gba_sys.c", "gba_ppu.c", "gba_apu.c", "gba_state.c", "gba_save.c", "gba_bios.c", "play.c"];

const HEADERS: &[&str] = &["gba_rt.h", "gba_sys.h", "gba_interp.h", "play_menu.h", "play_launcher.h", "play_ui.h", "play_touch.h", "play_edit.h", "game_so.c", "game_dll.c", "play.def"];

/// Is there a precompiled player for this system?
const HAS_PLAYER: bool = cfg!(any(target_os = "linux", windows));

/// The generated code of a game, next to its player.
const GAME_LIB: &str = if cfg!(windows) { "game.dll" } else { "game.so" };
const SDL_LIB: &str = if cfg!(windows) { "SDL2.dll" } else { "libSDL2-2.0.so.0" };

/// The C that a player is made of: the runtime and the game's own files.
fn player_sources(root: &Path, game: &Game) -> Vec<u8> {
    let mut buf = Vec::new();
    for f in RUNTIME.iter().chain(HEADERS) {
        buf.extend(std::fs::read(root.join("runtime").join(f)).unwrap_or_default());
    }
    for p in game_sources(game) {
        buf.extend(std::fs::read(p).unwrap_or_default());
    }
    buf
}

/// Changes whenever something that shapes the built game changes: the generator, the runtime, the profile and its roots.
pub fn version_tag(root: &Path, engine: &Path, game: &Game) -> String {
    let mut buf = std::fs::read(engine).unwrap_or_default();
    buf.extend(player_sources(root, game));
    if let Some(p) = prebuilt_player(root, game) {
        buf.extend(std::fs::read(p).unwrap_or_default());
    }
    buf.extend(std::fs::read(&game.profile).unwrap_or_default());
    if let Some(dir) = game.profile.parent() {
        if let Ok(rd) = std::fs::read_dir(dir) {
            let mut names: Vec<_> = rd.flatten().map(|e| e.path()).filter(|p| p.extension().is_some_and(|x| x == "txt")).collect();
            names.sort();
            for p in names {
                buf.extend(std::fs::read(p).unwrap_or_default());
            }
        }
    }
    format!("{:08x}", crc32(&buf))
}

/// The precompiled player of a game, `player/<id>/play` (`play.exe`), when it was made from the C that is here now (its `tag` file says so).
/// `GBA_PORT_PLAYER=0` ignores it.
pub fn prebuilt_player(root: &Path, game: &Game) -> Option<PathBuf> {
    if !HAS_PLAYER || std::env::var_os("GBA_PORT_PLAYER").is_some_and(|v| v == "0") {
        return None;
    }
    let dir = root.join("player").join(&game.id);
    let tag = std::fs::read_to_string(dir.join("tag")).ok()?;
    let exe = dir.join(exe_name());
    (tag.trim() == format!("{:08x}", crc32(&player_sources(root, game))) && exe.is_file()).then_some(exe)
}

/// Makes `player/<id>/play` with the machine's C compiler (`CC`, else `cc`; on Windows, a MinGW-w64 `gcc`), for the package or for
/// development.
pub fn build_player(root: &Path, game: &Game) -> Result<PathBuf, String> {
    if !HAS_PLAYER {
        return Err("there is no precompiled player for this system".into());
    }
    let sdl = find_sdl2(root).ok_or("SDL2 development files not found")?;
    let lib = if cfg!(windows) { sdl.join("lib").join("x64").join(SDL_LIB) } else { sdl_library(&sdl).ok_or("libSDL2-2.0.so.0 not found")? };
    let dir = root.join("player").join(&game.id);
    std::fs::create_dir_all(&dir).map_err(|e| format!("{}: {e}", dir.display()))?;
    let _ = std::fs::remove_file(dir.join("tag"));
    let rt = root.join("runtime");
    let mut cmd = Command::new(std::env::var_os("CC").unwrap_or_else(|| if cfg!(windows) { "gcc" } else { "cc" }.into()));
    cmd.args(["-O2", "-fwrapv", "-fno-strict-aliasing", "-w", "-s", "-DRT_GAME_SO"]);
    // on Windows nothing but SDL2.dll and the C library of the system has to be there (-static: not the DLLs of MinGW)
    cmd.args(if cfg!(windows) { &["-static"][..] } else { &["-rdynamic", "-Wl,-rpath,$ORIGIN"] });
    cmd.arg(format!("-I{}", rt.display())).arg(format!("-I{}", sdl.join("include").display())).arg(format!("-I{}", sdl.join("include").join("SDL2").display()));
    cmd.args(game_defines(game)).arg("-o").arg(dir.join(exe_name()));
    cmd.args(RUNTIME.iter().map(|f| rt.join(f))).arg(rt.join("game_so.c")).args(game_sources(game));
    if cfg!(windows) {
        // play.def is written for whoever links with the player; to make the player itself it has to say NAME, or GNU ld makes a DLL
        let exports = std::fs::read_to_string(rt.join("play.def")).map_err(|e| format!("play.def: {e}"))?.replacen("LIBRARY", "NAME", 1);
        let def = dir.join("exports.def");
        std::fs::write(&def, exports).map_err(|e| e.to_string())?;
        cmd.arg(def).arg(&lib).arg("-lm");
    } else {
        cmd.arg(&lib).args(["-lm", "-ldl", "-lpthread"]);
    }
    let r = cmd.output().map_err(|e| format!("{:?}: {e}", cmd.get_program()))?;
    let _ = std::fs::remove_file(dir.join("exports.def"));
    if !r.status.success() {
        return Err(format!("compiling the player failed:\n{}", tail(&String::from_utf8_lossy(&r.stderr))));
    }
    std::fs::write(dir.join("tag"), format!("{:08x}\n", crc32(&player_sources(root, game)))).map_err(|e| e.to_string())?;
    Ok(dir.join(exe_name()))
}

/// What the C is told about the game's own files.
fn game_defines(game: &Game) -> Vec<&'static str> {
    let own = game_sources(game);
    let mut v = Vec::new();
    if !own.is_empty() {
        v.push("-DRT_GAME");
    }
    if own.iter().any(|f| f.file_stem().is_some_and(|n| n == "options")) {
        v.push("-DRT_GAME_OPTS"); // games/<id>/options.c lists game_opts[] and game_frame() (see gba_sys.h)
    }
    v
}

/// TinyCC does not say in its libraries that the stack need not be executable (PT_GNU_STACK), and without that recent versions of
/// glibc refuse to load them. The segment of the unwinding tables, which nothing uses here, becomes the one that says it.
fn mark_stack_not_executable(elf: &mut [u8]) -> Result<(), String> {
    const EH_FRAME: u32 = 0x6474_E550;
    const STACK: u32 = 0x6474_E551;
    let bad = || "game.so: unexpected ELF file".to_string();
    if elf.len() < 64 || &elf[..6] != b"\x7fELF\x02\x01" {
        return Err(bad());
    }
    let off = u64::from_le_bytes(elf[32..40].try_into().unwrap()) as usize;
    let size = u16::from_le_bytes([elf[54], elf[55]]) as usize;
    let count = u16::from_le_bytes([elf[56], elf[57]]) as usize;
    if size != 56 || off.checked_add(size * count).is_none_or(|end| end > elf.len()) {
        return Err(bad());
    }
    let kind = |elf: &[u8], i: usize| u32::from_le_bytes(elf[off + i * size..][..4].try_into().unwrap());
    if (0..count).any(|i| kind(elf, i) == STACK) {
        return Ok(());
    }
    let i = (0..count).find(|&i| kind(elf, i) == EH_FRAME).ok_or_else(bad)?;
    let h = &mut elf[off + i * size..][..size];
    h.fill(0);
    h[..4].copy_from_slice(&STACK.to_le_bytes());
    h[4] = 6; // read and write
    h[48] = 16; // alignment
    Ok(())
}

/// `game.so` from the generated C. It needs neither the headers nor the development files of the system.
fn build_so(root: &Path, tcc: &Path, gen_c: &Path, dir: &Path) -> Result<(), String> {
    let inc = dir.join("include");
    let so = dir.join(GAME_LIB);
    std::fs::create_dir_all(&inc).map_err(|e| e.to_string())?;
    std::fs::write(inc.join("stdint.h"), include_str!("../android/tcc_include/stdint.h")).map_err(|e| e.to_string())?;
    let mut cmd = Command::new(tcc);
    if let Some(d) = tcc_dir(tcc) {
        cmd.arg(format!("-B{}", d.display()));
    }
    cmd.args(["-shared", "-nostdlib", "-nostdinc", "-Drt_entry=gen_entry", "-Drt_dispatch=gen_dispatch", "-Drt_known=gen_known"]);
    cmd.arg(format!("-I{}", inc.display())).arg(format!("-I{}", root.join("runtime").display())).arg("-o").arg(&so).arg(gen_c);
    let r = cmd.output().map_err(|e| format!("{}: {e}", tcc.display()))?;
    let _ = std::fs::remove_dir_all(&inc);
    if !r.status.success() {
        return Err(format!("compiling failed:\n{}", tail(&String::from_utf8_lossy(&r.stderr))));
    }
    let mut elf = std::fs::read(&so).map_err(|e| e.to_string())?;
    mark_stack_not_executable(&mut elf)?;
    std::fs::write(&so, elf).map_err(|e| e.to_string())
}

/// `game.dll` from the generated C (`gen.c`, in `dir`), with the headers and libraries that come with TinyCC for Windows.
fn build_dll(root: &Path, tcc: &Path, dir: &Path) -> Result<(), String> {
    let rt = root.join("runtime");
    let mut cmd = Command::new(tcc);
    cmd.current_dir(dir).arg("-shared").arg(format!("-I{}", rt.display())).args(["-I.", "-o", GAME_LIB]);
    cmd.arg(rt.join("game_dll.c")).arg(rt.join("play.def"));
    let r = cmd.output().map_err(|e| format!("{}: {e}", tcc.display()))?;
    if !r.status.success() {
        return Err(format!("compiling failed:\n{}", tail(&String::from_utf8_lossy(&r.stderr))));
    }
    let _ = std::fs::remove_file(dir.join("game.def")); // TinyCC writes it next to a DLL
    Ok(())
}

/// The fast way: the precompiled player and, next to it, the generated code as a library, the only thing TinyCC has to compile.
/// `dir` ends with `play`, `game.so` and the package's SDL2 (Windows: `play.exe`, `game.dll` and `SDL2.dll`).
fn assemble(root: &Path, player: &Path, tcc: &Path, gen_c: &Path, dir: &Path) -> Result<(), String> {
    if cfg!(windows) { build_dll(root, tcc, dir)? } else { build_so(root, tcc, gen_c, dir)? }
    let exe = dir.join(exe_name());
    std::fs::copy(player, &exe).map_err(|e| e.to_string())?;
    let own = if cfg!(windows) {
        find_sdl2(root).map(|d| d.join("lib").join("x64").join(SDL_LIB))
    } else {
        let sdl = Path::new("lib").join(SDL_LIB);
        std::env::var_os("GBA_PORT_SDL2").map(PathBuf::from).into_iter().chain([root.join("sdl2")]).map(|d| d.join(&sdl)).find(|p| p.is_file())
    };
    if let Some(p) = own {
        std::fs::copy(p, dir.join(SDL_LIB)).map_err(|e| e.to_string())?; // else, the system's
    }
    let r = Command::new(&exe).arg("--probe").output().map_err(|e| e.to_string())?;
    if !r.status.success() {
        return Err(tail(&String::from_utf8_lossy(&r.stderr)));
    }
    Ok(())
}

/// The folder with a game's own files (`games/<id>/`): C that patches the ROM in memory (`*.c`), `lang/`, an icon.
pub fn game_dir(game: &Game) -> Option<PathBuf> {
    game.profile.parent().map(|p| p.join(&game.id))
}

/// The game's own C files, sorted (none when the game has nothing of its own).
pub fn game_sources(game: &Game) -> Vec<PathBuf> {
    let mut v: Vec<PathBuf> = game_dir(game)
        .and_then(|d| std::fs::read_dir(d).ok())
        .map(|rd| rd.flatten().map(|e| e.path()).filter(|p| p.extension().is_some_and(|x| x == "c")).collect())
        .unwrap_or_default();
    v.sort();
    v
}

/// A C compiler: `GBA_PORT_CC`/`TCC`, the TinyCC of the package (`toolchain/tcc`), `tcc` on the PATH, or one of a
/// sibling checkout while developing.
pub fn find_tcc(root: &Path) -> Option<PathBuf> {
    let name = if cfg!(windows) { "tcc.exe" } else { "tcc" };
    let mut c: Vec<PathBuf> = Vec::new();
    for v in ["GBA_PORT_CC", "TCC"] {
        if let Some(p) = std::env::var_os(v) {
            c.push(PathBuf::from(p));
        }
    }
    c.push(root.join("toolchain").join("tcc").join(name));
    if let Some(parent) = root.parent() {
        if let Ok(rd) = std::fs::read_dir(parent) {
            for e in rd.flatten() {
                c.push(e.path().join("toolchain").join("tcc").join(name));
            }
        }
    }
    c.push(PathBuf::from(name));
    c.into_iter().find(|p| Command::new(p).arg("-v").output().is_ok_and(|o| o.status.success()))
}

/// The SDL2 development files (`include/`, `lib/x64/SDL2.dll`): `GBA_PORT_SDL2`, `sdl2/` of the package, or a sibling checkout's.
pub fn find_sdl2(root: &Path) -> Option<PathBuf> {
    let ok = |p: &Path| p.join("include").is_dir() && (p.join("lib").join("x64").join("SDL2.dll").is_file() || !cfg!(windows));
    let mut c: Vec<PathBuf> = Vec::new();
    if let Some(p) = std::env::var_os("GBA_PORT_SDL2") {
        c.push(PathBuf::from(p));
    }
    c.push(root.join("sdl2"));
    if let Some(parent) = root.parent() {
        if let Ok(rd) = std::fs::read_dir(parent) {
            for e in rd.flatten() {
                c.push(e.path().join("sdl2"));
            }
        }
    }
    if !cfg!(windows) {
        c.push(PathBuf::from("/usr")); // libsdl2-dev: /usr/include/SDL2
    }
    c.into_iter().find(|p| ok(p) && (cfg!(windows) || p.join("include").join("SDL2").join("SDL.h").is_file() || p.join("include").join("SDL.h").is_file()))
}

/// Linux: the SDL2 shared library to link and load: `lib/libSDL2-2.0.so.0` of the package (`sdl`), or the system's.
fn sdl_library(sdl: &Path) -> Option<PathBuf> {
    let name = "libSDL2-2.0.so.0";
    let mut c = vec![sdl.join("lib").join(name)];
    for d in ["/usr/lib/x86_64-linux-gnu", "/usr/lib64", "/usr/lib", "/usr/lib/aarch64-linux-gnu", "/lib/x86_64-linux-gnu"] {
        c.push(Path::new(d).join(name));
    }
    c.into_iter().find(|p| p.is_file())
}

#[cfg(unix)]
fn symlink(from: &Path, to: &Path) -> std::io::Result<()> {
    std::os::unix::fs::symlink(from, to)
}
#[cfg(not(unix))]
fn symlink(_from: &Path, _to: &Path) -> std::io::Result<()> {
    Ok(())
}

/// TinyCC's own files (`libtcc1.a`, `include/`): `lib/tcc/` next to the package's `tcc`, to pass as `-B`.
fn tcc_dir(tcc: &Path) -> Option<PathBuf> {
    let d = tcc.parent()?.join("lib").join("tcc");
    d.join("libtcc1.a").is_file().then_some(d)
}

fn tail(s: &str) -> String {
    let lines: Vec<&str> = s.lines().collect();
    lines[lines.len().saturating_sub(12)..].join("\n")
}

pub struct Options {
    pub rom: PathBuf,
    pub root: PathBuf,
    pub engine: PathBuf,
    pub games_dir: PathBuf,
    pub cache: PathBuf,
}

/// Builds the game for `rom` if the cache does not hold it already; returns the player's path.
pub fn build(o: &Options, ui: &dyn Ui) -> Result<(PathBuf, Game), Failure> {
    let rom = Rom::load(&o.rom.to_string_lossy()).map_err(|m| Failure { code: EXIT_FAILED, message: m })?;
    let crc = crc32(&rom.data);
    let games = load_games(&o.games_dir);
    if games.is_empty() {
        return fail(EXIT_UNKNOWN_ROM, format!("no game profiles (games/*.toml) in {}", o.games_dir.display()));
    }
    let Some(game) = identify(&games, crc) else {
        let list: Vec<String> = games.iter().map(|g| format!("  {} (CRC32 {:08X})", g.title, g.crc32)).collect();
        return fail(EXIT_UNKNOWN_ROM, format!("{}: unknown ROM (CRC32 {crc:08X}). Supported games:\n{}", o.rom.display(), list.join("\n")));
    };
    let dir = o.cache.join(format!("{}-{:08x}-{}", game.id, crc, version_tag(&o.root, &o.engine, game)));
    let exe = dir.join(exe_name());
    if exe.is_file() {
        return Ok((exe, game.clone()));
    }
    ui.status(&format!("Preparing {} (only the first time)...", game.title));
    let Some(tcc) = find_tcc(&o.root) else {
        return fail(EXIT_NO_TOOLCHAIN, "no C compiler found (looked for toolchain/tcc/tcc, GBA_PORT_CC and tcc on the PATH)");
    };
    let player = prebuilt_player(&o.root, game);
    let sdl = find_sdl2(&o.root);
    if sdl.is_none() && player.is_none() {
        return fail(EXIT_NO_TOOLCHAIN, "SDL2 development files not found (sdl2/ next to the program, or GBA_PORT_SDL2)");
    }
    let tmp = o.cache.join(format!("build-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&tmp);
    if let Err(e) = std::fs::create_dir_all(&tmp) {
        return fail(EXIT_FAILED, format!("{}: {e}", tmp.display()));
    }
    let result = (|| -> Result<(), String> {
        let gen_c = tmp.join("gen.c");
        ui.status("Translating the game to C...");
        let out = Command::new(&o.engine)
            .args(["gen"]).arg(&o.rom).arg(&gen_c).arg("--pointers").arg("--profile").arg(&game.profile)
            .output().map_err(|e| format!("{}: {e}", o.engine.display()))?;
        if !out.status.success() {
            return Err(format!("generating the C failed:\n{}", tail(&String::from_utf8_lossy(&out.stderr))));
        }
        if let Some(p) = &player {
            ui.status("Compiling (a few seconds)...");
            match assemble(&o.root, p, &tcc, &gen_c, &tmp) {
                Ok(()) => {
                    std::fs::remove_file(&gen_c).ok(); // generated from the ROM: not kept
                    return Ok(());
                }
                Err(e) => ui.status(&format!("The precompiled player does not work here ({}); building everything...", e.trim())),
            }
            for f in [GAME_LIB, exe_name(), SDL_LIB] {
                let _ = std::fs::remove_file(tmp.join(f));
            }
        }
        let sdl = sdl.ok_or("SDL2 development files not found (sdl2/ next to the program, or GBA_PORT_SDL2)")?;
        let dll_src = sdl.join("lib").join("x64").join("SDL2.dll");
        if cfg!(windows) {
            std::fs::copy(&dll_src, tmp.join("SDL2.dll")).map_err(|e| format!("SDL2.dll: {e}"))?;
            let r = Command::new(&tcc).arg("-impdef").arg("SDL2.dll").current_dir(&tmp).output().map_err(|e| e.to_string())?;
            if !r.status.success() {
                return Err(format!("tcc -impdef failed:\n{}", tail(&String::from_utf8_lossy(&r.stderr))));
            }
        }
        let mut rpath: Option<PathBuf> = None;
        if !cfg!(windows) {
            let lib = sdl_library(&sdl).ok_or("libSDL2-2.0.so.0 not found (install SDL2, e.g. libsdl2-2.0-0)")?;
            symlink(&lib, &tmp.join("libSDL2.so")).map_err(|e| format!("libSDL2.so: {e}"))?;
            rpath = lib.parent().map(|p| p.to_path_buf());
        }
        ui.status("Compiling (a few seconds)...");
        let rt = o.root.join("runtime");
        let mut cmd = Command::new(&tcc);
        cmd.arg(format!("-I{}", rt.display())).arg(format!("-I{}", sdl.join("include").display())).arg(format!("-I{}", sdl.join("include").join("SDL2").display()));
        if !cfg!(windows) {
            cmd.arg("-DSDL_DISABLE_IMMINTRIN_H"); // TinyCC has no immintrin.h; the player does not use SIMD
        }
        if let Some(d) = tcc_dir(&tcc) {
            cmd.arg(format!("-B{}", d.display()));
        }
        if let Some(r) = &rpath {
            cmd.arg(format!("-Wl,-rpath={}", r.display()));
        }
        cmd.arg(format!("-L{}", tmp.display())).arg("-o").arg(tmp.join(exe_name())).arg(&gen_c);
        for f in RUNTIME {
            cmd.arg(rt.join(f));
        }
        cmd.args(game_defines(game)).args(game_sources(game));
        cmd.arg("-lSDL2");
        if !cfg!(windows) {
            cmd.args(["-lm", "-ldl", "-lpthread"]);
        }
        let r = cmd.output().map_err(|e| format!("{}: {e}", tcc.display()))?;
        if !r.status.success() {
            return Err(format!("compiling failed:\n{}", tail(&String::from_utf8_lossy(&r.stderr))));
        }
        std::fs::remove_file(&gen_c).ok(); // generated from the ROM: not kept
        Ok(())
    })();
    match result {
        Ok(()) => {
            let _ = std::fs::remove_dir_all(&dir);
            if let Err(e) = std::fs::rename(&tmp, &dir) {
                return fail(EXIT_FAILED, format!("{}: {e}", dir.display()));
            }
            Ok((exe, game.clone()))
        }
        Err(e) => {
            let _ = std::fs::remove_dir_all(&tmp);
            fail(EXIT_BUILD_FAILED, e)
        }
    }
}

/// Builds if needed, remembers the ROM and plays it, waiting for the game to end. Returns the exit code.
pub fn run(o: &Options, launch: bool, game_args: &[String], ui: &dyn Ui) -> i32 {
    let (player, game) = match build(o, ui) {
        Ok(p) => p,
        Err(f) => {
            ui.error(&f.message);
            return f.code;
        }
    };
    if !launch {
        println!("{}", player.display());
        return 0;
    }
    remember_rom(&o.cache, &o.rom);
    ui.launching();
    let saves = saves_dir(o);
    let _ = std::fs::create_dir_all(&saves);
    match Command::new(&player).arg(&o.rom).arg("--saves").arg(&saves).arg("--title").arg(&game.title)
        .arg("--game-dir").arg(game_dir(&game).unwrap_or_default())
        .arg("--language").arg(std::env::var("GBA_PORT_LANGUAGE").unwrap_or_default())
        .args(theme_args(&game))
        .args(game_args).status() {
        Ok(s) => s.code().unwrap_or(EXIT_FAILED),
        Err(e) => {
            ui.error(&format!("{}: {e}", player.display()));
            EXIT_FAILED
        }
    }
}

/// The look of the player's menu from `[launcher]` of the profile: `--brand NAME --theme BG,PANEL,GOLD,INK` (RRGGBB).
fn theme_args(game: &Game) -> Vec<String> {
    let Ok(text) = std::fs::read_to_string(&game.profile) else { return Vec::new() };
    brand_args(&crate::launcher::parse_brand(&text, game.profile.parent().unwrap_or(Path::new("."))))
}

pub fn brand_args(b: &crate::launcher::Brand) -> Vec<String> {
    let rgb = |c: u32| format!("{:02X}{:02X}{:02X}", c & 0xFF, (c >> 8) & 0xFF, (c >> 16) & 0xFF); // 0x00BBGGRR to RRGGBB
    let t = b.theme;
    vec!["--brand".into(), b.name.clone(), "--theme".into(), format!("{},{},{},{}", rgb(t.bg), rgb(t.panel), rgb(t.gold), rgb(t.ink))]
}

/// The languages of the game's text the player offers, in the order of its menu: (`language=` code in config.ini, name).
pub const GAME_LANGUAGES: &[(&str, &str)] = &[("", "English"), ("es", "Espa\u{f1}ol")];

/// The index into `GAME_LANGUAGES` of the `language=` line of `config.ini` in the saves folder (0 when there is none).
pub fn config_language(saves: &Path) -> usize {
    let text = std::fs::read_to_string(saves.join("config.ini")).unwrap_or_default();
    let code = text.lines().find_map(|l| l.trim().strip_prefix("language=")).unwrap_or("").trim().to_string();
    GAME_LANGUAGES.iter().position(|(c, _)| *c == code).unwrap_or(0)
}

/// Writes the `language=` line of `config.ini` (the other lines stay); the player reads it when it starts.
pub fn set_config_language(saves: &Path, index: usize) {
    let code = GAME_LANGUAGES.get(index).map(|l| l.0).unwrap_or("");
    let _ = std::fs::create_dir_all(saves);
    let path = saves.join("config.ini");
    let text = std::fs::read_to_string(&path).unwrap_or_default();
    let mut out: Vec<String> = text.lines().filter(|l| !l.trim().starts_with("language=")).map(String::from).collect();
    out.insert(out.iter().take_while(|l| l.starts_with('#')).count(), format!("language={code}"));
    let _ = std::fs::write(&path, out.join("\n") + "\n");
}

/// Where saves and save states go: `saves/` next to the profiles (so, next to the program in a package), or in the
/// cache when that folder cannot be written.
pub fn saves_dir(o: &Options) -> PathBuf {
    let beside = std::path::absolute(&o.games_dir).unwrap_or_else(|_| o.games_dir.clone()).parent().map(|p| p.join("saves"));
    if let Some(d) = beside {
        let ok = std::fs::create_dir_all(&d).is_ok() && {
            let probe = d.join(".write-test");
            let w = std::fs::write(&probe, b"").is_ok();
            let _ = std::fs::remove_file(&probe);
            w
        };
        if ok {
            return d;
        }
    }
    o.cache.join("saves")
}

/// Where the ROM dialog opens: the folder of the remembered ROM.
pub fn start_dir(cache: &Path) -> PathBuf {
    let p = PathBuf::from(std::fs::read_to_string(cache.join("last-rom.txt")).unwrap_or_default().trim());
    p.parent().map(Path::to_path_buf).unwrap_or_default()
}

pub fn remember_rom(cache: &Path, rom: &Path) {
    let _ = std::fs::create_dir_all(cache);
    let _ = std::fs::write(cache.join("last-rom.txt"), rom.to_string_lossy().as_bytes());
}

pub fn recalled_rom(cache: &Path) -> Option<PathBuf> {
    let p = PathBuf::from(std::fs::read_to_string(cache.join("last-rom.txt")).ok()?.trim());
    p.is_file().then_some(p)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn language_line_of_config_ini() {
        let dir = std::env::temp_dir().join(format!("gba-port-cfg-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        assert_eq!(config_language(&dir), 0);
        set_config_language(&dir, 1);
        assert_eq!(config_language(&dir), 1);
        // the other lines and the header comment stay, and there is only one language line
        std::fs::write(dir.join("config.ini"), "# header
language=es
volume=60
").unwrap();
        set_config_language(&dir, 0);
        let t = std::fs::read_to_string(dir.join("config.ini")).unwrap();
        assert_eq!(t, "# header
language=
volume=60
");
        assert_eq!(config_language(&dir), 0);
        let _ = std::fs::remove_dir_all(&dir);
    }
    #[test]
    fn stack_mark() {
        // a header with two segments: one of code and the unwinding tables
        let mut elf = vec![0u8; 64 + 2 * 56];
        elf[..6].copy_from_slice(b"\x7fELF\x02\x01");
        elf[32] = 64;
        elf[54] = 56;
        elf[56] = 2;
        elf[64] = 1;
        assert!(mark_stack_not_executable(&mut elf.clone()).is_err()); // nothing to turn into the mark
        elf[120..124].copy_from_slice(&0x6474_E550u32.to_le_bytes());
        mark_stack_not_executable(&mut elf).unwrap();
        assert_eq!((elf[64], &elf[120..124], elf[124]), (1, &0x6474_E551u32.to_le_bytes()[..], 6));
        let again = elf.clone();
        mark_stack_not_executable(&mut elf).unwrap();
        assert_eq!(elf, again);
        assert!(mark_stack_not_executable(&mut elf[..100]).is_err());
    }
    #[test]
    fn a_player_made_from_other_sources_is_not_used() {
        let root = std::env::temp_dir().join(format!("gba-port-player-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let g = parse_game("[game]\nid = \"x\"\ntitle = \"X\"\ncrc32 = \"1\"\n", &root.join("games/x.toml")).unwrap();
        std::fs::create_dir_all(root.join("runtime")).unwrap();
        std::fs::create_dir_all(root.join("player/x")).unwrap();
        std::fs::write(root.join("runtime/gba_ppu.c"), "a").unwrap();
        std::fs::write(root.join("player/x").join(exe_name()), "").unwrap();
        assert!(prebuilt_player(&root, &g).is_none());
        std::fs::write(root.join("player/x/tag"), format!("{:08x}\n", crc32(&player_sources(&root, &g)))).unwrap();
        assert_eq!(prebuilt_player(&root, &g).is_some(), HAS_PLAYER);
        std::fs::write(root.join("runtime/gba_ppu.c"), "b").unwrap();
        assert!(prebuilt_player(&root, &g).is_none());
        let _ = std::fs::remove_dir_all(&root);
    }
    #[test]
    fn game_header() {
        let t = "[game]\nid = \"x\"\ntitle = \"X Game\"\ncrc32 = \"ABCEBBB1\"  # c\n[[overlay]]\nid = \"no\"\n";
        let g = parse_game(t, Path::new("games/x.toml")).unwrap();
        assert_eq!((g.id.as_str(), g.title.as_str(), g.crc32), ("x", "X Game", 0xABCEBBB1));
        assert!(identify(&[g], 0xABCEBBB1).is_some());
    }
    #[test]
    fn no_game_section() {
        assert!(parse_game("[roots]\nfile=\"a\"\n", Path::new("a.toml")).is_none());
    }
}
