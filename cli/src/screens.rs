// SPDX-License-Identifier: MIT
//! The pages that are not the chat, and what is common to all of them: each
//! is opened, keyed, drawn and told of news from here, and is in a file of
//! its own.

use crate::app::{App, Screen};
use crate::bench::{self, Bench};
use crate::create::{self, Create};
use crate::files::{self, Files};
use crate::git::{self, Git};
use crate::models;
use crate::preview::{self, Preview};
use crate::settings;
use crate::shelf::{self, ShelfPage};
use crate::state::b;
use ratatui::crossterm::event::{KeyCode, KeyEvent, KeyModifiers};
use ratatui::layout::Rect;
use ratatui::Frame;
use std::path::PathBuf;
use std::process::{Command, Stdio};

pub enum Page {
    Shelf(Box<ShelfPage>),
    Files(Box<Files>),
    Git(Box<Git>),
    Preview(Preview),
    Bench(Box<Bench>),
    Create(Box<Create>),
}

impl Page {
    pub fn shelf() -> Page {
        Page::Shelf(Box::default())
    }
    pub fn files() -> Page {
        Page::Files(Box::default())
    }
    pub fn git() -> Page {
        Page::Git(Box::default())
    }
    pub fn preview() -> Page {
        Page::Preview(Preview::default())
    }
    /// The pages of the project, on this one.
    pub fn preview_of(page: &str) -> Page {
        Page::Preview(Preview::on(page))
    }
    pub fn create() -> Page {
        Page::Create(Box::default())
    }
}

pub fn open(app: &mut App, page: Page) {
    app.go(Screen::Page(page));
    load(app);
}

/// Bench as it was left, or on the run that is going.
pub fn open_bench(app: &mut App) {
    let running = app.state.bench.as_ref().is_some_and(|live| b(live, "running"));
    let mut x = app.bench.take().unwrap_or_else(|| Box::new(Bench::new()));
    x.reopened(running);
    open(app, Page::Bench(x));
}

fn load(app: &mut App) {
    match &app.screen {
        Screen::Page(Page::Shelf(_)) => shelf::entering(app),
        Screen::Page(Page::Files(_)) => files::entering(app),
        Screen::Page(Page::Git(_)) => git::entering(app),
        Screen::Page(Page::Preview(_)) => preview::entering(app),
        Screen::Page(Page::Bench(_)) => bench::entering(app),
        Screen::Page(Page::Create(_)) => create::entering(app),
        Screen::Settings(_) => settings::entering(app),
        _ => {}
    }
}

/// Back on a page that another was opened from. What it shows may be another
/// now: a model downloaded for it, training set up for it.
pub fn returned(app: &mut App) {
    load(app);
}

pub fn key(app: &mut App, key: KeyEvent) {
    // The same way out of all of them, whatever is being typed there.
    if key.modifiers.contains(KeyModifiers::CONTROL) && key.code == KeyCode::Char('c') {
        return app.back_to_chat();
    }
    match &app.screen {
        Screen::Page(Page::Shelf(_)) => shelf::key(app, key),
        Screen::Page(Page::Files(_)) => files::key(app, key),
        Screen::Page(Page::Git(_)) => git::key(app, key),
        Screen::Page(Page::Preview(_)) => preview::key(app, key),
        Screen::Page(Page::Bench(_)) => bench::key(app, key),
        Screen::Page(Page::Create(_)) => create::key(app, key),
        _ => {}
    }
}

pub fn draw(frame: &mut Frame, app: &mut App, area: Rect) {
    match &app.screen {
        Screen::Page(Page::Shelf(_)) => shelf::draw(frame, app, area),
        Screen::Page(Page::Files(_)) => files::draw(frame, app, area),
        Screen::Page(Page::Git(_)) => git::draw(frame, app, area),
        Screen::Page(Page::Preview(_)) => preview::draw(frame, app, area),
        Screen::Page(Page::Bench(_)) => bench::draw(frame, app, area),
        Screen::Page(Page::Create(_)) => create::draw(frame, app, area),
        _ => {}
    }
}

pub fn wheel(app: &mut App, column: u16, by: isize) {
    match &mut app.screen {
        Screen::Page(Page::Shelf(x)) => shelf::wheel(x, by),
        Screen::Page(Page::Files(x)) => files::wheel(x, column, by),
        Screen::Page(Page::Git(x)) => git::wheel(x, column, by),
        Screen::Page(Page::Preview(x)) => preview::wheel(x, by),
        Screen::Page(Page::Bench(x)) => bench::wheel(x, by),
        Screen::Page(Page::Create(x)) => create::wheel(x, by),
        Screen::Settings(x) => settings::wheel(x, by),
        Screen::Models(_) => models::wheel(app, column, by),
        Screen::Chat => {}
    }
}

/// Words pasted on a page, which go into whatever is being typed there.
pub fn paste(app: &mut App, words: &str) {
    match &mut app.screen {
        Screen::Models(x) => x.paste(words),
        Screen::Page(Page::Bench(x)) => bench::paste(x, words),
        Screen::Page(Page::Files(x)) => x.view.paste(words),
        Screen::Page(Page::Git(x)) => x.view.paste(words),
        Screen::Page(Page::Shelf(x)) => shelf::paste(x, words),
        _ => {}
    }
}

pub fn click(app: &mut App, x: u16, y: u16) {
    match &app.screen {
        Screen::Page(Page::Shelf(_)) => shelf::click(app, x, y),
        Screen::Page(Page::Files(_)) => files::click(app, x, y),
        Screen::Page(Page::Git(_)) => git::click(app, x, y),
        Screen::Page(Page::Preview(_)) => preview::click(app, x, y),
        Screen::Page(Page::Bench(_)) => bench::click(app, x, y),
        Screen::Page(Page::Create(_)) => create::click(app, x, y),
        Screen::Settings(_) => settings::click(app, x, y),
        Screen::Models(_) => models::click(app, x, y),
        Screen::Chat => {}
    }
}

/// News from the engine, for whichever page has a use for it.
pub fn on_push(app: &mut App) {
    models::on_push(app);
    match &app.screen {
        Screen::Page(Page::Files(_)) => files::on_push(app),
        Screen::Page(Page::Git(_)) => git::on_push(app),
        Screen::Page(Page::Bench(_)) => bench::on_push(app),
        Screen::Page(Page::Create(_)) => create::follow(app),
        Screen::Settings(_) => settings::follow(app),
        _ => {}
    }
}

/// A moment later, while something on the page is still going on.
pub fn tick(app: &mut App) {
    match &app.screen {
        Screen::Page(Page::Create(_)) => create::follow(app),
        Screen::Settings(_) => settings::follow(app),
        Screen::Models(_) => models::tick(app),
        _ => {}
    }
}

/// Whether something on the page moves by itself.
pub fn waiting(app: &App) -> bool {
    match &app.screen {
        Screen::Page(Page::Shelf(x)) => shelf::waiting(x),
        Screen::Page(Page::Git(x)) => git::waiting(x),
        Screen::Page(Page::Preview(x)) => preview::waiting(x),
        Screen::Page(Page::Create(x)) => create::waiting(x),
        Screen::Settings(_) => settings::waiting(app),
        Screen::Models(x) => models::waiting(x),
        _ => false,
    }
}

/// The person's own editor has closed.
pub fn after_editor(app: &mut App) {
    match &app.screen {
        Screen::Page(Page::Files(_)) => files::returned(app),
        Screen::Page(Page::Shelf(_)) => shelf::entering(app),
        _ => {}
    }
    app.refresh_files();
}

pub fn project_root(app: &App) -> PathBuf {
    let root = app.state.root();
    if root.is_empty() { app.folder.clone() } else { PathBuf::from(root) }
}

/// A page, a file or an address, in whatever this machine opens it with.
pub fn open_outside(target: &str) -> Result<(), String> {
    if cfg!(test) {
        return Ok(());
    }
    let (program, args): (&str, Vec<&str>) = if cfg!(target_os = "macos") {
        ("open", vec![target])
    } else if cfg!(windows) {
        // Not through cmd, which would read an ampersand in an address as
        // the end of a command.
        ("rundll32", vec!["url.dll,FileProtocolHandler", target])
    } else {
        ("xdg-open", vec![target])
    };
    let mut child = Command::new(program)
        .args(args)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn()
        .map_err(|error| if error.kind() == std::io::ErrorKind::NotFound { format!("{program} is not installed") } else { error.to_string() })?;
    std::thread::spawn(move || child.wait());
    Ok(())
}
