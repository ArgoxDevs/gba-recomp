//! Linux launcher: no window of its own. It asks the desktop's own dialogs (`zenity`, or `kdialog` on KDE) to choose the
//! ROM, shows the first build as a progress box and the errors as message boxes. It is used when `gba-port` starts without a
//! terminal (a double click, a `.desktop` file); from a terminal the console is used as always.
//! The texts come from `launcher` (Spanish/English by `LC_ALL`/`LC_MESSAGES`/`LANG`).

use crate::launcher::{text, Key, Lang};
use crate::port::Ui;
use std::cell::RefCell;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Tool {
    Zenity,
    Kdialog,
}

impl Tool {
    fn program(self) -> &'static str {
        match self {
            Tool::Zenity => "zenity",
            Tool::Kdialog => "kdialog",
        }
    }
}

/// Spanish when the locale says so (`es`, `es_CL.UTF-8`...), English otherwise. `LC_ALL` wins over `LC_MESSAGES`, then `LANG`.
pub fn lang_from_locale(lc_all: &str, lc_messages: &str, lang: &str) -> Lang {
    let l = [lc_all, lc_messages, lang].into_iter().find(|s| !s.is_empty()).unwrap_or("");
    if l == "es" || l.starts_with("es_") || l.starts_with("es.") || l.starts_with("es@") {
        Lang::Es
    } else {
        Lang::En
    }
}

pub fn lang_from_env() -> Lang {
    let get = |k: &str| std::env::var(k).unwrap_or_default();
    lang_from_locale(&get("LC_ALL"), &get("LC_MESSAGES"), &get("LANG"))
}

fn on_path(program: &str) -> bool {
    std::env::var_os("PATH").is_some_and(|p| std::env::split_paths(&p).any(|d| d.join(program).is_file()))
}

/// The dialog program to use: `GBA_PORT_DIALOG=zenity|kdialog` forces one; else zenity, then kdialog. `None` when there is no
/// graphical session (neither `DISPLAY` nor `WAYLAND_DISPLAY`) or neither program is installed.
pub fn find_tool() -> Option<Tool> {
    if std::env::var_os("DISPLAY").is_none() && std::env::var_os("WAYLAND_DISPLAY").is_none() {
        return None;
    }
    match std::env::var("GBA_PORT_DIALOG").as_deref() {
        Ok("zenity") => return Some(Tool::Zenity),
        Ok("kdialog") => return Some(Tool::Kdialog),
        _ => {}
    }
    [Tool::Zenity, Tool::Kdialog].into_iter().find(|t| on_path(t.program()))
}

/// True when neither stdin nor stderr is a terminal: the program was started from a launcher, not from a shell.
pub fn without_terminal() -> bool {
    use std::io::IsTerminal;
    !std::io::stdin().is_terminal() && !std::io::stderr().is_terminal()
}

fn filter_name(lang: Lang) -> &'static str {
    match lang {
        Lang::En => "GBA ROM",
        Lang::Es => "ROM de GBA",
    }
}

/// The command that asks for a ROM, starting in `start`.
pub fn pick_command(tool: Tool, lang: Lang, start: &Path) -> Vec<String> {
    let title = text(lang, Key::PickTitle).to_string();
    match tool {
        Tool::Zenity => vec![
            "zenity".into(),
            "--file-selection".into(),
            "--title".into(),
            title,
            "--filename".into(),
            format!("{}/", start.display()),
            "--file-filter".into(),
            format!("{} | *.gba *.GBA", filter_name(lang)),
            "--file-filter".into(),
            "* | *".into(),
        ],
        Tool::Kdialog => vec![
            "kdialog".into(),
            "--title".into(),
            title,
            "--getopenfilename".into(),
            start.display().to_string(),
            format!("*.gba *.GBA|{}\n*|*", filter_name(lang)),
        ],
    }
}

/// Where the dialog opens: the folder of the remembered ROM, else the home folder.
pub fn start_dir(recalled: Option<&Path>) -> PathBuf {
    recalled
        .and_then(|r| r.parent().map(Path::to_path_buf))
        .filter(|d| d.is_dir())
        .or_else(|| std::env::var_os("HOME").map(PathBuf::from))
        .unwrap_or_else(|| PathBuf::from("/"))
}

/// Asks for the ROM. `None` when the person closed the dialog (or the program could not run).
pub fn pick_rom(tool: Tool, lang: Lang, start: &Path) -> Option<PathBuf> {
    let cmd = pick_command(tool, lang, start);
    let out = Command::new(&cmd[0]).args(&cmd[1..]).stderr(Stdio::null()).output().ok()?;
    if !out.status.success() {
        return None;
    }
    let s = String::from_utf8_lossy(&out.stdout).trim().to_string();
    (!s.is_empty()).then(|| PathBuf::from(s))
}

/// The messages of the build as dialogs: a pulsing progress box while it works and an error box when it fails.
pub struct DialogUi {
    pub tool: Tool,
    pub lang: Lang,
    progress: RefCell<Option<Child>>,
}

impl DialogUi {
    pub fn new(tool: Tool, lang: Lang) -> Self {
        DialogUi { tool, lang, progress: RefCell::new(None) }
    }

    fn close_progress(&self) {
        if let Some(mut c) = self.progress.borrow_mut().take() {
            drop(c.stdin.take());
            let _ = c.kill();
            let _ = c.wait();
        }
    }
}

impl Drop for DialogUi {
    fn drop(&mut self) {
        self.close_progress();
    }
}

impl Ui for DialogUi {
    fn status(&self, msg: &str) {
        let title = text(self.lang, Key::WindowTitle);
        match self.tool {
            Tool::Zenity => {
                let mut p = self.progress.borrow_mut();
                if let Some(child) = p.as_mut() {
                    if let Some(stdin) = child.stdin.as_mut() {
                        let _ = writeln!(stdin, "#{msg}");
                    }
                    return;
                }
                let spawned = Command::new("zenity")
                    .args(["--progress", "--pulsate", "--no-cancel", "--auto-close", "--width", "420", "--title", title, "--text", msg])
                    .stdin(Stdio::piped())
                    .stdout(Stdio::null())
                    .stderr(Stdio::null())
                    .spawn();
                if let Ok(c) = spawned {
                    *p = Some(c);
                }
            }
            Tool::Kdialog => {
                let _ = Command::new("kdialog").args(["--title", title, "--passivepopup", msg, "8"]).stderr(Stdio::null()).status();
            }
        }
    }

    fn error(&self, msg: &str) {
        self.close_progress();
        let title = text(self.lang, Key::ErrorTitle);
        let _ = match self.tool {
            Tool::Zenity => Command::new("zenity")
                .args(["--error", "--no-markup", "--width", "520", "--title", title, "--text", msg])
                .stderr(Stdio::null())
                .status(),
            Tool::Kdialog => Command::new("kdialog").args(["--title", title, "--error", msg]).stderr(Stdio::null()).status(),
        };
    }

    fn launching(&self) {
        self.close_progress();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn locale_picks_spanish_only_for_spanish() {
        assert_eq!(lang_from_locale("", "", "es_CL.UTF-8"), Lang::Es);
        assert_eq!(lang_from_locale("", "", "es"), Lang::Es);
        assert_eq!(lang_from_locale("", "", "en_US.UTF-8"), Lang::En);
        assert_eq!(lang_from_locale("", "", ""), Lang::En);
        assert_eq!(lang_from_locale("en_GB", "es_ES", "es_ES"), Lang::En); // LC_ALL wins
        assert_eq!(lang_from_locale("", "es_ES", "en_US"), Lang::Es);
        assert_eq!(lang_from_locale("", "", "estonian"), Lang::En);
    }

    #[test]
    fn the_dialog_commands_name_the_title_and_the_filter() {
        let z = pick_command(Tool::Zenity, Lang::Es, Path::new("/home/x/roms"));
        assert_eq!(z[0], "zenity");
        assert!(z.contains(&"Elige tu ROM".to_string()));
        assert!(z.contains(&"/home/x/roms/".to_string()));
        assert!(z.iter().any(|a| a.starts_with("ROM de GBA | *.gba")));
        let k = pick_command(Tool::Kdialog, Lang::En, Path::new("/home/x"));
        assert_eq!(k[0], "kdialog");
        assert!(k.contains(&"--getopenfilename".to_string()));
        assert!(k.last().unwrap().starts_with("*.gba *.GBA|GBA ROM"));
    }

    #[test]
    fn the_dialog_opens_where_the_last_rom_was() {
        let d = std::env::temp_dir();
        let rom = d.join("x.gba");
        assert_eq!(start_dir(Some(&rom)), d);
    }
}
