//! The launcher window of Linux. The precompiled player draws it (`play --launcher`, `runtime/play_launcher.h`: it already
//! has SDL2 and the look of the game) and this side holds the texts and decides: the two talk in lines over pipes, so a
//! build or a download never freezes the window. Without a player that opens it, `gba-port` falls back to the dialogs of
//! `launcher_linux`.

use crate::launcher::{self, text, Brand, Key, Lang, Screen};
use crate::port::{self, Options, Ui};
use crate::{launcher_linux as ll, update};
use std::cell::{Cell, RefCell};
use std::io::{BufRead, BufReader, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::mpsc::{channel, Receiver, Sender};
use std::time::Duration;

/// What the main loop waits for.
enum Msg {
    /// A line of the window (`ready`, `main`, `drop <path>`...).
    Window(String),
    /// The window is gone.
    Gone,
    Checked(update::Outcome),
    Installed(Result<String, String>),
}

pub struct Setup {
    pub root: PathBuf,
    pub engine: PathBuf,
    pub games_dir: PathBuf,
    pub cache: PathBuf,
    /// The folder of the program (`update.info`, and what an update replaces).
    pub install_dir: PathBuf,
    pub game_args: Vec<String>,
    /// Start by asking for the ROM (`--choose-rom`).
    pub choose: bool,
}

/// The third button of a screen has a different job in each: skipping a version or copying an error.
#[derive(Clone, Debug, PartialEq, Eq)]
enum View {
    Of(Screen),
    Update(String),
}

/// A field of a line: tabs and line breaks are the marks of the protocol.
fn field(s: &str) -> String {
    s.trim_end().replace('\t', "    ").replace("\r\n", "\n").replace(['\n', '\r'], "\x1f")
}

/// A label as the plates write it: capitals and no dots.
fn plate(s: &str) -> String {
    s.trim_end_matches('.').to_uppercase()
}

fn screen_line(v: &View, lang: Lang, current: &str) -> String {
    let t = |k| text(lang, k);
    let (kind, msg, labels) = match v {
        View::Of(Screen::Pick) => ("info", format!("{}\n{}", t(Key::PickPrompt), t(Key::DropHint)), [plate(t(Key::PickAction)), String::new(), String::new()]),
        View::Of(Screen::Ready(rom)) => ("info", format!("ROM: {}", launcher::rom_label(rom)), [plate(t(Key::PlayAction)), plate(t(Key::ChangeAction)), String::new()]),
        View::Of(Screen::Busy(m)) | View::Of(Screen::Ask(m)) => ("busy", m.clone(), Default::default()),
        View::Of(Screen::Failed { title, detail }) => ("error", format!("{title}\n\n{detail}"), [plate(t(Key::ChooseAnother)), plate(t(Key::Back)), plate(t(Key::CopyDetail))]),
        View::Update(tag) => (
            "info",
            t(Key::UpdateOffer).replace("{tag}", tag).replace("{current}", current),
            [plate(t(Key::UpdateNow)), plate(t(Key::UpdateLater)), plate(t(Key::UpdateSkip))],
        ),
    };
    format!("screen\t{kind}\t{}\t{}\t{}\t{}", field(&msg), labels[0], labels[1], labels[2])
}

/// The pipe to the window. A window that closed shows as `Msg::Gone`, so a failed write is not an error here.
struct Pipe(RefCell<ChildStdin>);

impl Pipe {
    fn send(&self, line: &str) {
        let mut p = self.0.borrow_mut();
        let _ = writeln!(p, "{line}").and_then(|()| p.flush());
    }
}

/// The progress of a build in the window; the errors are kept for the screen that explains them.
struct WindowUi<'a> {
    pipe: &'a Pipe,
    lang: Lang,
    errors: RefCell<Vec<String>>,
    launched: Cell<bool>,
}

impl Ui for WindowUi<'_> {
    fn status(&self, _msg: &str) {
        let v = View::Of(Screen::Busy(text(self.lang, Key::FirstBuild).to_string()));
        self.pipe.send(&screen_line(&v, self.lang, ""));
    }
    fn error(&self, msg: &str) {
        self.errors.borrow_mut().push(msg.to_string());
    }
    fn launching(&self) {
        self.launched.set(true);
        self.pipe.send("hide");
    }
}

/// The player that draws the window: the precompiled one of the package, or the one a build left in the cache.
fn find_player(s: &Setup) -> Option<PathBuf> {
    let games = port::load_games(&s.games_dir);
    if let Some(p) = games.iter().find_map(|g| port::prebuilt_player(&s.root, g)) {
        return Some(p);
    }
    let mut built: Vec<(std::time::SystemTime, PathBuf)> = std::fs::read_dir(&s.cache)
        .ok()?
        .flatten()
        .filter(|e| games.iter().any(|g| e.file_name().to_string_lossy().starts_with(&format!("{}-", g.id))))
        .map(|e| e.path().join(port::exe_name()))
        .filter_map(|p| Some((p.metadata().ok()?.modified().ok()?, p)))
        .collect();
    built.sort();
    built.pop().map(|(_, p)| p)
}

/// Opens the window and waits until it says it is there. `None` when it cannot (no player, no screen, an old player).
fn open(s: &Setup, brand: &Brand, tx: &Sender<Msg>, rx: &Receiver<Msg>) -> Option<(Child, Pipe)> {
    let mut cmd = Command::new(find_player(s)?);
    cmd.arg("--launcher").arg("--title").arg(&brand.title).args(port::brand_args(brand));
    if let Some(g) = port::load_games(&s.games_dir).iter().find(|g| g.crc32 == brand.crc32) {
        cmd.arg("--game-dir").arg(port::game_dir(g)?);
    }
    for (var, flag) in [("GBA_PORT_LAUNCHER_SHOT", "--launcher-shot"), ("GBA_PORT_LAUNCHER_SCRIPT", "--launcher-script")] {
        if let Some(v) = std::env::var_os(var) {
            cmd.arg(flag).arg(v); // tests and screenshots
        }
    }
    let sdl = s.root.join("sdl2").join("lib"); // the package's SDL2, as the system may have none
    if sdl.is_dir() {
        let old = std::env::var_os("LD_LIBRARY_PATH").unwrap_or_default();
        let dirs = [sdl].into_iter().chain(std::env::split_paths(&old).filter(|p| !p.as_os_str().is_empty()));
        cmd.env("LD_LIBRARY_PATH", std::env::join_paths(dirs).ok()?);
    }
    let mut child = cmd.stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::null()).spawn().ok()?;
    let (stdin, stdout) = (child.stdin.take()?, child.stdout.take()?);
    let tx = tx.clone();
    std::thread::spawn(move || {
        for l in BufReader::new(stdout).lines().map_while(Result::ok) {
            if tx.send(Msg::Window(l)).is_err() {
                return;
            }
        }
        let _ = tx.send(Msg::Gone);
    });
    match rx.recv_timeout(Duration::from_secs(10)) {
        Ok(Msg::Window(l)) if l == "ready" => Some((child, Pipe(RefCell::new(stdin)))),
        _ => {
            let _ = child.kill();
            let _ = child.wait();
            while rx.try_recv().is_ok() {}
            None
        }
    }
}

/// The language to open with: the game's when it was chosen before, else the desktop's.
fn first_lang(saves: &Path) -> Lang {
    let chosen = std::fs::read_to_string(saves.join("config.ini")).is_ok_and(|t| t.lines().any(|l| l.trim().starts_with("language=")));
    match (chosen, port::config_language(saves)) {
        (true, 0) => Lang::En,
        (true, _) => Lang::Es,
        _ => ll::lang_from_env(),
    }
}

fn save_lang(saves: &Path, lang: Lang) {
    port::set_config_language(saves, if lang == Lang::Es { 1 } else { 0 });
}

struct Window<'a> {
    s: &'a Setup,
    pipe: Pipe,
    lang: Lang,
    view: View,
    saves: PathBuf,
    info: Option<update::Info>,
    status: String,
    tx: Sender<Msg>,
}

impl Window<'_> {
    fn options(&self, rom: PathBuf) -> Options {
        Options { rom, root: self.s.root.clone(), engine: self.s.engine.clone(), games_dir: self.s.games_dir.clone(), cache: self.s.cache.clone() }
    }

    fn show(&mut self, v: View) {
        self.view = v;
        self.draw();
    }

    fn draw(&self) {
        let current = self.info.as_ref().map_or("", |i| i.version.as_str());
        self.pipe.send(&format!("lang\t{}", if self.lang == Lang::Es { "ES" } else { "EN" }));
        match &self.info {
            Some(i) => {
                let on = update::load_settings(&self.s.cache).check;
                self.pipe.send(&format!("foot\t{}\t{}\tv{}\t{}", text(self.lang, Key::UpdateCheckbox), on as u8, i.version, field(&self.status)));
            }
            None => self.pipe.send(&format!("foot\t\t0\t\t{}", field(&self.status))),
        }
        self.pipe.send(&screen_line(&self.view, self.lang, current));
    }

    /// The screen of rest: Play when there is a ROM, else the choice.
    fn home(&mut self) {
        self.show(View::Of(launcher::first_screen(&self.s.cache)));
    }

    fn check(&self, force: bool) {
        if let Some(info) = self.info.clone() {
            let (tx, cache) = (self.tx.clone(), self.s.cache.clone());
            std::thread::spawn(move || {
                let _ = tx.send(Msg::Checked(update::check(&cache, &info, force)));
            });
        }
    }

    fn choose(&mut self) -> Option<i32> {
        let Some(tool) = ll::find_tool() else {
            self.status = text(self.lang, Key::NoDialog).into();
            self.draw();
            return None;
        };
        let start = ll::start_dir(port::recalled_rom(&self.s.cache).as_deref());
        match ll::pick_rom(tool, self.lang, &start) {
            Some(rom) => self.play(rom),
            None => None,
        }
    }

    /// Builds and plays. The code to leave with when the game ended well; else the window says what happened.
    fn play(&mut self, rom: PathBuf) -> Option<i32> {
        self.status.clear();
        self.show(View::Of(Screen::Busy(text(self.lang, Key::Working).into())));
        save_lang(&self.saves, self.lang);
        let ui = WindowUi { pipe: &self.pipe, lang: self.lang, errors: Default::default(), launched: Cell::new(false) };
        let code = port::run(&self.options(rom), true, &self.s.game_args, &ui);
        if code == 0 {
            return Some(0);
        }
        let screen = if ui.launched.get() { launcher::game_failed(self.lang, code) } else { launcher::failed(self.lang, code, &ui.errors.borrow().join("\n")) };
        self.pipe.send("show");
        self.show(View::Of(screen));
        None
    }

    /// A line of the window; the exit code when it is time to leave.
    fn event(&mut self, line: &str) -> Option<i32> {
        if let Some(path) = line.strip_prefix("drop\t") {
            return if matches!(self.view, View::Of(Screen::Busy(_))) { None } else { self.play(PathBuf::from(path)) };
        }
        match (line, self.view.clone()) {
            ("close", _) => return Some(0),
            ("lang", v) => {
                self.lang = if self.lang == Lang::Es { Lang::En } else { Lang::Es };
                self.status.clear();
                save_lang(&self.saves, self.lang);
                self.show(v);
            }
            ("check", _) => {
                let on = !update::load_settings(&self.s.cache).check;
                update::set_check(&self.s.cache, on);
                self.status.clear();
                if on {
                    self.check(true);
                }
                self.draw();
            }
            ("main", View::Of(Screen::Ready(rom))) => return self.play(rom),
            ("main", View::Of(Screen::Pick | Screen::Failed { .. })) | ("second", View::Of(Screen::Ready(_))) => return self.choose(),
            ("second", View::Of(Screen::Failed { .. })) => self.home(),
            ("third", View::Of(Screen::Failed { title, detail })) => {
                self.pipe.send(&format!("copy\t{}", field(&format!("{title}\n{detail}"))));
                self.status = text(self.lang, Key::Copied).into();
                self.draw();
            }
            ("main", View::Update(_)) => {
                self.show(View::Of(Screen::Busy(text(self.lang, Key::Updating).into())));
                if let Some(info) = self.info.clone() {
                    let (tx, dir, work) = (self.tx.clone(), self.s.install_dir.clone(), self.s.cache.join("update-work"));
                    std::thread::spawn(move || {
                        let _ = tx.send(Msg::Installed(update::install(&info, &dir, &work)));
                    });
                }
            }
            ("second", View::Update(_)) => self.home(),
            ("third", View::Update(tag)) => {
                update::skip(&self.s.cache, &tag);
                self.home();
            }
            _ => {}
        }
        None
    }

    fn checked(&mut self, o: update::Outcome) {
        let k = match o {
            update::Outcome::Available { tag, .. } => {
                if matches!(self.view, View::Of(Screen::Pick | Screen::Ready(_))) {
                    self.show(View::Update(tag));
                }
                return;
            }
            update::Outcome::Failed(_) => Key::UpdateUnreachable,
            _ => Key::UpdateUpToDate,
        };
        if update::load_settings(&self.s.cache).check {
            self.status = text(self.lang, k).into();
            self.draw();
        }
    }
}

/// The launcher. `None` when the window could not be opened: the caller has the dialogs.
pub fn run(s: &Setup) -> Option<i32> {
    let (tx, rx) = channel();
    let brand = launcher::brand_for(&s.games_dir, &s.cache);
    let (mut child, pipe) = open(s, &brand, &tx, &rx)?;
    let mut w = Window { s, pipe, lang: Lang::En, view: View::Of(Screen::Pick), saves: PathBuf::new(), info: update::read_info(&s.install_dir), status: String::new(), tx };
    w.saves = port::saves_dir(&w.options(PathBuf::new()));
    w.lang = first_lang(&w.saves);
    w.home();
    if w.info.is_some() {
        update::clean_old(&s.install_dir);
        if update::load_settings(&s.cache).check {
            w.check(false);
        }
    }
    let mut code = if s.choose { w.choose() } else { None };
    while code.is_none() {
        match rx.recv() {
            Ok(Msg::Window(l)) => code = w.event(&l),
            Ok(Msg::Gone) | Err(_) => code = Some(0),
            Ok(Msg::Checked(o)) => w.checked(o),
            Ok(Msg::Installed(Ok(_))) => {
                w.pipe.send("quit");
                let _ = child.wait();
                // the new program takes over; it only comes back here if it could not start
                use std::os::unix::process::CommandExt;
                let e = Command::new(s.install_dir.join("gba-port")).arg("--launcher").exec();
                eprintln!("error: {e}");
                return Some(port::EXIT_FAILED);
            }
            Ok(Msg::Installed(Err(e))) => {
                let title = text(w.lang, Key::UpdateFailed).trim_end_matches(':').to_string();
                w.show(View::Of(Screen::Failed { title, detail: e }));
            }
        }
    }
    w.pipe.send("quit");
    let _ = child.wait();
    code
}

#[cfg(test)]
mod tests {
    use super::*;

    fn fields(l: &str) -> Vec<&str> {
        l.split('\t').collect()
    }

    #[test]
    fn a_text_is_always_one_field_of_one_line() {
        assert_eq!(field("a\tb\nc\r\nd\n"), "a    b\x1fc\x1fd");
        let v = View::Of(Screen::Failed { title: "T".into(), detail: "one\n\ttwo\n".into() });
        let l = screen_line(&v, Lang::En, "");
        assert!(!l.contains('\n'));
        assert_eq!(fields(&l).len(), 6);
        assert_eq!(fields(&l)[1], "error");
    }

    #[test]
    fn each_screen_has_its_buttons() {
        let l = screen_line(&View::Of(Screen::Ready(PathBuf::from("/x/zelda.gba"))), Lang::Es, "");
        assert_eq!(fields(&l), ["screen", "info", "ROM: zelda.gba", "JUGAR", "CAMBIAR ROM", ""]);
        let l = screen_line(&View::Of(Screen::Pick), Lang::Es, "");
        assert_eq!(&fields(&l)[3..], ["ELEGIR ROM", "", ""]);
        let l = screen_line(&View::Of(Screen::Busy("x".into())), Lang::En, "");
        assert_eq!(&fields(&l)[1..], ["busy", "x", "", "", ""]);
        let l = screen_line(&View::Update("v0.2".into()), Lang::En, "0.1");
        assert!(fields(&l)[2].contains("v0.2") && fields(&l)[2].contains("0.1") && !l.contains('{'));
        assert!(fields(&l)[3..].iter().all(|b| !b.is_empty()));
    }

    #[test]
    fn the_language_chosen_before_wins() {
        let d = std::env::temp_dir().join(format!("gba-port-lang-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&d);
        save_lang(&d, Lang::Es);
        assert_eq!(first_lang(&d), Lang::Es);
        save_lang(&d, Lang::En);
        assert_eq!(first_lang(&d), Lang::En);
        let _ = std::fs::remove_dir_all(&d);
    }
}
