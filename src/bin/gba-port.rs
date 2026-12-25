//! `gba-port`: identifies the game, builds it the first time (cached) and plays it.
//!   gba-port                          the launcher window (Windows): choose the ROM once, then Play
//!                                     (the same on Linux without a terminal or with --launcher; the player draws it, and
//!                                     when it cannot, zenity/kdialog dialogs; `--choose-rom` asks for another ROM)
//!   gba-port <rom.gba> [--games DIR] [--cache DIR] [--no-launch] [--choose-rom] [--launcher] [--language es|en|default] [-- <player args>]
//!   gba-port --build-player [--games DIR]   makes player/<id>/play with the C compiler of the machine (Windows: MinGW-w64 gcc; for packages)
//! Without a ROM in a terminal it plays the last one. Exit codes: 0 ok, 1 failed, 2 usage, 3 unknown ROM,
//! 4 no compiler or SDL2, 5 build failed.
//! On Windows the program belongs to the windows subsystem (no console on a double click); started from a terminal it
//! takes that terminal's console, so messages and exit codes are the usual ones.
#![cfg_attr(windows, windows_subsystem = "windows")]
use gba_recomp::port::{self, ConsoleUi, Options};
use std::path::PathBuf;

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    #[cfg(windows)]
    let console = gba_recomp::launcher_win::attach_console();
    #[cfg(not(windows))]
    let console = true;

    if args.iter().any(|a| a == "--update") {
        std::process::exit(update_from_console());
    }
    let mut rom: Option<PathBuf> = None;
    let (mut games, mut cache, mut launch) = (None, None, true);
    let mut game_args: Vec<String> = Vec::new();
    let mut language: Option<String> = None;
    let mut choose = false;
    let mut build_player = false;
    let mut window = false;
    let mut it = args.iter();
    while let Some(a) = it.next() {
        match a.as_str() {
            "--games" => games = it.next().map(PathBuf::from),
            "--cache" => cache = it.next().map(PathBuf::from),
            "--no-launch" => launch = false,
            "--language" => language = it.next().cloned(),
            "--choose-rom" => choose = true,
            "--build-player" => build_player = true,
            "--launcher" => window = true,
            "--" => game_args.extend(it.by_ref().cloned()),
            "-h" | "--help" => usage(),
            s if s.starts_with('-') => usage(),
            s => rom = Some(PathBuf::from(s)),
        }
    }
    #[cfg(not(all(unix, not(target_os = "macos"))))]
    let _ = (choose, window); // only Linux uses them
    let exe = std::env::current_exe().unwrap_or_default();
    let Some(root) = port::root_dir(&exe) else {
        eprintln!("error: runtime/ not found next to the program");
        std::process::exit(1)
    };
    let cache = cache.unwrap_or_else(port::cache_dir);
    // the player keeps the language in config.ini (the menu's Language row); the flag only sets it for this and later runs
    if let Some(l) = &language {
        game_args.push("--language".into());
        game_args.push(if l == "default" { "en".into() } else { l.clone() });
    }
    // the profiles: --games, else games/ of the current folder, else games/ of the package
    let games_dir = games.unwrap_or_else(|| {
        let cwd = PathBuf::from("games");
        if cwd.is_dir() { cwd } else { root.join("games") }
    });
    if build_player {
        let games = port::load_games(&games_dir);
        for g in &games {
            match port::build_player(&root, g) {
                Ok(p) => println!("{}", p.display()),
                Err(e) => {
                    eprintln!("error: {}: {e}", g.id);
                    std::process::exit(1)
                }
            }
        }
        std::process::exit(if games.is_empty() { 1 } else { 0 });
    }
    let engine = exe.with_file_name(if cfg!(windows) { "gba-recomp.exe" } else { "gba-recomp" });

    #[cfg(windows)]
    {
        use gba_recomp::launcher_win::{self, Setup};
        let brand = gba_recomp::launcher::brand_for(&games_dir, &cache);
        let setup = Setup { root: root.clone(), engine: engine.clone(), games_dir: games_dir.clone(), brand };
        // no terminal and no ROM: the launcher; no terminal and a ROM (dropped on the icon): build and play with a window only when there is something to say
        if !console {
            match rom {
                None => std::process::exit(launcher_win::run_launcher(setup, &cache)),
                Some(r) => std::process::exit(launcher_win::run_rom(setup, r, &cache, launch, &game_args)),
            }
        }
    }

    // Linux without a terminal (a double click or a .desktop file), or with no ROM to play yet: the launcher window
    #[cfg(all(unix, not(target_os = "macos")))]
    if rom.is_none() && launch && (window || gba_recomp::launcher_linux::without_terminal() || port::recalled_rom(&cache).is_none()) {
        use gba_recomp::launcher_window::{self, Setup};
        let install_dir = exe.parent().map(PathBuf::from).unwrap_or_default();
        let s = Setup { root: root.clone(), engine: engine.clone(), games_dir: games_dir.clone(), cache: cache.clone(), install_dir, game_args: game_args.clone(), choose };
        if let Some(code) = launcher_window::run(&s) {
            std::process::exit(code);
        }
    }

    // no window, or a ROM dropped on the icon: the desktop's own dialogs (zenity or kdialog)
    #[cfg(all(unix, not(target_os = "macos")))]
    if console && gba_recomp::launcher_linux::without_terminal() {
        use gba_recomp::launcher_linux as ll;
        if let Some(tool) = ll::find_tool() {
            let lang = ll::lang_from_env();
            let recalled = port::recalled_rom(&cache);
            let rom = match rom {
                Some(r) => r,
                None => match recalled.clone().filter(|_| !choose) {
                    Some(r) => r,
                    None => match ll::pick_rom(tool, lang, &ll::start_dir(recalled.as_deref())) {
                        Some(r) => r,
                        None => std::process::exit(0), // closed the dialog
                    },
                },
            };
            let ui = ll::DialogUi::new(tool, lang);
            let o = Options { rom, root, engine, games_dir, cache };
            let code = port::run(&o, launch, &game_args, &ui);
            drop(ui);
            std::process::exit(code);
        }
    }

    let Some(rom) = rom.or_else(|| port::recalled_rom(&cache)) else { usage() };
    let o = Options { rom, root, engine, games_dir, cache };
    std::process::exit(port::run(&o, launch, &game_args, &ConsoleUi));
}

/// `gba-port --update`: asks for the latest release and installs it over this installation (what the launcher does with
/// its check box on, without the window). Needs `update.info` next to the program.
fn update_from_console() -> i32 {
    use gba_recomp::update;
    let exe = std::env::current_exe().unwrap_or_default();
    let dir = exe.parent().map(|p| p.to_path_buf()).unwrap_or_default();
    let Some(info) = update::read_info(&dir) else {
        eprintln!("error: this installation does not update itself (no update.info)");
        return 1;
    };
    match update::check(&port::cache_dir(), &info, true) {
        update::Outcome::Available { tag, .. } => {
            eprintln!("version {tag} is available (installed {}); installing...", info.version);
            match update::install(&info, &dir, &port::cache_dir().join("update-work")) {
                Ok(v) => { eprintln!("updated to {v}"); 0 }
                Err(e) => { eprintln!("error: {e}"); 1 }
            }
        }
        update::Outcome::UpToDate | update::Outcome::Skipped => { eprintln!("up to date ({})", info.version); 0 }
        update::Outcome::Failed(e) => { eprintln!("error: {e}"); 1 }
    }
}

fn usage() -> ! {
    eprintln!("gba-port [<rom.gba>] [--games DIR] [--cache DIR] [--no-launch] [--choose-rom] [--launcher] [--language es|en|default] [-- <player args>]\n  without a ROM, plays the last one (the launcher window opens when there is no terminal, with --launcher or, on Linux, the first time)");
    std::process::exit(2)
}
