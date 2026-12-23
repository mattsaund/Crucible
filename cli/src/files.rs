// SPDX-License-Identifier: MIT
//! Files: the project's tree, a file beside it, and a search across it. What
//! the app's editor does is done by the person's own, which opens on the file
//! with one key and comes back here.

use crate::app::{App, External, Screen};
use crate::attach;
use crate::chrome;
use crate::commands;
use crate::highlight;
use crate::list::{self, List};
use crate::overlay::Item;
use crate::picture::Picture;
use crate::screens::{open_outside, project_root, Page};
use crate::state::{b, list as items_of, n, s};
use crate::text::{self, bytes, count, fit, fit_left, width};
use crate::theme;
use crate::view::{self, View};
use ratatui::crossterm::event::{KeyCode, KeyEvent, KeyModifiers};
use ratatui::layout::Rect;
use ratatui::text::{Line, Span};
use ratatui::Frame;
use serde_json::{json, Value};
use std::collections::HashSet;
use std::path::PathBuf;

/// The largest picture read to be drawn here.
const PICTURE: f64 = 64.0 * 1024.0 * 1024.0;

#[derive(Clone)]
struct Entry {
    path: String,
    name: String,
    dir: bool,
}

/// A search across the project, and what it found.
struct Search {
    query: String,
    case: bool,
    hits: Option<Vec<Value>>,
    cut: bool,
    list: List,
}

#[derive(Default)]
pub struct Files {
    entries: Vec<Entry>,
    /// The rows the tree shows: everything but what is in a folder that is
    /// not open.
    shown: Vec<usize>,
    open: HashSet<String>,
    list: List,
    loaded: bool,
    cut: bool,
    /// The file beside the tree.
    file: String,
    language: String,
    content: String,
    picture: Option<Picture>,
    problem: String,
    pub view: View,
    drawn: Option<(usize, usize)>,
    /// The line to go to once it is read, and the one the editor opens on.
    line: usize,
    in_view: bool,
    search: Option<Search>,
    /// How many actions the turn going on had taken when this last looked.
    actions: usize,
    /// How it was last drawn: whether both were beside each other, and where
    /// the tree ended.
    wide: bool,
    tree_cols: u16,
}

fn page(app: &mut App) -> Option<&mut Files> {
    match &mut app.screen {
        Screen::Page(Page::Files(x)) => Some(x),
        _ => None,
    }
}

/// Folders first at every level, then by name without regard to case.
fn sorted(mut entries: Vec<Entry>) -> Vec<Entry> {
    let dirs: HashSet<String> = entries.iter().filter(|e| e.dir).map(|e| e.path.clone()).collect();
    entries.sort_by_cached_key(|e| {
        let mut so_far = String::new();
        e.path
            .split('/')
            .map(|part| {
                if !so_far.is_empty() {
                    so_far.push('/');
                }
                so_far.push_str(part);
                (!dirs.contains(&so_far), part.to_lowercase())
            })
            .collect::<Vec<_>>()
    });
    entries
}

impl Files {
    fn unfold(&mut self) {
        let open = &self.open;
        let seen = |path: &str| path.match_indices('/').all(|(i, _)| open.contains(&path[..i]));
        self.shown = self.entries.iter().enumerate().filter(|(_, e)| seen(&e.path)).map(|(i, _)| i).collect();
    }

    fn here(&self) -> Option<&Entry> {
        self.shown.get(self.list.at).map(|i| &self.entries[*i])
    }

    /// Onto `path` in the tree, with every folder it is in open.
    fn go_to(&mut self, path: &str) {
        for (i, _) in path.match_indices('/') {
            self.open.insert(path[..i].to_string());
        }
        self.unfold();
        if let Some(at) = self.shown.iter().position(|i| self.entries[*i].path == path) {
            self.list.at = at;
        }
    }

    fn fold(&mut self, path: &str) {
        if !self.open.remove(path) {
            self.open.insert(path.to_string());
        }
        self.unfold();
    }
}

pub fn entering(app: &mut App) {
    load(app, None);
}

/// Read the tree, and end up on `then` in it.
fn load(app: &mut App, then: Option<String>) {
    app.call("project.tree", json!({"depth": 8, "limit": 5000}), move |app, result| {
        let Some(x) = page(app) else { return };
        x.loaded = true;
        let reply = match result {
            Ok(reply) => reply,
            Err(error) => {
                x.problem = text::capitalized(&error);
                return;
            }
        };
        let was = then.or_else(|| x.here().map(|e| e.path.clone()));
        x.cut = b(&reply, "cut");
        x.entries = sorted(items_of(&reply, "entries").iter().map(|e| Entry { path: s(e, "path"), name: text::one_line(&s(e, "name")), dir: b(e, "dir") }).collect());
        x.unfold();
        if let Some(path) = was {
            x.go_to(&path);
        }
    });
}

/// Show `path` beside the tree, at `line` when it is given. One that is
/// showing already is read again where it is.
fn show(app: &mut App, path: &str, line: usize) {
    let Some(x) = page(app) else { return };
    if x.file != path {
        x.view = View::default();
        x.content.clear();
        x.picture = None;
        x.drawn = None;
        x.file = path.to_string();
        x.line = 0;
    }
    if line > 0 {
        x.line = line;
        x.drawn = None;
    }
    x.problem.clear();
    let asked = path.to_string();
    app.call("project.read", json!({"path": path}), move |app, result| {
        let Some(x) = page(app).filter(|x| x.file == asked) else { return };
        let reply = match result {
            Ok(reply) => reply,
            Err(error) => {
                x.problem = text::capitalized(&error);
                return;
            }
        };
        x.drawn = None;
        x.language = highlight::language_of(&asked);
        if b(&reply, "image") {
            if n(&reply, "bytes") > PICTURE {
                x.problem = format!("A picture, {}", bytes(n(&reply, "bytes")));
                return;
            }
            let full = PathBuf::from(s(&reply, "full"));
            app.engine.away(move || {
                let made = std::fs::read(full).map_err(|e| e.to_string()).and_then(|raw| Picture::read(&raw));
                Box::new(move |app| {
                    let Some(x) = page(app).filter(|x| x.file == asked) else { return };
                    match made {
                        Ok(picture) => x.picture = Some(picture),
                        Err(error) => x.problem = text::capitalized(&error),
                    }
                })
            });
            return;
        }
        let content = s(&reply, "content");
        // No text has one of these in it, and nearly every other file does.
        if content.chars().take(8192).any(|c| c == '\0') {
            x.problem = "Not text. o opens it outside".into();
            return;
        }
        if content.is_empty() && s(&reply, "note").is_empty() {
            x.problem = "Empty".into();
            return;
        }
        x.content = text::clean(&content);
        // A document is shown as its words, which are not colored as code.
        if s(&reply, "kind") == "document" && !b(&reply, "editable") && s(&reply, "hash").is_empty() {
            x.language = String::new();
        }
        let note = s(&reply, "note");
        for said in [note.as_str(), if b(&reply, "cut") { "Only the start of it is shown" } else { "" }] {
            if !said.is_empty() {
                x.content.push_str(&format!("\n\n({said})"));
            }
        }
    });
}

fn edit(app: &mut App, path: &str) {
    let full = project_root(app).join(path);
    let line = page(app).map_or(0, |x| if x.file == path { x.line } else { 0 });
    app.external = Some(External::Edit(full, line));
}

/// Back from the editor: the file may be another now, and there may be more
/// of them.
pub fn returned(app: &mut App) {
    let Some(x) = page(app) else { return };
    let file = x.file.clone();
    load(app, None);
    if !file.is_empty() {
        show(app, &file, 0);
    }
}

/// An expert wrote something while this was open: read again, the tree and
/// the file.
pub fn on_push(app: &mut App) {
    let done = app.state.turns.last().map_or(0, |t| t.actions.len());
    let Some(x) = page(app) else { return };
    let grew = done > x.actions && x.loaded;
    x.actions = done;
    if grew {
        returned(app);
    }
}

fn search(app: &mut App, query: String, case: bool) {
    let Some(x) = page(app) else { return };
    x.search = Some(Search { query: query.clone(), case, hits: None, cut: false, list: List::default() });
    app.call("project.search", json!({"query": query, "case": case}), move |app, result| {
        let Some(at) = page(app).and_then(|x| x.search.as_mut()).filter(|at| at.query == query && at.case == case) else { return };
        match result {
            Ok(reply) => {
                at.cut = b(&reply, "cut");
                at.hits = Some(items_of(&reply, "results").to_vec());
            }
            Err(error) => {
                at.hits = Some(Vec::new());
                app.fail(&error);
            }
        }
    });
}

fn ask_search(app: &mut App) {
    let was = page(app).and_then(|x| x.search.as_ref()).map(|x| (x.query.clone(), x.case)).unwrap_or_default();
    app.type_in("Search the project", "", &was.0, false, false, move |app, query| {
        if !query.trim().is_empty() {
            search(app, query, was.1);
        }
    });
    app.verb("search");
}

/// Open a file by some of the letters of its name.
fn quick(app: &mut App) {
    let Some(x) = page(app) else { return };
    let files: Vec<String> = x.entries.iter().filter(|e| !e.dir).map(|e| e.path.clone()).collect();
    if files.is_empty() {
        return;
    }
    let all: Vec<Item> = files.iter().map(|path| Item::new(path, path)).collect();
    app.pick("Open a file", all, |app, item| {
        if let Some(x) = page(app) {
            x.in_view = true;
            x.go_to(&item.value);
        }
        show(app, &item.value, 0);
    });
    app.pick_by(move |typed| commands::files_like(files.iter(), typed, 200).into_iter().map(|path| Item::new(path, path)).collect());
}

fn rename(app: &mut App, path: String) {
    app.type_in("Rename or move", "", &path.clone(), false, false, move |app, to| {
        let to = to.trim().to_string();
        if to.is_empty() || to == path {
            return;
        }
        let from = path.clone();
        app.call("project.rename", json!({"path": path, "to": to}), move |app, result| {
            if let Err(error) = result {
                return app.fail(&error);
            }
            let moved = page(app).is_some_and(|x| x.file == from);
            if moved {
                show(app, &to, 0);
            }
            load(app, Some(to));
        });
    });
    app.verb("rename");
}

fn create(app: &mut App, folder: bool) {
    let Some(x) = page(app) else { return };
    // In the folder the cursor is on, or beside the file it is on.
    let base = match x.here() {
        Some(e) if e.dir => format!("{}/", e.path),
        Some(e) => e.path.rsplit_once('/').map_or(String::new(), |(dir, _)| format!("{dir}/")),
        None => String::new(),
    };
    app.type_in(if folder { "New folder" } else { "New file" }, "", &base, false, false, move |app, path| {
        let path = path.trim().trim_end_matches('/').to_string();
        if path.is_empty() {
            return;
        }
        app.call("project.create", json!({"path": path, "dir": folder}), move |app, result| {
            if let Err(error) = result {
                return app.fail(&error);
            }
            if !folder {
                show(app, &path, 0);
            }
            load(app, Some(path));
        });
    });
    app.verb("make");
}

fn remove(app: &mut App, path: String, dir: bool) {
    let body = if dir { "The folder and everything in it is deleted." } else { "The file is deleted." };
    app.ask(&format!("Delete {}?", fit_left(&path, 40)), &[body], "Delete", "Keep", move |app, yes| {
        if !yes {
            return;
        }
        app.say_until_done("Deleting");
        app.call("project.delete", json!({"path": path}), move |app, result| {
            app.unsay("Deleting");
            if let Err(error) = result {
                app.fail(&error);
            } else if let Some(x) = page(app) {
                if x.file == path || x.file.starts_with(&format!("{path}/")) {
                    x.file.clear();
                    x.in_view = false;
                }
            }
            load(app, None);
        });
    });
}

fn search_key(app: &mut App, key: KeyEvent) {
    let Some(x) = page(app) else { return };
    let Some(at) = &mut x.search else { return };
    let total = at.hits.as_ref().map_or(0, Vec::len);
    if at.list.key(key, total) {
        return;
    }
    match key.code {
        KeyCode::Esc | KeyCode::Char('q') | KeyCode::Left => x.search = None,
        KeyCode::Char('/') => ask_search(app),
        KeyCode::Char('c') => {
            let (query, case) = (at.query.clone(), !at.case);
            search(app, query, case);
        }
        KeyCode::Enter | KeyCode::Right => {
            let Some(hit) = at.hits.as_ref().and_then(|h| h.get(at.list.at)).cloned() else { return };
            let path = s(&hit, "path");
            x.in_view = true;
            x.go_to(&path);
            // Kept, to come back to for the next one.
            show(app, &path, (n(&hit, "line") as usize).max(1));
        }
        _ => {}
    }
}

/// A key for the file, when the keys are its own.
fn view_key(app: &mut App, key: KeyEvent) {
    let Some(x) = page(app) else { return };
    if x.view.key(key) {
        return;
    }
    let file = x.file.clone();
    match key.code {
        KeyCode::Esc | KeyCode::Tab | KeyCode::BackTab | KeyCode::Left | KeyCode::Char('h' | 'q') => x.in_view = false,
        KeyCode::Char('e') | KeyCode::Enter => edit(app, &file),
        KeyCode::Char(':') => {
            app.type_in("Go to line", "", "", false, false, |app, typed| {
                let Some(x) = page(app) else { return };
                if let Ok(line) = typed.trim().parse::<usize>() {
                    x.line = line.max(1);
                    x.drawn = None;
                }
            });
            app.verb("go");
        }
        _ => shared_key(app, key, Some((file, false))),
    }
}

/// The keys that do the same to the file showing and to the one chosen in
/// the tree.
fn shared_key(app: &mut App, key: KeyEvent, on: Option<(String, bool)>) {
    let ctrl = key.modifiers.contains(KeyModifiers::CONTROL);
    match key.code {
        KeyCode::Char('p') if ctrl => quick(app),
        KeyCode::Char('p') => quick(app),
        KeyCode::Char('s') if !ctrl => ask_search(app),
        KeyCode::Char('R') => returned(app),
        _ => {
            let Some((path, dir)) = on else { return };
            match key.code {
                KeyCode::Char('r') => rename(app, path),
                KeyCode::Char('x') | KeyCode::Delete if !ctrl => remove(app, path, dir),
                KeyCode::Char('a') if !ctrl => {
                    let full = project_root(app).join(&path);
                    attach::add(app, &full);
                    app.say("In the box");
                }
                KeyCode::Char('o') if !ctrl => {
                    let full = project_root(app).join(&path);
                    match open_outside(&full.to_string_lossy()) {
                        Ok(()) => app.say("Opened"),
                        Err(error) => app.fail(&error),
                    }
                }
                _ => {}
            }
        }
    }
}

pub fn key(app: &mut App, key: KeyEvent) {
    let Some(x) = page(app) else { return };
    // Back from a file it was opened for, a search is where it was.
    if x.in_view {
        return view_key(app, key);
    }
    if x.search.is_some() {
        return search_key(app, key);
    }
    if key.modifiers.contains(KeyModifiers::CONTROL) && key.code == KeyCode::Char('p') {
        return quick(app);
    }
    if x.list.key(key, x.shown.len()) {
        return;
    }
    let here = x.here().cloned();
    match key.code {
        KeyCode::Esc | KeyCode::Char('q') => app.back(),
        KeyCode::Tab => x.in_view = !x.file.is_empty(),
        KeyCode::Left | KeyCode::Char('h') => {
            let Some(e) = here else { return };
            if e.dir && x.open.contains(&e.path) {
                x.fold(&e.path);
            } else if let Some((parent, _)) = e.path.rsplit_once('/') {
                x.go_to(parent);
            }
        }
        KeyCode::Enter | KeyCode::Right | KeyCode::Char('l' | ' ') => open_here(app),
        KeyCode::Char('/') => ask_search(app),
        KeyCode::Char('n') => create(app, false),
        KeyCode::Char('N') => create(app, true),
        KeyCode::Char('e') => {
            if let Some(e) = here.filter(|e| !e.dir) {
                show(app, &e.path, 0);
                edit(app, &e.path);
            }
        }
        _ => shared_key(app, key, here.map(|e| (e.path, e.dir))),
    }
}

/// A folder opened or shut; a file shown, and gone into when it is showing.
fn open_here(app: &mut App) {
    let Some(x) = page(app) else { return };
    let Some(e) = x.here().cloned() else { return };
    if e.dir {
        return x.fold(&e.path);
    }
    let again = x.file == e.path;
    // With no room for both, showing it is going into it.
    x.in_view = again || !x.wide;
    if !again {
        show(app, &e.path, 0);
    }
}

pub fn wheel(x: &mut Files, column: u16, by: isize) {
    if x.in_view || (x.search.is_none() && x.wide && column > x.tree_cols) {
        x.view.wheel(by);
    } else if let Some(search) = &mut x.search {
        search.list.wheel(by);
    } else {
        x.list.wheel(by);
    }
}

pub fn click(app: &mut App, x: u16, y: u16) {
    let Some(me) = page(app) else { return };
    if let Some(at) = me.search.as_mut().filter(|_| !me.in_view) {
        if let Some(i) = at.list.hit(x, y) {
            at.list.at = i;
            search_key(app, KeyEvent::new(KeyCode::Enter, KeyModifiers::NONE));
        }
        return;
    }
    if me.wide && x > me.tree_cols {
        me.in_view = !me.file.is_empty();
        return;
    }
    if let Some(i) = me.list.hit(x, y).filter(|_| me.wide || !me.in_view) {
        me.in_view = false;
        me.list.at = i;
        open_here(app);
    }
}

pub fn draw(frame: &mut Frame, app: &mut App, area: Rect) {
    let home = app.state.project_display();
    let App { screen: Screen::Page(Page::Files(x)), note, .. } = app else { return };
    let showing = x.here().is_some_and(|e| e.path == x.file);
    let enter = if x.here().is_some_and(|e| e.dir) { "open or shut" } else if showing { "go into it" } else { "open" };
    let keys: &[chrome::Key] = if x.in_view {
        &[("arrows", "scroll"), ("/", "find"), (":", "line"), ("e", "edit"), ("a", "attach"), ("o", "open outside"), ("esc", "back")]
    } else if x.search.is_some() {
        &[("enter", "open"), ("/", "search again"), ("c", "match case"), ("esc", "back")]
    } else {
        &[("enter", enter), ("e", "edit"), ("p", "find by name"), ("/", "search"), ("n", "new"), ("N", "folder"), ("r", "rename"), ("x", "delete"), ("a", "attach"), ("esc", "back")]
    };
    let sub = if x.in_view || x.search.is_none() { x.file.clone() } else { String::new() };
    let body = chrome::page(frame, area, chrome::Page { title: "Files", sub: &sub, right: vec![Span::styled(home, theme::dim())], keys, note });
    x.wide = list::has_both(body);
    if let Some(search) = x.search.as_mut().filter(|_| !x.in_view) {
        return draw_search(frame, body, search);
    }
    if x.in_view {
        if let Some(line) = x.view.finding(area.width as usize) {
            frame.buffer_mut().set_line(area.x, body.bottom().min(area.bottom() - 1), &line, area.width);
        }
    }

    let (tree, view) = list::split(frame, body, body.width / 3, x.in_view);
    if let Some(tree) = tree {
        x.tree_cols = tree.right();
        if x.shown.is_empty() {
            let said = if !x.loaded { "Reading..." } else if !x.problem.is_empty() && x.entries.is_empty() { &x.problem } else { "Nothing in it yet" };
            chrome::empty(frame, tree, said);
        }
        let mut rows = tree;
        if x.cut && rows.height > 2 {
            rows.height -= 1;
            chrome::empty(frame, Rect { y: rows.bottom(), height: 1, ..tree }, "More files not listed");
        }
        let (shown, entries, open, file) = (&x.shown, &x.entries, &x.open, &x.file);
        x.list.draw(frame.buffer_mut(), rows, shown.len(), 1, !x.in_view, |i, here| {
            let e = &entries[shown[i]];
            let icon = if !e.dir { "  " } else if open.contains(&e.path) { "▾ " } else { "▸ " };
            let style = if e.dir { theme::lit() } else if e.path == *file { theme::flame() } else { chrome::name(here) };
            vec![vec![Span::raw("  ".repeat(e.path.matches('/').count().min(8))), Span::styled(icon, theme::dim()), Span::styled(e.name.clone(), if here { theme::bold(style) } else { style })]]
        });
    }
    let Some(view) = view else { return };
    if x.file.is_empty() {
        frame.buffer_mut().set_string(view.x, view.y, fit("Choose a file", view.width as usize), theme::faint());
        return;
    }
    if !x.problem.is_empty() {
        frame.buffer_mut().set_string(view.x, view.y, fit(&x.problem, view.width as usize), theme::dim());
        return;
    }
    x.make(view.width as usize, view.height as usize);
    x.view.draw(frame.buffer_mut(), view);
}

impl Files {
    /// The rows of the file for a pane this wide, made once.
    fn make(&mut self, cols: usize, height: usize) {
        // Only a picture is drawn differently for how tall the window is.
        let key = (cols, if self.picture.is_some() { height } else { 0 });
        if self.drawn == Some(key) {
            return;
        }
        self.drawn = Some(key);
        if let Some(picture) = &self.picture {
            let mut rows = picture.rows(cols, height.saturating_sub(2));
            rows.push(Line::default());
            rows.push(Line::from(Span::styled(format!("{} by {}", picture.size.0, picture.size.1), theme::dim())));
            return self.view.set(rows);
        }
        self.view.set(view::file(&self.content, &self.language, false, cols));
        if self.line > 0 {
            // The row its number is on, a few down from the top.
            let wanted = self.line.to_string();
            let row = self.view.rows.iter().position(|r| r.spans.first().is_some_and(|s| s.content.trim() == wanted));
            if let Some(row) = row {
                self.view.top = row.saturating_sub(height / 3);
            }
        }
    }
}

fn draw_search(frame: &mut Frame, body: Rect, search: &mut Search) {
    let cols = body.width as usize;
    let Some(hits) = &search.hits else { return chrome::empty(frame, body, "Searching...") };
    let found = if hits.is_empty() { "nothing".to_string() } else { count(hits.len(), "line") + if search.cut { ", more not shown" } else { "" } };
    let head = vec![
        Span::raw(" ".repeat(chrome::EDGE)),
        Span::styled(fit(&search.query, cols.saturating_sub(40)), theme::lit()),
        Span::styled(format!("   {found}{}", if search.case { ", matching case" } else { "" }), theme::dim()),
    ];
    frame.buffer_mut().set_line(body.x, body.y, &Line::from(text::fit_spans(head, cols)), body.width);
    let rows = Rect { y: body.y + 2, height: body.height.saturating_sub(2), ..body };
    let place = |hit: &Value| format!("{}:{}", s(hit, "path"), n(hit, "line") as u64);
    let places = hits.iter().map(|h| width(&place(h))).max().unwrap_or(0).min(cols * 2 / 5).max(8);
    search.list.draw(frame.buffer_mut(), rows, hits.len(), 1, true, |i, here| {
        let hit = &hits[i];
        vec![vec![
            Span::styled(text::pad(&fit_left(&place(hit), places), places), theme::lit()),
            Span::styled(format!("  {}", text::clean(&s(hit, "text")).trim()), chrome::name(here)),
        ]]
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    fn tree(paths: &[&str]) -> Files {
        let entries = paths.iter().map(|p| Entry { path: p.trim_end_matches('/').into(), name: p.trim_end_matches('/').rsplit('/').next().unwrap().into(), dir: p.ends_with('/') }).collect();
        let mut files = Files { entries: sorted(entries), loaded: true, ..Default::default() };
        files.unfold();
        files
    }

    fn rows(files: &Files) -> Vec<&str> {
        files.shown.iter().map(|i| files.entries[*i].path.as_str()).collect()
    }

    #[test]
    fn folders_come_first_and_start_shut() {
        let mut files = tree(&["README.md", "src/", "src/main.rs", "src/ui/", "src/ui/a.rs", "Docs/", "Docs/b.md", "a.txt"]);
        assert_eq!(rows(&files), vec!["Docs", "src", "a.txt", "README.md"]);
        files.fold("src");
        assert_eq!(rows(&files), vec!["Docs", "src", "src/ui", "src/main.rs", "a.txt", "README.md"]);
        // One that was open inside it is still open when it opens again.
        files.fold("src/ui");
        files.fold("src");
        assert_eq!(files.shown.len(), 4);
        files.fold("src");
        assert!(rows(&files).contains(&"src/ui/a.rs"));
    }

    #[test]
    fn going_to_a_file_opens_the_folders_it_is_in() {
        let mut files = tree(&["src/", "src/ui/", "src/ui/a.rs", "z.txt"]);
        files.go_to("src/ui/a.rs");
        assert_eq!(files.here().map(|e| e.path.as_str()), Some("src/ui/a.rs"));
        files.go_to("nothing/there.rs");
        assert_eq!(files.here().map(|e| e.path.as_str()), Some("src/ui/a.rs"));
    }

    #[test]
    fn a_line_is_gone_to_however_the_file_is_wrapped() {
        let mut files = tree(&["a.txt"]);
        files.content = (1..=80).map(|i| format!("{i} {}\n", "word ".repeat(12))).collect();
        files.line = 40;
        files.make(30, 12);
        let shown: String = files.view.rows[files.view.top + 4].spans.iter().map(|s| s.content.to_string()).collect();
        assert!(shown.trim_start().starts_with("40"), "{shown}");
    }
}
