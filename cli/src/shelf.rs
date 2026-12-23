// SPDX-License-Identifier: MIT
//! The shelf: what the experts made in this chat, kept with it. The build is
//! entered to read and preview its code, and everything else is looked at
//! here and saved from here. See shelfList and viewerView in ui/panes.js.

use crate::app::{App, Screen};
use crate::chrome;
use crate::commands::{homely, plain, shellish};
use crate::list::List;
use crate::picture::Picture;
use crate::screens::{self, open_outside, Page};
use crate::state::{b, list as items_of, n, s};
use crate::text::{self, ago, bytes, count, fit, width};
use crate::theme;
use crate::view::{self, View};
use base64::engine::general_purpose::STANDARD;
use base64::Engine as _;
use ratatui::crossterm::event::{KeyCode, KeyEvent, KeyModifiers};
use ratatui::layout::Rect;
use ratatui::text::{Line, Span};
use ratatui::Frame;
use serde_json::{json, Value};
use std::path::{Path, PathBuf};

/// The most rows of a table shown, as in the app.
const TABLE_ROWS: usize = 1000;
/// The widest a column of a table is drawn while there are others to show.
const COLUMN: usize = 28;
/// The largest picture read to be drawn here.
const PICTURE: f64 = 64.0 * 1024.0 * 1024.0;

/// The shelf as the engine last listed it, kept in step while the chat goes
/// on whether or not its page is open.
#[derive(Default)]
pub struct Shelf {
    listing: Option<Value>,
    /// The engine's own count of the changes to it, when it was last read.
    rev: Option<u64>,
    named: String,
    session: String,
    /// What a prompt has put on it, said once the prompt is over.
    landed: Vec<String>,
}

/// One thing on it: the build, or something to download.
#[derive(Clone, Default, Debug, PartialEq)]
struct Thing {
    build: bool,
    /// A build that is a project's own code, which is not deleted from here.
    project: bool,
    path: String,
    name: String,
    kind: String,
    meta: String,
    /// The page in the build, when it has one.
    page: String,
    bytes: f64,
}

fn kind_name(kind: &str) -> &'static str {
    match kind {
        "pdf" => "PDF",
        "document" => "Document",
        "sheet" => "Spreadsheet",
        "slides" => "Slides",
        "image" => "Picture",
        "audio" => "Recording",
        "video" => "Video",
        "archive" => "Archive",
        "text" => "Text",
        _ => "File",
    }
}

/// Said one after another, those there are.
fn apart(said: &[String]) -> String {
    said.iter().filter(|x| !x.is_empty()).cloned().collect::<Vec<_>>().join(", ")
}

fn things(listing: &Value) -> Vec<Thing> {
    let mut out = Vec::new();
    if let Some(build) = listing.get("build").filter(|x| x.is_object()) {
        let files = n(build, "files") as usize;
        out.push(Thing {
            build: true,
            project: b(build, "project"),
            name: text::one_line(&s(build, "name")),
            kind: "Build".into(),
            meta: apart(&[if files > 0 { count(files, "file") } else { String::new() }, ago(n(build, "updated"))]),
            page: s(build, "page"),
            ..Default::default()
        });
    }
    out.extend(items_of(listing, "items").iter().map(|item| Thing {
        path: s(item, "path"),
        name: text::one_line(&s(item, "name")),
        kind: kind_name(&s(item, "kind")).into(),
        meta: apart(&[bytes(n(item, "bytes")), ago(n(item, "added"))]),
        bytes: n(item, "bytes"),
        ..Default::default()
    }));
    out
}

impl Shelf {
    fn things(&self) -> Vec<Thing> {
        self.listing.as_ref().map(things).unwrap_or_default()
    }

    /// How many things were made in this chat: a project that was only opened
    /// is not one of them.
    pub fn made(&self) -> usize {
        let Some(listing) = &self.listing else { return 0 };
        let code = listing.get("build").is_some_and(|x| n(x, "files") > 0.0);
        items_of(listing, "items").len() + usize::from(code)
    }
}

/// Read the list again.
fn load(app: &mut App, then: impl FnOnce(&mut App, &[String]) + 'static) {
    let had: Vec<String> = app.shelf.things().into_iter().filter(|t| !t.build).map(|t| t.path).collect();
    app.call("shelf", json!({}), move |app, result| match result {
        Ok(listing) => {
            app.shelf.listing = Some(listing);
            let fresh: Vec<String> = app.shelf.things().into_iter().filter(|t| !t.build && !had.contains(&t.path)).map(|t| t.name).collect();
            then(app, &fresh);
        }
        Err(error) => {
            // On its page there is somebody waiting to be told.
            if page(app).is_some() {
                app.fail(&error);
            }
        }
    });
}

/// In step with the chat: read again when something lands on it, when the
/// chat changes and when it is named, which is what names its build. What a
/// prompt put there is said when the prompt is over.
pub fn follow(app: &mut App) {
    let rev = n(&app.state.raw, "shelf_rev") as u64;
    let named = s(&app.state.raw, "session_name");
    let session = format!("{}|{}", app.session, app.state.root());
    if session != app.shelf.session {
        // A chat that gets its id with its first prompt is the same chat.
        let same = app.shelf.session.starts_with('|') && app.shelf.session[1..] == app.state.root();
        let landed = std::mem::take(&mut app.shelf.landed);
        app.shelf = Shelf { session, listing: app.shelf.listing.take().filter(|_| same), landed: if same { landed } else { Vec::new() }, ..Default::default() };
    }
    let changed = app.shelf.rev != Some(rev);
    if changed || named != app.shelf.named {
        let grew = app.shelf.rev.is_some_and(|was| rev > was);
        app.shelf.rev = Some(rev);
        app.shelf.named = named;
        load(app, move |app, fresh| {
            if grew {
                app.shelf.landed.extend(fresh.iter().cloned());
            }
        });
    }
    if !app.state.busy && !app.shelf.landed.is_empty() && page(app).is_none() {
        let landed = std::mem::take(&mut app.shelf.landed);
        let said = if landed.len() == 1 { landed[0].clone() } else { format!("{} things", landed.len()) };
        app.say(&format!("On the /shelf: {said}"));
    }
}

// --- the page ------------------------------------------------------------------

#[derive(Default)]
pub struct ShelfPage {
    list: List,
    shown: Option<Shown>,
    /// What is being saved, and what last was.
    saving: Option<String>,
    saved: Option<String>,
}

/// One thing being looked at.
#[derive(Default)]
struct Shown {
    thing: Thing,
    seen: Option<Value>,
    error: String,
    picture: Option<Picture>,
    /// How much of a picture has been read.
    got: f64,
    view: View,
    /// The rows are for this many columns and rows, from this column of the
    /// table on.
    drawn: Option<(usize, usize, usize)>,
    table: Vec<Vec<String>>,
    column: usize,
    /// The columns of the table that are drawn, and its headings.
    columns: usize,
    heading: Option<Line<'static>>,
}

fn page(app: &mut App) -> Option<&mut ShelfPage> {
    match &mut app.screen {
        Screen::Page(Page::Shelf(x)) => Some(x),
        _ => None,
    }
}

/// The one with `path` that is being looked at now, if it still is.
fn looking_at<'a>(app: &'a mut App, path: &str) -> Option<&'a mut Shown> {
    page(app)?.shown.as_mut().filter(|x| x.thing.path == path)
}

pub fn entering(app: &mut App) {
    app.shelf.landed.clear();
    load(app, |_, _| {});
}

/// Whether something on the page is on its way.
pub fn waiting(x: &ShelfPage) -> bool {
    x.saving.is_some() || x.shown.as_ref().is_some_and(|x| x.seen.is_none() && x.error.is_empty())
}

fn look(app: &mut App, thing: Thing) {
    let path = thing.path.clone();
    let Some(x) = page(app) else { return };
    x.shown = Some(Shown { thing, ..Default::default() });
    app.call("shelf.view", json!({"path": path}), move |app, result| {
        let seen = match result {
            Ok(seen) => seen,
            Err(error) => return seen_as(app, &path, Err(error)),
        };
        match s(&seen, "show").as_str() {
            // The pages of a PDF need a window to draw them. Its words do not.
            "pdf" => {
                let asked = path.clone();
                app.call("shelf.view", json!({"path": path, "text": true}), move |app, result| seen_as(app, &asked, result));
            }
            "image" if n(&seen, "bytes") <= PICTURE => picture_of(app, path, seen, Vec::new()),
            _ => seen_as(app, &path, Ok(seen)),
        }
    });
}

fn seen_as(app: &mut App, path: &str, result: Result<Value, String>) {
    let Some(x) = looking_at(app, path) else { return };
    match result {
        Ok(seen) => {
            let language = s(&seen, "language").to_lowercase();
            let content = seen.get("text").and_then(Value::as_str).unwrap_or("");
            x.table = match language.as_str() {
                "csv" => table_rows(content, ',', TABLE_ROWS + 1),
                "tsv" => table_rows(content, '\t', TABLE_ROWS + 1),
                _ => Vec::new(),
            };
            x.seen = Some(seen);
        }
        Err(error) => x.error = text::capitalized(&error),
    }
}

/// A picture's bytes, a piece at a time, then the picture.
fn picture_of(app: &mut App, path: String, seen: Value, mut raw: Vec<u8>) {
    app.call("shelf.bytes", json!({"path": path, "at": raw.len()}), move |app, result| {
        let piece = match result {
            Ok(piece) => piece,
            Err(error) => return seen_as(app, &path, Err(error)),
        };
        let Ok(more) = STANDARD.decode(s(&piece, "data")) else { return seen_as(app, &path, Err("it could not be read".into())) };
        raw.extend(more);
        let Some(x) = looking_at(app, &path) else { return };
        x.got = raw.len() as f64;
        if !b(&piece, "done") {
            return picture_of(app, path, seen, raw);
        }
        app.engine.away(move || {
            let made = Picture::read(&raw);
            Box::new(move |app| {
                let result = made.map(|picture| {
                    if let Some(x) = looking_at(app, &path) {
                        x.picture = Some(picture);
                    }
                    seen
                });
                seen_as(app, &path, result);
            })
        });
    });
}

/// Where a thing on it is on this machine. None for one that leads outside
/// the chat's folder, as a link in a cloned project can.
fn on_disk(app: &App, path: &str) -> Option<PathBuf> {
    let root = std::fs::canonicalize(app.state.root()).ok()?;
    let file = std::fs::canonicalize(root.join(path)).ok()?;
    file.starts_with(&root).then(|| plain(file))
}

fn saved(app: &mut App, thing: &Thing, result: Result<String, String>) {
    if let Some(x) = page(app) {
        x.saving = None;
        if result.is_ok() {
            x.saved = Some(thing.path.clone());
        }
    }
    match result {
        Ok(to) => app.say(&format!("Saved to {}", homely(&to))),
        Err(error) => app.fail(&error),
    }
}

/// Into the downloads folder: the file, or the build as an archive.
fn download(app: &mut App, thing: Thing) {
    let Some(x) = page(app) else { return };
    if x.saving.is_some() {
        return;
    }
    x.saving = Some(thing.path.clone());
    let (method, params) = if thing.build { ("shelf.archive", json!({"name": thing.name})) } else { ("shelf.download", json!({"path": thing.path})) };
    app.call(method, params, move |app, result| saved(app, &thing, result.map(|got| s(&got, "saved"))));
}

/// Where what is typed says to put it: in a folder, under its own name.
fn target_of(folder: &Path, typed: &str, name: &str) -> PathBuf {
    let to = folder.join(shellish(typed));
    if typed.ends_with(['/', '\\']) || to.is_dir() { to.join(name) } else { to }
}

fn save_as(app: &mut App, thing: Thing) {
    let name = if thing.build { format!("{}.zip", if thing.name.is_empty() { "build" } else { &thing.name }) } else { thing.name.clone() };
    app.type_path("Save as", &format!("~/{name}"), move |app, typed| {
        if typed.trim().is_empty() {
            return;
        }
        let to = target_of(&app.folder, typed.trim(), &name);
        if !to.exists() {
            return save_to(app, thing, to);
        }
        let shown = homely(&to.to_string_lossy());
        app.ask("Replace it?", &[&shown], "Replace", "Keep", move |app, yes| {
            if yes {
                save_to(app, thing, to);
            }
        });
    });
}

/// Whether two paths are the one file, whatever it is called by each.
fn one_file(a: &Path, b: &Path) -> bool {
    #[cfg(unix)]
    {
        use std::os::unix::fs::MetadataExt;
        matches!((std::fs::metadata(a), std::fs::metadata(b)), (Ok(a), Ok(b)) if (a.dev(), a.ino()) == (b.dev(), b.ino()))
    }
    #[cfg(not(unix))]
    matches!((std::fs::canonicalize(a), std::fs::canonicalize(b)), (Ok(a), Ok(b)) if a == b)
}

/// A copy empties what it writes over before it reads a word, so a file saved
/// over itself would be lost. It is where it was to go already.
fn copy(from: &Path, to: &Path) -> std::io::Result<()> {
    if one_file(from, to) { Ok(()) } else { std::fs::copy(from, to).map(|_| ()) }
}

fn save_to(app: &mut App, thing: Thing, to: PathBuf) {
    let shown = to.to_string_lossy().to_string();
    if let Some(x) = page(app) {
        x.saving = Some(thing.path.clone());
    }
    let place = |to: &Path| to.parent().map_or(Ok(()), std::fs::create_dir_all);
    if !thing.build {
        let from = on_disk(app, &thing.path);
        app.engine.away(move || {
            let done = match from {
                Some(from) => place(&to).and_then(|()| copy(&from, &to)).map(|()| shown).map_err(|e| e.to_string()),
                None => Err(format!("{} is not there any more", thing.path)),
            };
            Box::new(move |app| saved(app, &thing, done))
        });
        return;
    }
    // The engine makes the archive, in the downloads folder, and it is moved
    // from there.
    app.call("shelf.archive", json!({"name": thing.name}), move |app, result| {
        let made = match result {
            Ok(got) => PathBuf::from(shellish(&s(&got, "saved"))),
            Err(error) => return saved(app, &thing, Err(error)),
        };
        app.engine.away(move || {
            // Not a rename when it is to another disk.
            let done = place(&to).and_then(|()| std::fs::rename(&made, &to).or_else(|_| std::fs::copy(&made, &to).and_then(|_| std::fs::remove_file(&made))));
            let done = done.map(|()| shown).map_err(|e| e.to_string());
            Box::new(move |app| saved(app, &thing, done))
        });
    });
}

fn remove(app: &mut App, thing: Thing) {
    if thing.build && thing.project {
        return app.fail("The project's own code stays. Delete files in /files");
    }
    let (title, body, params) = if thing.build {
        ("Delete the build?".to_string(), "The code the experts wrote here is deleted.", json!({"build": true}))
    } else {
        (format!("Delete {}?", thing.name), "The file is deleted.", json!({"path": thing.path}))
    };
    app.ask(&title, &[body], "Delete", "Keep", move |app, yes| {
        if !yes {
            return;
        }
        app.call("shelf.remove", params, |app, result| {
            if let Err(error) = result {
                app.fail(&error);
            }
            if let Some(x) = page(app) {
                x.shown = None;
            }
            load(app, |_, _| {});
        });
    });
}

/// The build: on its page when it has one, and on its code when it has not.
fn enter_build(app: &mut App, thing: &Thing) {
    screens::open(app, if thing.page.is_empty() { Page::files() } else { Page::preview_of(&thing.page) });
}

fn open_thing(app: &mut App, thing: Thing) {
    if thing.build { enter_build(app, &thing) } else { look(app, thing) }
}

pub fn key(app: &mut App, key: KeyEvent) {
    let ctrl = key.modifiers.contains(KeyModifiers::CONTROL);
    let all = app.shelf.things();
    let Some(x) = page(app) else { return };
    let thing = match &mut x.shown {
        Some(shown) => {
            if shown.view.key(key) {
                return;
            }
            match key.code {
                KeyCode::Esc | KeyCode::Char('q') => {
                    x.shown = None;
                    return;
                }
                // Across a table with more columns than there is room for.
                KeyCode::Right | KeyCode::Char('l') if shown.columns > 0 => {
                    let widest = shown.table.iter().map(Vec::len).max().unwrap_or(0);
                    if shown.column + shown.columns < widest {
                        shown.column += 1;
                    }
                    return;
                }
                KeyCode::Left | KeyCode::Char('h') => {
                    if shown.column == 0 && shown.columns == 0 {
                        x.shown = None;
                    } else {
                        shown.column = shown.column.saturating_sub(1);
                    }
                    return;
                }
                _ => {}
            }
            shown.thing.clone()
        }
        None => {
            if x.list.key(key, all.len()) {
                return;
            }
            if matches!(key.code, KeyCode::Esc | KeyCode::Char('q')) {
                return app.back();
            }
            let Some(thing) = all.get(x.list.at).cloned() else { return };
            if matches!(key.code, KeyCode::Enter | KeyCode::Right | KeyCode::Char('l')) {
                return open_thing(app, thing);
            }
            thing
        }
    };
    match key.code {
        KeyCode::Char('d') if !ctrl => download(app, thing),
        KeyCode::Char('s') if !ctrl => save_as(app, thing),
        KeyCode::Char('o') if !ctrl => {
            let outside = if thing.build { std::fs::canonicalize(app.state.root()).ok().map(plain) } else { on_disk(app, &thing.path) };
            match outside.ok_or_else(|| "It is not there any more".to_string()).and_then(|path| open_outside(&path.to_string_lossy())) {
                Ok(()) => app.say("Opened"),
                Err(error) => app.fail(&error),
            }
        }
        KeyCode::Char('x') | KeyCode::Delete if !ctrl => remove(app, thing),
        KeyCode::Char('r' | 'R') if !ctrl => load(app, |_, _| {}),
        _ => {}
    }
}

pub fn wheel(x: &mut ShelfPage, by: isize) {
    match &mut x.shown {
        Some(shown) => shown.view.wheel(by),
        None => x.list.wheel(by),
    }
}

/// Pasted into what is being looked for in the thing shown.
pub fn paste(x: &mut ShelfPage, words: &str) {
    if let Some(shown) = &mut x.shown {
        shown.view.paste(words);
    }
}

pub fn click(app: &mut App, x: u16, y: u16) {
    let all = app.shelf.things();
    let Some(me) = page(app) else { return };
    if me.shown.is_some() {
        return;
    }
    let Some(at) = me.list.hit(x, y) else { return };
    let again = me.list.at == at;
    me.list.at = at;
    if again {
        if let Some(thing) = all.get(at).cloned() {
            open_thing(app, thing);
        }
    }
}

// --- drawing it ----------------------------------------------------------------

/// The rows of a table written as CSV, at most `most` of them. A quoted cell
/// keeps its commas, its quotes and its line breaks.
fn table_rows(content: &str, between: char, most: usize) -> Vec<Vec<String>> {
    let mut rows = Vec::new();
    let mut row = Vec::new();
    let mut cell = String::new();
    let mut quoted = false;
    // Windows ends a line with two characters, the first of which is not
    // part of the last cell.
    let content = content.replace("\r\n", "\n");
    let mut chars = content.chars().peekable();
    let end = |cell: &mut String, row: &mut Vec<String>| row.push(text::one_line(&std::mem::take(cell)));
    while let Some(c) = chars.next() {
        if rows.len() == most {
            return rows;
        }
        if quoted {
            if c != '"' {
                cell.push(c);
            } else if chars.peek() == Some(&'"') {
                chars.next();
                cell.push('"');
            } else {
                quoted = false;
            }
        } else if c == '"' && cell.is_empty() {
            quoted = true;
        } else if c == between {
            end(&mut cell, &mut row);
        } else if c == '\n' {
            end(&mut cell, &mut row);
            rows.push(std::mem::take(&mut row));
        } else {
            cell.push(c);
        }
    }
    if !cell.is_empty() || !row.is_empty() {
        end(&mut cell, &mut row);
        rows.push(row);
    }
    rows
}

/// A table from its column `from` on: its headings, its rows, and how many
/// columns there was room for.
fn table(rows: &[Vec<String>], from: usize, cols: usize) -> (Line<'static>, Vec<Line<'static>>, usize) {
    let widest = rows.iter().map(Vec::len).max().unwrap_or(0);
    let empty = String::new();
    let cell = |row: &Vec<String>, c: usize| -> String { row.get(c).unwrap_or(&empty).clone() };
    let mut widths = Vec::new();
    let mut used = chrome::EDGE;
    for c in from..widest {
        let natural = rows.iter().map(|r| width(r.get(c).unwrap_or(&empty))).max().unwrap_or(0).max(1);
        let room = cols.saturating_sub(used + 1);
        // As wide as it is where nothing has to give way to it.
        let wide = if c + 1 == widest { natural.min(room) } else { natural.min(COLUMN) };
        if wide > room || (wide < natural.min(6) && !widths.is_empty()) {
            break;
        }
        widths.push(wide);
        used += wide + 2;
    }
    if widths.is_empty() && widest > from {
        widths.push(cols.saturating_sub(chrome::EDGE + 1).max(1));
    }
    // Numbers are set against the right, as numbers are read.
    let number: Vec<bool> = (0..widths.len())
        .map(|i| {
            let mut any = false;
            let all = rows.iter().skip(1).map(|r| cell(r, from + i)).filter(|x| !x.is_empty()).all(|x| {
                any = true;
                x.trim_start_matches(['$', '-', '+']).trim_end_matches('%').replace(',', "").parse::<f64>().is_ok()
            });
            all && any
        })
        .collect();
    let line = |row: &Vec<String>, style| {
        let mut spans = vec![Span::raw(" ".repeat(chrome::EDGE))];
        for (i, wide) in widths.iter().enumerate() {
            let said = cell(row, from + i);
            spans.push(Span::styled(if number[i] { text::pad_left(&said, *wide) } else { text::pad(&said, *wide) }, style));
            spans.push(Span::raw("  "));
        }
        Line::from(spans)
    };
    let head = rows.first().map(|r| line(r, theme::bold(theme::lit()))).unwrap_or_default();
    let body = rows.iter().skip(1).take(TABLE_ROWS - 1).map(|r| line(r, theme::text())).collect();
    (head, body, widths.len())
}

impl Shown {
    /// Its rows for a pane `cols` wide and `height` tall, made once.
    fn make(&mut self, cols: usize, height: usize) {
        let Some(seen) = &self.seen else { return };
        // Only a picture is drawn differently for how tall the window is.
        let key = (cols, if self.picture.is_some() { height } else { 0 }, self.column);
        if self.drawn == Some(key) {
            return;
        }
        self.drawn = Some(key);
        let content = seen.get("text").and_then(Value::as_str).unwrap_or("");
        let plain = |said: &str| Line::from(vec![Span::raw(" ".repeat(chrome::EDGE)), Span::styled(fit(said, cols.saturating_sub(chrome::EDGE + 1)), theme::dim())]);
        let mut rows;
        let mut more = Vec::new();
        self.heading = None;
        self.columns = 0;
        match s(seen, "show").as_str() {
            "image" if self.picture.is_some() => {
                let picture = self.picture.as_ref().expect("it is there");
                rows = Vec::new();
                for mut line in picture.rows(cols.saturating_sub(chrome::EDGE + 1), height.saturating_sub(2)) {
                    line.spans.insert(0, Span::raw(" ".repeat(chrome::EDGE)));
                    rows.push(line);
                }
                rows.push(Line::default());
                rows.push(plain(&format!("{} by {}", picture.size.0, picture.size.1)));
            }
            "text" if !self.table.is_empty() => {
                let (head, body, columns) = table(&self.table, self.column, cols);
                self.heading = Some(head);
                self.columns = columns;
                rows = body;
                if self.table.len() > TABLE_ROWS {
                    more.push(format!("The first {TABLE_ROWS} rows"));
                }
            }
            "text" => {
                let language = { let of = crate::highlight::language_of(&self.thing.name); if of.is_empty() { s(seen, "language").to_lowercase() } else { of } };
                rows = view::file(&text::clean(content), &language, true, cols);
            }
            "document" => rows = view::words(content, cols),
            "archive" => {
                let entries = items_of(seen, "entries");
                let sizes = entries.iter().map(|e| width(&bytes(n(e, "bytes")))).max().unwrap_or(0);
                rows = entries
                    .iter()
                    .map(|e| {
                        Line::from(vec![
                            Span::raw(" ".repeat(chrome::EDGE)),
                            Span::styled(text::pad_left(&bytes(n(e, "bytes")), sizes), theme::dim()),
                            Span::styled(format!("  {}", text::fit_left(&text::one_line(&s(e, "name")), cols.saturating_sub(sizes + 7))), theme::text()),
                        ])
                    })
                    .collect();
                if entries.is_empty() {
                    rows.push(plain("Empty"));
                }
                let left = (n(seen, "count") as usize).saturating_sub(entries.len());
                if left > 0 {
                    more.push(format!("and {}", count(left, "more file")));
                }
            }
            _ => {
                rows = vec![plain(&format!("{}, {}", self.thing.kind, bytes(n(seen, "bytes"))))];
                if ["audio", "video"].contains(&s(seen, "show").as_str()) {
                    rows.push(plain("o plays it"));
                } else if s(seen, "note").is_empty() {
                    rows.push(plain("Nothing to show here"));
                }
            }
        }
        let note = s(seen, "note");
        if !note.is_empty() {
            more.push(text::capitalized(&note));
        }
        if b(seen, "cut") {
            more.push("Only the start of it is shown".into());
        }
        if !more.is_empty() {
            rows.push(Line::default());
            rows.extend(more.iter().map(|x| plain(x)));
        }
        self.view.set(rows);
    }
}

pub fn draw(frame: &mut Frame, app: &mut App, area: Rect) {
    let all = app.shelf.things();
    let read = app.shelf.listing.is_some();
    let home = app.state.project_display();
    let App { screen: Screen::Page(Page::Shelf(x)), note, .. } = app else { return };
    if let Some(shown) = &mut x.shown {
        draw_shown(frame, area, shown, note);
        return;
    }
    let keys: &[chrome::Key] = match all.get(x.list.at) {
        Some(t) if t.build && t.project => &[("enter", "browse"), ("d", "download .zip"), ("s", "save as"), ("o", "open folder"), ("esc", "back")],
        Some(t) if t.build => &[("enter", "browse"), ("d", "download .zip"), ("s", "save as"), ("o", "open folder"), ("x", "delete"), ("esc", "back")],
        Some(_) => &[("enter", "view"), ("d", "download"), ("s", "save as"), ("o", "open outside"), ("x", "delete"), ("esc", "back")],
        None => &[("esc", "back")],
    };
    let body = chrome::page(frame, area, chrome::Page { title: "Shelf", sub: "", right: vec![Span::styled(home, theme::dim())], keys, note });
    if all.is_empty() {
        return chrome::empty(frame, body, if read { "Nothing made in this chat yet" } else { "Reading..." });
    }
    let cols = body.width as usize;
    let kinds = all.iter().map(|t| width(&t.kind)).max().unwrap_or(0);
    let metas = all.iter().map(|t| width(&t.meta)).max().unwrap_or(0);
    let names = cols.saturating_sub(chrome::EDGE + kinds + 2 + metas + 3).max(10);
    let (saving, saved) = (&x.saving, &x.saved);
    x.list.draw(frame.buffer_mut(), body, all.len(), 1, true, |i, here| {
        let t = &all[i];
        let (said, style) = if saving.as_ref() == Some(&t.path) {
            ("Saving...".to_string(), theme::lit())
        } else {
            match saved {
                Some(path) if *path == t.path => ("saved".to_string(), theme::good()),
                _ => (t.meta.clone(), theme::dim()),
            }
        };
        let name = if t.name.is_empty() { "This chat's code" } else { &t.name };
        vec![vec![
            Span::styled(text::pad(&t.kind, kinds + 2), theme::dim()),
            Span::styled(text::pad(name, names.min(cols.saturating_sub(chrome::EDGE + kinds + 6))), chrome::name(here)),
            Span::styled(format!("  {said}"), style),
        ]]
    });
}

fn draw_shown(frame: &mut Frame, area: Rect, shown: &mut Shown, note: &chrome::Note) {
    let across = shown.columns > 0 && shown.table.iter().map(Vec::len).max().unwrap_or(0) > shown.columns;
    let mut keys: Vec<chrome::Key> = vec![("arrows", "scroll")];
    if across {
        keys.push(("left, right", "columns"));
    }
    keys.extend([("/", "find"), ("d", "download"), ("s", "save as"), ("o", "open outside"), ("x", "delete"), ("esc", "back")]);
    let right = if across {
        let widest = shown.table.iter().map(Vec::len).max().unwrap_or(0);
        format!("columns {} to {} of {widest}", shown.column + 1, shown.column + shown.columns)
    } else {
        format!("{}  {}", shown.thing.kind, bytes(shown.thing.bytes))
    };
    let mut body = chrome::page(frame, area, chrome::Page { title: "Shelf", sub: &shown.thing.name, right: vec![Span::styled(right, theme::dim())], keys: &keys, note });
    if let Some(line) = shown.view.finding(area.width as usize) {
        frame.buffer_mut().set_line(area.x, body.bottom().min(area.bottom() - 1), &line, area.width);
    }
    if !shown.error.is_empty() {
        return chrome::empty(frame, body, &shown.error);
    }
    if shown.seen.is_none() {
        let share = if shown.got > 0.0 && shown.thing.bytes > 0.0 { format!(" {}", chrome::percent(shown.got / shown.thing.bytes)) } else { String::new() };
        return chrome::empty(frame, body, &format!("Reading...{share}"));
    }
    shown.make(body.width as usize, body.height as usize);
    if let Some(head) = &shown.heading {
        frame.buffer_mut().set_line(body.x, body.y, head, body.width);
        body.y += 1;
        body.height = body.height.saturating_sub(1);
    }
    shown.view.draw(frame.buffer_mut(), body);
}

#[cfg(test)]
mod tests {
    use super::*;

    fn said(line: &Line<'_>) -> String {
        line.spans.iter().map(|s| s.content.as_ref()).collect()
    }

    #[test]
    fn what_is_on_it_is_listed_with_the_build_first() {
        let all = things(&json!({
            "build": {"name": "tides", "files": 3, "updated": 0, "project": false, "page": "index.html"},
            "items": [{"path": "out/report.pdf", "name": "report.pdf", "kind": "pdf", "bytes": 2048, "added": 0}],
        }));
        assert_eq!((all[0].build, all[0].name.as_str(), all[0].meta.as_str(), all[0].page.as_str()), (true, "tides", "3 files", "index.html"));
        assert_eq!((all[1].kind.as_str(), all[1].meta.as_str()), ("PDF", "2.0 KB"));
        assert!(things(&json!({"build": null, "items": []})).is_empty());
    }

    #[test]
    fn a_project_that_was_only_opened_is_not_something_made() {
        let of = |listing: Value| Shelf { listing: Some(listing), ..Default::default() }.made();
        assert_eq!(of(json!({"build": {"files": 0, "project": true}, "items": []})), 0);
        assert_eq!(of(json!({"build": {"files": 2, "project": true}, "items": [{"path": "a"}]})), 2);
        assert_eq!(Shelf::default().made(), 0);
    }

    #[test]
    fn a_quoted_cell_keeps_what_is_in_it() {
        let rows = table_rows("name,said\r\n\"Doe, J\",\"a \"\"b\"\"\nc\"\nlast,", ',', 100);
        assert_eq!(rows, vec![vec!["name", "said"], vec!["Doe, J", "a \"b\" c"], vec!["last", ""]]);
        assert_eq!(table_rows("a\tb\n", '\t', 9), vec![vec!["a", "b"]]);
        assert_eq!(table_rows(&"x\n".repeat(50), ',', 10).len(), 10);
        assert!(table_rows("", ',', 10).is_empty());
    }

    #[test]
    fn a_table_is_drawn_in_columns_and_never_past_the_edge() {
        let rows = table_rows("place,height\nBrest,7.50\nSaint-Malo,13.1\n", ',', 100);
        let (head, body, columns) = table(&rows, 0, 40);
        assert_eq!(columns, 2);
        assert_eq!(said(&head), "   place       height  ");
        assert_eq!(said(&body[0]), "   Brest         7.50  ", "a number is set against the right");
        let wide = table_rows(&format!("{}\n{}\n", vec!["heading"; 30].join(","), vec!["value 日本"; 30].join(",")), ',', 100);
        for cols in 12..120 {
            for from in [0, 5, 29] {
                let (head, body, columns) = table(&wide, from, cols);
                assert!(columns >= 1);
                assert!(width(said(&head).trim_end()) <= cols && width(said(&body[0]).trim_end()) <= cols, "{cols} from {from}");
            }
        }
    }

    #[test]
    fn a_file_saved_over_itself_is_still_there() {
        let folder = std::env::temp_dir().join(format!("crucible-over-{}", std::process::id()));
        std::fs::create_dir_all(folder.join("in")).unwrap();
        let (file, other) = (folder.join("a.txt"), folder.join("b.txt"));
        std::fs::write(&file, "the tides").unwrap();
        std::fs::write(&other, "something else").unwrap();
        let said = |path: &Path| std::fs::read_to_string(path).unwrap();
        for itself in [file.clone(), folder.join("in/../a.txt")] {
            copy(&file, &itself).unwrap();
            assert_eq!(said(&file), "the tides", "{itself:?}");
        }
        #[cfg(unix)]
        {
            std::os::unix::fs::symlink(&file, folder.join("link.txt")).unwrap();
            std::fs::hard_link(&file, folder.join("twin.txt")).unwrap();
            for itself in ["link.txt", "twin.txt"] {
                copy(&file, &folder.join(itself)).unwrap();
                assert_eq!(said(&file), "the tides", "{itself}");
            }
        }
        copy(&file, &other).unwrap();
        assert_eq!(said(&other), "the tides");
        assert!(copy(&folder.join("gone.txt"), &other).is_err());
        assert_eq!(said(&other), "the tides", "nothing to copy, and nothing lost");
        std::fs::remove_dir_all(&folder).unwrap();
    }

    #[test]
    fn a_folder_typed_to_save_in_keeps_the_name() {
        let here = std::env::temp_dir();
        assert_eq!(target_of(&here, "new/", "a.pdf"), here.join("new/a.pdf"));
        assert_eq!(target_of(&here, "b.pdf", "a.pdf"), here.join("b.pdf"));
        assert_eq!(target_of(Path::new("/"), &here.to_string_lossy(), "a.pdf"), here.join("a.pdf"));
    }
}
