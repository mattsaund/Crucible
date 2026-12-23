// SPDX-License-Identifier: MIT
//! cruciblecli: Crucible in the terminal, in the folder you typed it in.
//!
//! This program is the face. The work is done by crucible-engine, the same
//! engine the app runs, which it starts as a child and talks to over a pipe.

mod app;
mod attach;
mod bench;
mod chrome;
mod commands;
mod composer;
mod create;
mod diff;
mod doing;
mod engine;
mod feed;
mod files;
mod form;
mod git;
mod highlight;
mod list;
mod markdown;
mod models;
mod overlay;
mod pages;
mod picture;
#[cfg(test)]
mod pretend;
mod preview;
mod reasoning;
mod screens;
mod settings;
mod shelf;
mod state;
mod text;
mod theme;
mod transcript;
mod ui;
mod view;

use app::{App, External};
use engine::{Engine, Msg};
use ratatui::backend::CrosstermBackend;
use ratatui::crossterm::event::{
    self, DisableBracketedPaste, DisableMouseCapture, EnableBracketedPaste, EnableMouseCapture, Event,
    KeyboardEnhancementFlags, MouseEventKind, PopKeyboardEnhancementFlags, PushKeyboardEnhancementFlags,
};
use ratatui::crossterm::style::Print;
use ratatui::crossterm::terminal::{self, BeginSynchronizedUpdate, EndSynchronizedUpdate, EnterAlternateScreen, LeaveAlternateScreen};
use ratatui::crossterm::{cursor, execute, queue};
use ratatui::Terminal;
use serde_json::json;
use std::io::{self, IsTerminal, Write};
use std::path::PathBuf;
use std::process::{Command, ExitCode, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc;
use std::sync::{Arc, OnceLock};
use std::time::{Duration, Instant};

const HELP: &str = "\
Crucible in the terminal

Usage: cruciblecli [folder] [options]

  folder               Where to work. The current folder if none is given.

Options:
  -c, --continue       Pick up the last chat in this folder
  -p, --print PROMPT   Answer once, print it, and exit
      --update         Install the newest version
      --licenses       Print what this is built with, and its licenses
  -v, --version        Print the version
  -h, --help           Print this
";

/// What this is built with, and the notices its licenses ask to be passed on
/// with it. Written by packaging/cli/notices.py.
pub const NOTICES: &str = include_str!("../NOTICES.txt");

const INSTALL_SH: &str = "curl -fsSL https://raw.githubusercontent.com/mattsaund/Crucible/main/install-cli.sh | sh";
const INSTALL_PS1: &str = "irm https://raw.githubusercontent.com/mattsaund/Crucible/main/install-cli.ps1 | iex";

pub fn update_command() -> String {
    if cfg!(windows) { INSTALL_PS1.to_string() } else { INSTALL_SH.to_string() }
}

static LIGHT_TERMINAL: AtomicBool = AtomicBool::new(false);

pub fn detected_light() -> bool {
    LIGHT_TERMINAL.load(Ordering::Relaxed)
}

/// Whether the terminal's background is a light one. It is asked, and a
/// terminal that does not answer is taken at its COLORFGBG, or as dark.
fn background_is_light() -> bool {
    #[cfg(unix)]
    {
        if let Some(light) = ask_background() {
            return light;
        }
    }
    std::env::var("COLORFGBG")
        .ok()
        .and_then(|v| v.rsplit(';').next().and_then(|b| b.parse::<u8>().ok()))
        .is_some_and(|bg| bg == 7 || bg == 15)
}

#[cfg(unix)]
fn ask_background() -> Option<bool> {
    // The second question is one every terminal answers, so one that does
    // not know the first is found out at once and not by waiting.
    let mut out = io::stdout();
    out.write_all(b"\x1b]11;?\x07\x1b[c").ok()?;
    out.flush().ok()?;
    let deadline = Instant::now() + Duration::from_millis(150);
    let mut got = Vec::new();
    loop {
        let left = deadline.saturating_duration_since(Instant::now()).as_millis() as i32;
        if left <= 0 {
            break;
        }
        let mut fds = libc::pollfd { fd: 0, events: libc::POLLIN, revents: 0 };
        // SAFETY: one valid pollfd, for the length given.
        if unsafe { libc::poll(&mut fds, 1, left) } <= 0 {
            break;
        }
        let mut chunk = [0u8; 256];
        // SAFETY: the buffer is valid for its length.
        let read = unsafe { libc::read(0, chunk.as_mut_ptr().cast(), chunk.len()) };
        if read <= 0 {
            break;
        }
        got.extend_from_slice(&chunk[..read as usize]);
        // The end of the answer to the second question.
        if got.windows(2).any(|w| w == b"[?") && got.ends_with(b"c") {
            break;
        }
    }
    let said = String::from_utf8_lossy(&got);
    let at = said.find("rgb:")?;
    let mut parts = said[at + 4..].split(['/', '\x07', '\x1b']);
    let mut channel = || -> Option<f64> {
        let hex = parts.next()?;
        let value = u32::from_str_radix(hex, 16).ok()? as f64;
        Some(value / ((1u64 << (hex.len() * 4)) - 1) as f64)
    };
    let (r, g, b) = (channel()?, channel()?, channel()?);
    Some(0.2126 * r + 0.7152 * g + 0.0722 * b > 0.5)
}

/// Into the clipboard, by whatever this machine has. The escape code is for
/// a terminal over SSH, where the machine's own clipboard is the wrong one.
pub fn copy_to_clipboard(content: &str) {
    if cfg!(test) {
        return;
    }
    const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut encoded = String::with_capacity(content.len() * 4 / 3 + 4);
    for chunk in content.as_bytes().chunks(3) {
        let n = (chunk[0] as u32) << 16 | (*chunk.get(1).unwrap_or(&0) as u32) << 8 | *chunk.get(2).unwrap_or(&0) as u32;
        encoded.push(TABLE[(n >> 18) as usize & 63] as char);
        encoded.push(TABLE[(n >> 12) as usize & 63] as char);
        encoded.push(if chunk.len() > 1 { TABLE[(n >> 6) as usize & 63] as char } else { '=' });
        encoded.push(if chunk.len() > 2 { TABLE[n as usize & 63] as char } else { '=' });
    }
    let mut out = io::stdout();
    let _ = write!(out, "\x1b]52;c;{encoded}\x07");
    let _ = out.flush();

    let tools: &[(&str, &[&str])] = if cfg!(target_os = "macos") {
        &[("pbcopy", &[])]
    } else if cfg!(windows) {
        &[("clip", &[])]
    } else if std::env::var_os("WAYLAND_DISPLAY").is_some() {
        &[("wl-copy", &[]), ("xclip", &["-selection", "clipboard"])]
    } else {
        &[("xclip", &["-selection", "clipboard"]), ("xsel", &["-ib"])]
    };
    for (tool, args) in tools {
        let spawned = Command::new(tool).args(*args).stdin(Stdio::piped()).stdout(Stdio::null()).stderr(Stdio::null()).spawn();
        if let Ok(mut child) = spawned {
            if let Some(mut stdin) = child.stdin.take() {
                let _ = stdin.write_all(content.as_bytes());
            }
            std::thread::spawn(move || {
                let _ = child.wait();
            });
            return;
        }
    }
}

// --- the terminal -----------------------------------------------------------------

/// Whether this terminal can tell Shift+Enter from Enter. Asked once: asking
/// waits on an answer.
static CAN_ENHANCE: OnceLock<bool> = OnceLock::new();
static ENHANCED: AtomicBool = AtomicBool::new(false);

fn enter() -> io::Result<()> {
    terminal::enable_raw_mode()?;
    let mut out = io::stdout();
    // The window's title is put aside, to be put back by leave.
    execute!(out, Print("\x1b[22;0t"), EnterAlternateScreen, EnableMouseCapture, EnableBracketedPaste)?;
    if *CAN_ENHANCE.get_or_init(|| matches!(terminal::supports_keyboard_enhancement(), Ok(true))) {
        let _ = execute!(out, PushKeyboardEnhancementFlags(KeyboardEnhancementFlags::DISAMBIGUATE_ESCAPE_CODES));
        ENHANCED.store(true, Ordering::Relaxed);
    }
    Ok(())
}

fn leave() {
    let mut out = io::stdout();
    if ENHANCED.swap(false, Ordering::Relaxed) {
        let _ = execute!(out, PopKeyboardEnhancementFlags);
    }
    let _ = execute!(out, terminal::SetTitle(""), DisableBracketedPaste, DisableMouseCapture, LeaveAlternateScreen, Print("\x1b[23;0t"), cursor::Show);
    let _ = terminal::disable_raw_mode();
}

/// A crash puts the terminal back before it says anything. One on another
/// thread, a picture that could not be read say, ends that thread and not the
/// program, which is still drawing.
fn install_panic_hook() {
    let earlier = std::panic::take_hook();
    std::panic::set_hook(Box::new(move |info| {
        if std::thread::current().name() == Some("main") {
            leave();
            earlier(info);
        }
    }));
}

/// Set when the program is told to end from outside: the terminal's window
/// was closed, or something asked it to.
static TOLD_TO_END: AtomicBool = AtomicBool::new(false);

#[cfg(unix)]
fn listen_for_the_end() {
    extern "C" fn told(_: libc::c_int) {
        TOLD_TO_END.store(true, Ordering::Relaxed);
    }
    extern "C" fn nothing(_: libc::c_int) {}
    // SAFETY: handlers that only store to an atomic, or do nothing.
    unsafe {
        libc::signal(libc::SIGTERM, told as *const () as libc::sighandler_t);
        libc::signal(libc::SIGHUP, told as *const () as libc::sighandler_t);
        // Ctrl+C in an editor or a shell opened from here goes to everything
        // on the terminal, and is not meant for this. A handler rather than
        // ignoring it: what is ignored here would be ignored by them too.
        libc::signal(libc::SIGINT, nothing as *const () as libc::sighandler_t);
    }
}

#[cfg(not(unix))]
fn listen_for_the_end() {}

/// Whether the terminal is gone without a word: only what is in front of one
/// is told that it closes.
#[cfg(target_os = "linux")]
fn terminal_is_gone() -> bool {
    let mut it = libc::pollfd { fd: libc::STDIN_FILENO, events: 0, revents: 0 };
    // SAFETY: one descriptor, asked about without waiting.
    unsafe { libc::poll(&mut it, 1, 0) == 1 && it.revents & libc::POLLHUP != 0 }
}

#[cfg(not(target_os = "linux"))]
fn terminal_is_gone() -> bool {
    false
}

/// Read what is typed, on a thread of its own, until there is no terminal to
/// read it from.
fn listen(tx: mpsc::Sender<Msg>, paused: Arc<AtomicBool>) {
    std::thread::spawn(move || {
        let mut failed = 0;
        loop {
            if TOLD_TO_END.load(Ordering::Relaxed) || failed > 40 {
                let _ = tx.send(Msg::Quit);
                return;
            }
            if paused.load(Ordering::SeqCst) {
                std::thread::sleep(Duration::from_millis(25));
                continue;
            }
            match event::poll(Duration::from_millis(50)) {
                Ok(true) if !paused.load(Ordering::SeqCst) => {}
                Ok(_) => {
                    failed = 0;
                    continue;
                }
                Err(_) => {
                    failed += 1;
                    std::thread::sleep(Duration::from_millis(25));
                    continue;
                }
            }
            match event::read() {
                // Every movement of the mouse is told, and none is wanted.
                Ok(Event::Mouse(mouse)) if mouse.kind == MouseEventKind::Moved => {}
                Ok(next) => {
                    if tx.send(Msg::Term(next)).is_err() {
                        return;
                    }
                }
                Err(_) => failed += 1,
            }
        }
    });
}

/// Hand the terminal to something else, and take it back after.
fn with_terminal_away<B: ratatui::backend::Backend>(terminal: &mut Terminal<B>, paused: &AtomicBool, work: impl FnOnce()) {
    paused.store(true, Ordering::SeqCst);
    std::thread::sleep(Duration::from_millis(90));
    leave();
    work();
    let _ = enter();
    let _ = terminal.clear();
    paused.store(false, Ordering::SeqCst);
}

/// Run something in the terminal, and be what the terminal listens to again
/// once it has ended. A shell makes itself that and gives it back as it
/// leaves, which one that was killed does not, and the next thing asked of
/// the terminal would then stop this program where it is.
fn run_here(command: &mut Command) -> io::Result<std::process::ExitStatus> {
    let ended = command.status();
    #[cfg(unix)]
    // SAFETY: this process's own signals, and the terminal it was started on.
    unsafe {
        let was = libc::signal(libc::SIGTTOU, libc::SIG_IGN);
        libc::tcsetpgrp(libc::STDIN_FILENO, libc::getpgrp());
        libc::signal(libc::SIGTTOU, was);
    }
    ended
}

/// The editors that are given a line to open on as +12.
const TAKES_A_LINE: [&str; 10] = ["vi", "vim", "nvim", "view", "nano", "pico", "emacs", "emacsclient", "micro", "kak"];

/// The person's own editor, on a file, at a line of it when that is known.
fn edit(path: &std::path::Path, line: usize) -> Result<(), String> {
    let editor = ["VISUAL", "EDITOR"]
        .into_iter()
        .filter_map(|name| std::env::var(name).ok())
        .find(|set| !set.trim().is_empty())
        .unwrap_or_else(|| if cfg!(windows) { "notepad".into() } else { "nano".into() });
    let mut words = editor.split_whitespace();
    let program = words.next().unwrap_or("nano");
    let mut command = Command::new(program);
    command.args(words);
    let name = program.rsplit(['/', '\\']).next().unwrap_or(program);
    if line > 0 && TAKES_A_LINE.contains(&name) {
        command.arg(format!("+{line}"));
    }
    run_here(command.arg(path)).map(|_| ()).map_err(|error| format!("{program}: {error}"))
}

fn install_newest(command: &str) -> bool {
    let status = if cfg!(windows) {
        run_here(Command::new("powershell").args(["-NoProfile", "-Command", command]))
    } else {
        run_here(Command::new("sh").args(["-c", command]))
    };
    status.is_ok_and(|s| s.success())
}

fn run_external<B: ratatui::backend::Backend>(app: &mut App, terminal: &mut Terminal<B>, paused: &AtomicBool, what: External) {
    let mut failed = None;
    match what {
        External::Suspend => with_terminal_away(terminal, paused, || {
            #[cfg(unix)]
            // SAFETY: raising a signal in this process.
            unsafe {
                libc::raise(libc::SIGTSTP);
            }
        }),
        External::Edit(path, line) => {
            with_terminal_away(terminal, paused, || failed = edit(&path, line).err());
            screens::after_editor(app);
        }
        External::Prompt => {
            // A name that says what it is, so that an editor colors it as it
            // is written, and one per program that is running.
            let path = std::env::temp_dir().join(format!("crucible-prompt-{}.md", std::process::id()));
            if let Err(error) = std::fs::write(&path, app.input.expanded() + "\n") {
                return app.fail(&error.to_string());
            }
            with_terminal_away(terminal, paused, || failed = edit(&path, 0).err());
            if let Ok(written) = std::fs::read_to_string(&path) {
                app.input.set(written.trim_end());
            }
            let _ = std::fs::remove_file(&path);
        }
        External::Shell => {
            let root = app.state.root();
            let folder = if root.is_empty() { app.folder.clone() } else { PathBuf::from(root) };
            let shell = std::env::var(if cfg!(windows) { "COMSPEC" } else { "SHELL" }).unwrap_or_else(|_| if cfg!(windows) { "cmd".into() } else { "sh".into() });
            with_terminal_away(terminal, paused, || {
                println!("Your shell, in {}. exit goes back.\n", folder.display());
                failed = run_here(Command::new(&shell).current_dir(&folder)).err().map(|error| format!("{shell}: {error}"));
            });
            app.refresh_files();
        }
        External::Update(command) => {
            with_terminal_away(terminal, paused, || {
                if install_newest(&command) {
                    println!("\nUpdated. It takes effect the next time cruciblecli starts.");
                } else {
                    println!("\nThe update did not finish.");
                }
                println!("Press enter to go back.");
                let _ = io::stdin().read_line(&mut String::new());
            });
        }
    }
    if let Some(error) = failed {
        app.fail(&error);
    }
    app.feed.clear();
    app.dirty = true;
}

/// The frame, all at once: a terminal that knows how holds what it shows
/// until it has the whole of it, and none of it is seen half drawn.
fn draw<W: Write>(terminal: &mut Terminal<CrosstermBackend<W>>, app: &mut App) -> io::Result<()> {
    queue!(terminal.backend_mut(), BeginSynchronizedUpdate)?;
    terminal.draw(|frame| ui::draw(frame, app))?;
    execute!(terminal.backend_mut(), EndSynchronizedUpdate)
}

/// How often what moves by itself is drawn again.
const BEAT: Duration = Duration::from_millis(100);

fn run_tui(engine_path: PathBuf, folder: PathBuf, resume: bool) -> Result<(), String> {
    let (tx, rx) = mpsc::channel::<Msg>();
    let engine = Engine::start(&engine_path, tx.clone()).map_err(|e| format!("could not start the engine: {e}"))?;

    install_panic_hook();
    listen_for_the_end();
    terminal::enable_raw_mode().map_err(|e| e.to_string())?;
    let light = background_is_light();
    LIGHT_TERMINAL.store(light, Ordering::Relaxed);
    theme::set_light(light);
    let _ = terminal::disable_raw_mode();
    enter().map_err(|e| e.to_string())?;

    let paused = Arc::new(AtomicBool::new(false));
    listen(tx, Arc::clone(&paused));

    let backend = CrosstermBackend::new(io::BufWriter::with_capacity(1 << 16, io::stdout()));
    let mut terminal = Terminal::new(backend).map_err(|e| e.to_string())?;
    terminal.clear().map_err(|e| e.to_string())?;
    let mut app = App::new(engine, folder, resume);
    let mut titled = PathBuf::new();
    let mut ticked = Instant::now();

    let outcome = loop {
        if app.dirty {
            app.dirty = false;
            if app.folder != titled {
                titled = app.folder.clone();
                let name = titled.file_name().map_or_else(|| titled.to_string_lossy().to_string(), |n| n.to_string_lossy().to_string());
                let _ = execute!(io::stdout(), terminal::SetTitle(format!("Crucible: {name}")));
            }
            if let Err(error) = draw(&mut terminal, &mut app) {
                break Err(error.to_string());
            }
        }
        if let Some(what) = app.external.take() {
            run_external(&mut app, &mut terminal, &paused, what);
            // The title was put back for whatever that was.
            titled = PathBuf::new();
            continue;
        }
        // Looked at here and not only where the keys are read: once the
        // terminal is gone, what reads them never comes back from asking.
        if app.quitting || TOLD_TO_END.load(Ordering::Relaxed) {
            break Ok(());
        }
        let wait = if app.animating() { BEAT.saturating_sub(ticked.elapsed()) } else { Duration::from_millis(1000) };
        match rx.recv_timeout(wait) {
            Ok(msg) => {
                app.handle(msg);
                while let Ok(msg) = rx.try_recv() {
                    app.handle(msg);
                    if app.quitting {
                        break;
                    }
                }
            }
            Err(mpsc::RecvTimeoutError::Timeout) if terminal_is_gone() => break Ok(()),
            Err(mpsc::RecvTimeoutError::Timeout) => {}
            Err(mpsc::RecvTimeoutError::Disconnected) => break Ok(()),
        }
        // On time whatever else comes in. A reply arriving is enough for the
        // wait above never to run out.
        if ticked.elapsed() >= BEAT && (app.animating() || app.fading()) {
            ticked = Instant::now();
            app.handle(Msg::Tick);
        }
    };
    settings::flush(&mut app);

    leave();
    let gone = app.gone.take();
    if gone.is_none() {
        app.engine.stop();
    }
    // Closed from outside: there may be nobody to tell, and nothing is wrong.
    if TOLD_TO_END.load(Ordering::Relaxed) {
        return Ok(());
    }
    match (outcome, gone) {
        (Err(error), _) => Err(error),
        (Ok(()), Some(tail)) => {
            let mut said = "the engine stopped".to_string();
            if !tail.trim().is_empty() {
                said.push_str(":\n");
                said.push_str(&tail);
            }
            Err(said)
        }
        (Ok(()), None) => Ok(()),
    }
}

// --- once, with no screen -----------------------------------------------------------

fn run_print(engine_path: PathBuf, folder: PathBuf, prompt: String) -> Result<(), String> {
    let (tx, rx) = mpsc::channel::<Msg>();
    let mut engine = Engine::start(&engine_path, tx).map_err(|e| format!("could not start the engine: {e}"))?;
    let path = folder.to_string_lossy().to_string();
    let open_id = engine.call("project.open", json!({"path": path}));
    let mut submit_id = 0;
    let mut state = state::State::default();
    let mut started = false;
    let deadline_idle = Duration::from_secs(600);
    let outcome = loop {
        let msg = match rx.recv_timeout(deadline_idle) {
            Ok(msg) => msg,
            Err(_) => break Err("nothing happened for ten minutes".to_string()),
        };
        match msg {
            Msg::Reply(_, id, Err(error)) if id == open_id || id == submit_id => break Err(error),
            Msg::Reply(_, id, Ok(_)) if id == open_id => {
                // "/programming why" is for that expert here too.
                let named = prompt.strip_prefix('/').and_then(|rest| rest.split_once(char::is_whitespace));
                let (expert, asked) = named.and_then(|(name, rest)| Some((state.expert_named(name)?, rest.trim()))).unwrap_or((String::new(), prompt.as_str()));
                submit_id = engine.call("submit", json!({"prompt": asked, "expert": expert}));
            }
            Msg::Push(_, value) => {
                if !state.apply(value) {
                    engine.call("page.resend", json!({}));
                    continue;
                }
                let pending = state.raw.get("project").map(|p| state::s(p, "pending_trust")).unwrap_or_default();
                if !pending.is_empty() {
                    break Err(format!("{pending} is not trusted. Open it with cruciblecli once and trust it."));
                }
                if state.pending_edit.is_some() {
                    engine.call("edit.approve", json!({"approved": false}));
                }
                if state.busy {
                    started = true;
                } else if started || state.turns.last().is_some_and(|t| !t.streaming && submit_id != 0 && !t.reply.is_empty()) {
                    let turn = state.turns.last().cloned();
                    match turn {
                        Some(t) if t.failed => break Err(t.reply.clone()),
                        Some(t) => {
                            println!("{}", t.reply.trim());
                            break Ok(());
                        }
                        None => break Err("no answer".to_string()),
                    }
                }
            }
            Msg::Gone(_, tail) => break Err(format!("the engine stopped: {tail}")),
            _ => {}
        }
    };
    engine.stop();
    outcome
}

fn main() -> ExitCode {
    let mut folder: Option<PathBuf> = None;
    let mut resume = false;
    let mut print = None;
    let mut args = std::env::args().skip(1);
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "-h" | "--help" => {
                print!("{HELP}");
                return ExitCode::SUCCESS;
            }
            "-v" | "--version" => {
                println!("cruciblecli {}", env!("CARGO_PKG_VERSION"));
                return ExitCode::SUCCESS;
            }
            "--update" => {
                return if install_newest(&update_command()) { ExitCode::SUCCESS } else { ExitCode::FAILURE };
            }
            "--licenses" => {
                // Written rather than printed: into a pager that is quit
                // before the end, printing would be a crash.
                let _ = io::stdout().write_all(NOTICES.as_bytes());
                return ExitCode::SUCCESS;
            }
            "-c" | "--continue" => resume = true,
            "-p" | "--print" => match args.next() {
                Some(prompt) => print = Some(prompt),
                None => {
                    eprintln!("cruciblecli: --print needs a prompt");
                    return ExitCode::FAILURE;
                }
            },
            other if other.starts_with('-') => {
                eprintln!("cruciblecli: no option {other}. See --help.");
                return ExitCode::FAILURE;
            }
            other => folder = Some(PathBuf::from(other)),
        }
    }

    let folder = match folder.map_or_else(std::env::current_dir, Ok).and_then(std::fs::canonicalize) {
        Ok(path) if path.is_dir() => path,
        Ok(path) => {
            eprintln!("cruciblecli: {} is not a folder", path.display());
            return ExitCode::FAILURE;
        }
        Err(error) => {
            eprintln!("cruciblecli: {error}");
            return ExitCode::FAILURE;
        }
    };
    let Some(engine_path) = engine::find() else {
        eprintln!("cruciblecli: crucible-engine is not installed beside it. Reinstall with:\n  {}", update_command());
        return ExitCode::FAILURE;
    };

    let outcome = if let Some(prompt) = print {
        run_print(engine_path, folder, prompt)
    } else {
        if !io::stdin().is_terminal() || !io::stdout().is_terminal() {
            eprintln!("cruciblecli: this needs a terminal. For a script, use --print.");
            return ExitCode::FAILURE;
        }
        run_tui(engine_path, folder, resume)
    };
    match outcome {
        Ok(()) => ExitCode::SUCCESS,
        Err(error) => {
            eprintln!("cruciblecli: {error}");
            ExitCode::FAILURE
        }
    }
}

#[cfg(test)]
mod tests {
    use super::NOTICES;
    use std::collections::BTreeSet;

    /// The licenses go wherever the program does. A crate that is added or
    /// brought up to date without its own is caught here.
    #[test]
    fn the_notices_name_every_crate_it_is_built_from() {
        let mut built = BTreeSet::new();
        for package in include_str!("../Cargo.lock").split("[[package]]").skip(1) {
            let of = |key: &str| package.lines().find_map(|l| l.strip_prefix(key)?.strip_prefix(" = \"")?.strip_suffix('"')).unwrap_or_default();
            // The one that comes from nowhere is this program.
            if !of("source").is_empty() {
                built.insert(format!("{} {}", of("name"), of("version")));
            }
        }
        let list = NOTICES.lines().skip_while(|l| *l != "CRATES").skip(2).take_while(|l| !l.is_empty());
        let named: BTreeSet<String> = list.map(|l| l.split_whitespace().take(2).collect::<Vec<_>>().join(" ")).collect();
        assert!(built.len() > 100, "{built:?}");
        let (new, gone) = (built.difference(&named).collect::<Vec<_>>(), named.difference(&built).collect::<Vec<_>>());
        assert!(new.is_empty() && gone.is_empty(), "run packaging/cli/notices.py: new {new:?}, gone {gone:?}");
    }
}
