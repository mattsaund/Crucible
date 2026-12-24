// SPDX-License-Identifier: MIT
//! What opens over everything else: a list to choose from, a question, a box
//! to type in, something to read.

use crate::app::App;
use crate::chrome::{self, hints, Key};
use crate::commands::{begun, names_a_folder, shellish};
use crate::composer::Composer;
use crate::state::{list, n, s, words};
use crate::text::{self, bytes, fit, fit_left, width, wrap};
use crate::theme::{self, p};
use crate::view::View;
use ratatui::crossterm::event::{KeyCode, KeyEvent, KeyModifiers};
use ratatui::layout::Rect;
use ratatui::style::Style;
use ratatui::text::{Line, Span};
use ratatui::widgets::{Block, BorderType, Borders, Clear, Widget};
use ratatui::Frame;
use serde_json::json;
use std::path::PathBuf;

#[derive(Clone, Default)]
pub struct Item {
    pub label: String,
    pub hint: String,
    pub value: String,
    pub on: bool,
    pub off: bool,
    /// A heading over the ones after it, which nothing can land on.
    pub head: bool,
}

impl Item {
    pub fn new(label: &str, value: &str) -> Item {
        Item { label: label.into(), value: value.into(), ..Default::default() }
    }
    pub fn head(label: &str) -> Item {
        Item { label: label.into(), head: true, ..Default::default() }
    }
    pub fn hint(mut self, hint: &str) -> Item {
        self.hint = hint.into();
        self
    }
    pub fn on(mut self, on: bool) -> Item {
        self.on = on;
        self
    }
    pub fn off(mut self, off: bool) -> Item {
        self.off = off;
        self
    }
}

type Chosen = Box<dyn FnOnce(&mut App, Item)>;
type Answered = Box<dyn FnOnce(&mut App, bool)>;
type Typed = Box<dyn FnOnce(&mut App, String)>;
/// What there is to choose from for what has been typed.
type Found = Box<dyn Fn(&str) -> Vec<Item>>;

pub struct Picker {
    pub title: String,
    pub items: Vec<Item>,
    pub at: usize,
    top: usize,
    pub filter: String,
    then: Option<Chosen>,
    /// What ctrl+x does to the one chosen, and what it is called.
    other: Option<(&'static str, Chosen)>,
    /// How what is typed narrows the list, when it is not by which of them
    /// have it in them.
    by: Option<Found>,
    /// What is said when nothing matches what is typed.
    none: &'static str,
    /// Whether what is typed can be the answer, when nothing matches it.
    free: bool,
    /// In a list of what is in a folder: where a path that is typed goes on
    /// from, whether a file will do, and whether the one typed is there.
    base: Option<(PathBuf, bool)>,
    there: bool,
    /// Where each row was drawn, for a click.
    placed: Vec<(u16, usize)>,
    area: Rect,
}

impl Picker {
    fn shown(&self) -> Vec<usize> {
        if self.by.is_some() {
            return (0..self.items.len()).collect();
        }
        let wanted = self.filter.to_lowercase();
        let hit = |item: &Item| item.label.to_lowercase().contains(&wanted) || item.hint.to_lowercase().contains(&wanted);
        self.items.iter().enumerate().filter(|(_, item)| wanted.is_empty() || (!item.head && hit(item))).map(|(i, _)| i).collect()
    }

    fn landing(&self) -> Vec<usize> {
        self.shown().into_iter().filter(|i| !self.items[*i].head).collect()
    }

    /// Something typed, which narrows the list to what has it.
    pub fn typed(&mut self, more: &str) {
        self.filter.push_str(more);
        self.settle();
    }

    /// On one that is showing.
    fn settle(&mut self) {
        if let Some(found) = &self.by {
            self.items = found(&self.filter);
            // The best of them first, so the first is the one meant.
            self.at = 0;
            self.top = 0;
        }
        let shown = self.landing();
        if !shown.contains(&self.at) {
            self.at = shown.first().copied().unwrap_or(0);
        }
        self.there = self.base.as_ref().is_none_or(|(folder, files)| {
            let path = folder.join(shellish(&self.filter));
            path.is_dir() || *files && path.exists()
        });
    }

    /// What is typed, gone on with as far as there is one way to.
    fn complete(&mut self) -> bool {
        let more = self.base.as_ref().filter(|_| !self.filter.is_empty()).and_then(|(folder, _)| complete_path(&self.filter, folder));
        if let Some(more) = more {
            self.filter = more;
            self.settle();
            return true;
        }
        false
    }

    fn step(&mut self, by: isize) {
        let shown = self.landing();
        let place = shown.iter().position(|i| *i == self.at).unwrap_or(0) as isize;
        let last = (shown.len() as isize - 1).max(0);
        // One step past an end is the other end. A page is not.
        let next = match place + by {
            to if by.abs() == 1 => to.rem_euclid(last + 1),
            to => to.clamp(0, last),
        };
        if let Some(i) = shown.get(next as usize) {
            self.at = *i;
        }
    }

    /// Whether the line that says it can be typed into is worth its room.
    fn searches(&self) -> bool {
        self.free || self.by.is_some() || !self.filter.is_empty() || self.items.len() > 8
    }
}

pub struct Ask {
    pub title: String,
    pub body: Vec<String>,
    pub yes: String,
    pub no: String,
    pub on_yes: bool,
    then: Option<Answered>,
    placed: [Rect; 2],
}

pub struct Typing {
    pub title: String,
    pub hint: String,
    pub secret: bool,
    /// What is typed is a path, which Tab goes on with.
    pub path: bool,
    /// What Enter does with it, in a word.
    pub verb: &'static str,
    pub field: Composer,
    cols: usize,
    /// Where what is typed was drawn, and which row of it is first.
    placed: (Rect, usize),
    then: Option<Typed>,
}

pub struct Reader {
    pub title: String,
    pub view: View,
    /// What is in it, laid out for a window this many columns wide, and how
    /// wide the one it was last laid out for was.
    rows: Box<dyn Fn(usize) -> Vec<Line<'static>>>,
    cols: usize,
}

impl Reader {
    fn lay_out(&mut self, cols: usize) {
        if cols != self.cols {
            self.cols = cols;
            self.view.set((self.rows)(cols));
        }
    }
}

pub enum Overlay {
    Picker(Picker),
    Ask(Ask),
    Typing(Typing),
    Read(Reader),
}

/// What is looked for in the machine's folders.
#[derive(Clone, Default)]
pub struct Wanted {
    pub folder: bool,
    /// Where a folder will do, whether a file does as well.
    pub either: bool,
    /// The folder just come up out of, to be on.
    pub from: String,
    /// The endings of the files to show, or none for all of them.
    pub endings: &'static [&'static str],
}

impl App {
    pub fn pick(&mut self, title: &str, items: Vec<Item>, then: impl FnOnce(&mut App, Item) + 'static) {
        let at = items.iter().position(|i| i.on && !i.head).or_else(|| items.iter().position(|i| !i.head)).unwrap_or(0);
        self.overlay = Some(Overlay::Picker(Picker {
            title: title.into(),
            items,
            at,
            top: 0,
            filter: String::new(),
            then: Some(Box::new(then)),
            other: None,
            by: None,
            none: "Nothing",
            free: false,
            base: None,
            there: true,
            placed: Vec::new(),
            area: Rect::default(),
        }));
    }

    /// Something else that can be done to the ones in the list just opened,
    /// with ctrl+x, since every plain letter narrows it.
    pub fn pick_other(&mut self, called: &'static str, then: impl FnOnce(&mut App, Item) + 'static) {
        if let Some(Overlay::Picker(m)) = &mut self.overlay {
            m.other = Some((called, Box::new(then)));
        }
    }

    /// Narrow the list just opened by `found`, which is given what is typed.
    pub fn pick_by(&mut self, found: impl Fn(&str) -> Vec<Item> + 'static) {
        if let Some(Overlay::Picker(m)) = &mut self.overlay {
            m.by = Some(Box::new(found));
        }
    }

    /// Where to look instead, when the list just opened is not all there is.
    pub fn pick_none(&mut self, said: &'static str) {
        if let Some(Overlay::Picker(m)) = &mut self.overlay {
            m.none = said;
        }
    }

    /// Take what is typed as it is, when nothing in the list is it.
    pub fn pick_free(&mut self) {
        if let Some(Overlay::Picker(m)) = &mut self.overlay {
            m.free = true;
        }
    }

    /// Open the list just made on the one with this value.
    pub fn pick_at(&mut self, value: &str) {
        if let Some(Overlay::Picker(m)) = &mut self.overlay {
            if let Some(at) = m.items.iter().position(|i| !i.head && i.value == value) {
                m.at = at;
            }
        }
    }

    pub fn ask(&mut self, title: &str, body: &[&str], yes: &str, no: &str, then: impl FnOnce(&mut App, bool) + 'static) {
        // What was said was about what was done before this.
        self.note = None;
        self.overlay = Some(Overlay::Ask(Ask {
            title: title.into(),
            body: body.iter().map(|s| (*s).to_string()).collect(),
            yes: yes.into(),
            no: no.into(),
            on_yes: true,
            then: Some(Box::new(then)),
            placed: [Rect::default(); 2],
        }));
    }

    pub fn type_in(&mut self, title: &str, hint: &str, value: &str, secret: bool, multi: bool, then: impl FnOnce(&mut App, String) + 'static) {
        self.overlay = Some(Overlay::Typing(Typing {
            title: title.into(),
            hint: hint.into(),
            secret,
            path: false,
            verb: "save",
            field: Composer::with(value, multi),
            cols: 60,
            placed: Default::default(),
            then: Some(Box::new(then)),
        }));
    }

    /// What Enter does with what is being typed, where it is not saved.
    pub fn verb(&mut self, verb: &'static str) {
        if let Some(Overlay::Typing(m)) = &mut self.overlay {
            m.verb = verb;
        }
    }

    /// A path, typed: Tab goes on with it.
    pub fn type_path(&mut self, title: &str, value: &str, then: impl FnOnce(&mut App, String) + 'static) {
        self.type_in(title, "tab completes", value, false, false, then);
        if let Some(Overlay::Typing(m)) = &mut self.overlay {
            m.path = true;
        }
    }

    pub fn read(&mut self, title: &str, rows: impl Fn(usize) -> Vec<Line<'static>> + 'static) {
        let mut reader = Reader { title: title.into(), view: View::default(), rows: Box::new(rows), cols: 0 };
        reader.lay_out(self.feed.area.width.max(20) as usize);
        self.overlay = Some(Overlay::Read(reader));
    }

    /// Choose a folder, or a file, from what is on this machine: in at a
    /// folder, up at "..", or straight to a path that is typed.
    pub fn browse(&mut self, title: &str, start: &str, wanted: Wanted, then: impl FnOnce(&mut App, String) + 'static) {
        let endings: Vec<&str> = wanted.endings.to_vec();
        let title = title.to_string();
        // Where something was last chosen, when there is no better place.
        let start = if start.is_empty() { self.browsed.clone() } else { start.to_string() };
        self.call("browse", json!({"path": start, "files": !wanted.folder || wanted.either, "extensions": endings}), move |app, result| {
            let found = match result {
                Ok(found) => found,
                // Where it was to start is gone: from home instead.
                Err(_) if !start.is_empty() => return app.browse(&title, "", wanted, then),
                Err(error) => return app.fail(&error),
            };
            let here = s(&found, "path");
            let mut items = Vec::new();
            if wanted.folder {
                items.push(Item::new("Use this folder", ".").hint(&fit_left(&crate::commands::homely(&here), 44)));
            }
            if !s(&found, "parent").is_empty() {
                items.push(Item::new("..", ".."));
            }
            items.extend(words(&found, "entries").iter().map(|name| Item::new(&format!("{name}/"), &format!("{name}/"))));
            items.extend(list(&found, "files").iter().map(|f| Item::new(&s(f, "name"), &s(f, "name")).hint(&bytes(n(f, "bytes")))));
            // On what was come up out of, and otherwise on what is most likely
            // wanted: this folder where only a folder will do, and what is in
            // it where a file will.
            let from = items.iter().position(|i| !wanted.from.is_empty() && i.value == wanted.from);
            let at = from.or_else(|| items.iter().position(|i| wanted.folder && !wanted.either || !matches!(i.value.as_str(), "." | "..")));
            let again = title.clone();
            let (listed, files) = (items.iter().map(|i| i.value.clone()).collect::<Vec<_>>(), !wanted.folder || wanted.either);
            let base = PathBuf::from(&here);
            app.pick(&title, items, move |app, item| {
                let base = std::path::Path::new(&here);
                let mut wanted = Wanted { from: String::new(), ..wanted };
                match item.value.as_str() {
                    "." => {
                        app.browsed = here.clone();
                        then(app, here);
                    }
                    ".." => {
                        wanted.from = base.file_name().map(|name| format!("{}/", name.to_string_lossy())).unwrap_or_default();
                        app.browse(&again, &s(&found, "parent"), wanted, then);
                    }
                    typed => {
                        // One of the list is what it is called. A path that
                        // was typed is read as a shell would.
                        let whole = if listed.iter().any(|name| name == typed) { base.join(typed) } else { base.join(shellish(typed)) };
                        let path: PathBuf = whole.components().collect(); // without a slash at its end
                        if path.is_dir() {
                            app.browse(&again, &path.to_string_lossy(), wanted, then);
                        } else if path.exists() && files {
                            app.browsed = path.parent().map(|p| p.to_string_lossy().to_string()).unwrap_or_default();
                            then(app, path.to_string_lossy().to_string());
                        } else {
                            app.fail(&format!("{typed} is not there"));
                        }
                    }
                }
            });
            if let Some(Overlay::Picker(m)) = &mut app.overlay {
                (m.free, m.base) = (true, Some((base, files)));
                m.at = at.unwrap_or(m.at);
            }
        });
    }
}

/// As much more of the path typed so far as there is only one way to go on
/// with, and what there is when there are several.
pub fn complete_path(typed: &str, base: &std::path::Path) -> Option<String> {
    let (folder, start, lead) = begun(typed, base);
    if names_a_folder(start, lead) {
        return Some(format!("{typed}/"));
    }
    let mut found: Vec<String> = std::fs::read_dir(folder)
        .ok()?
        .flatten()
        .filter(|e| start.starts_with('.') || !e.file_name().to_string_lossy().starts_with('.'))
        .map(|e| e.file_name().to_string_lossy().to_string() + if e.path().is_dir() { "/" } else { "" })
        .filter(|name| name.starts_with(start))
        .collect();
    found.sort();
    let first = found.first()?.clone();
    let common = found.iter().fold(first, |so_far, name| so_far.chars().zip(name.chars()).take_while(|(a, b)| a == b).map(|(a, _)| a).collect());
    (common.len() > start.len()).then(|| format!("{lead}{common}"))
}

/// A key for whatever is open. It is put back unless the key finished it.
pub fn key(app: &mut App, key: KeyEvent) {
    let Some(overlay) = app.overlay.take() else { return };
    let ctrl = key.modifiers.contains(KeyModifiers::CONTROL);
    let cancel = key.code == KeyCode::Esc || (ctrl && key.code == KeyCode::Char('c'));
    match overlay {
        Overlay::Picker(mut m) => {
            if cancel {
                // What was typed goes first, then the list.
                if key.code == KeyCode::Esc && !m.filter.is_empty() {
                    m.filter.clear();
                    m.settle();
                    app.overlay = Some(Overlay::Picker(m));
                }
                return;
            }
            match key.code {
                KeyCode::Up => m.step(-1),
                KeyCode::Down => m.step(1),
                KeyCode::Char('p') if ctrl => m.step(-1),
                KeyCode::Char('n') if ctrl => m.step(1),
                KeyCode::BackTab => m.step(-1),
                KeyCode::Tab => {
                    if !m.complete() {
                        m.step(1);
                    }
                }
                KeyCode::PageUp => m.step(-8),
                KeyCode::PageDown => m.step(8),
                KeyCode::Home => m.step(-100_000),
                KeyCode::End => m.step(100_000),
                KeyCode::Enter => return choose(app, m),
                KeyCode::Char('x') if ctrl && m.other.is_some() => {
                    if m.landing().contains(&m.at) {
                        let item = m.items[m.at].clone();
                        if let Some((_, then)) = m.other.take() {
                            return then(app, item);
                        }
                    }
                }
                KeyCode::Backspace => {
                    m.filter.pop();
                    m.settle();
                }
                KeyCode::Char(c) if !ctrl => m.typed(&c.to_string()),
                _ => {}
            }
            app.overlay = Some(Overlay::Picker(m));
        }
        Overlay::Ask(mut m) => {
            let answer = match key.code {
                KeyCode::Enter => Some(m.on_yes),
                KeyCode::Char('y' | 'Y') => Some(true),
                KeyCode::Char('n' | 'N') | KeyCode::Esc => Some(false),
                KeyCode::Char('c') if ctrl => Some(false),
                KeyCode::Left | KeyCode::Right | KeyCode::Tab | KeyCode::BackTab | KeyCode::Up | KeyCode::Down => {
                    m.on_yes = !m.on_yes;
                    None
                }
                _ => None,
            };
            if let Some(yes) = answer {
                if let Some(then) = m.then.take() {
                    then(app, yes);
                }
                return;
            }
            app.overlay = Some(Overlay::Ask(m));
        }
        Overlay::Typing(mut m) => {
            if cancel {
                return;
            }
            let plain_enter = key.code == KeyCode::Enter && !key.modifiers.intersects(KeyModifiers::SHIFT | KeyModifiers::ALT);
            let save = if m.field.multi { ctrl && key.code == KeyCode::Char('s') || plain_enter && m.field.text.is_empty() } else { plain_enter };
            if save {
                if let Some(then) = m.then.take() {
                    let value = m.field.expanded();
                    then(app, value);
                }
                return;
            }
            if m.path && key.code == KeyCode::Tab {
                if let Some(more) = complete_path(&m.field.text, &app.folder) {
                    m.field.set(&more);
                }
            } else if m.field.multi && plain_enter {
                m.field.insert("\n");
            } else {
                let cols = m.cols;
                m.field.key(key, cols);
            }
            app.overlay = Some(Overlay::Typing(m));
        }
        Overlay::Read(mut m) => {
            if m.view.key(key) {
                app.overlay = Some(Overlay::Read(m));
                return;
            }
            if !cancel && !matches!(key.code, KeyCode::Char('q') | KeyCode::Enter) {
                app.overlay = Some(Overlay::Read(m));
            }
        }
    }
}

fn choose(app: &mut App, mut m: Picker) {
    let item = if m.landing().contains(&m.at) {
        m.items[m.at].clone()
    } else if m.free && m.there && !m.filter.trim().is_empty() {
        Item::new(m.filter.trim(), m.filter.trim())
    } else {
        app.overlay = Some(Overlay::Picker(m));
        return;
    };
    if item.off {
        app.overlay = Some(Overlay::Picker(m));
        return;
    }
    if let Some(then) = m.then.take() {
        then(app, item);
    }
}

pub fn wheel(app: &mut App, by: isize) {
    match &mut app.overlay {
        Some(Overlay::Read(m)) => m.view.wheel(by),
        Some(Overlay::Picker(m)) => m.step(by.signum()),
        _ => {}
    }
}

/// A click on a row chooses it, one on a button presses it, and one outside
/// a list puts it away.
pub fn click(app: &mut App, x: u16, y: u16) {
    let Some(overlay) = app.overlay.take() else { return };
    let inside = |r: Rect| x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
    match overlay {
        Overlay::Picker(mut m) => {
            if !inside(m.area) {
                return;
            }
            if let Some((_, i)) = m.placed.iter().find(|(at, _)| *at == y) {
                m.at = *i;
                return choose(app, m);
            }
            app.overlay = Some(Overlay::Picker(m));
        }
        Overlay::Ask(mut m) => {
            let answer = if inside(m.placed[0]) { Some(true) } else if inside(m.placed[1]) { Some(false) } else { None };
            match (answer, m.then.take()) {
                (Some(yes), Some(then)) => then(app, yes),
                (_, then) => {
                    m.then = then;
                    app.overlay = Some(Overlay::Ask(m));
                }
            }
        }
        Overlay::Typing(mut m) => {
            let (area, top) = m.placed;
            if inside(area) {
                m.field.click(m.cols, (y - area.y) as usize + top, (x - area.x) as usize);
            }
            app.overlay = Some(Overlay::Typing(m));
        }
        other => app.overlay = Some(other),
    }
}

fn panel(frame: &mut Frame, area: Rect, title: &str) -> Rect {
    frame.render_widget(Clear, area);
    let room = (area.width as usize).saturating_sub(6);
    let block = Block::default()
        .borders(Borders::ALL)
        .border_type(BorderType::Rounded)
        .border_style(theme::fg(p().flame))
        .title(Span::styled(format!(" {} ", fit(title, room)), theme::bold(theme::lit())));
    let inner = block.inner(area);
    block.render(area, frame.buffer_mut());
    inner
}

fn centered(screen: Rect, cols: usize, rows: usize) -> Rect {
    let w = (cols as u16).min(screen.width.saturating_sub(2)).max(10);
    let h = (rows as u16).min(screen.height.saturating_sub(2)).max(3);
    Rect { x: screen.x + (screen.width - w) / 2, y: screen.y + (screen.height - h) / 2, width: w, height: h }
}

fn draw_picker(frame: &mut Frame, screen: Rect, m: &mut Picker) {
    let shown = m.shown();
    let widest = |of: fn(&Item) -> usize| m.items.iter().filter(|i| !i.head).map(of).max().unwrap_or(0);
    let (labels, hints_) = (widest(|i| width(&i.label)), widest(|i| width(&i.hint)));
    let mut keys: Vec<Key<'_>> = vec![("enter", "choose")];
    if m.base.is_some() && !m.filter.is_empty() {
        keys.push(("tab", "complete"));
    }
    if let Some((called, _)) = &m.other {
        keys.push(("ctrl+x", *called));
    }
    keys.push(("esc", "back"));
    let searches = usize::from(m.searches());
    // As wide as the widest of either column in it, whatever is filtered, so
    // that it holds still as it is typed into.
    let cols = (labels + hints_ + 13).max(width(&m.title) + 8).clamp(48, 100);
    let area = centered(screen, cols, m.items.len().clamp(1, 18) + searches + 4);
    let inner = panel(frame, area, &m.title);
    let cols = inner.width as usize;
    let mut y = inner.y;
    if searches > 0 {
        let line = if m.filter.is_empty() {
            Line::from(Span::styled("   type to filter", theme::faint()))
        } else {
            // The end of a long one, which is what is being typed.
            Line::from(vec![Span::raw("   "), Span::styled(format!("{}▏", fit_left(&m.filter, cols.saturating_sub(5))), theme::lit())])
        };
        frame.buffer_mut().set_line(inner.x, y, &line, inner.width);
        y += 1;
    }
    let height = (inner.bottom().saturating_sub(y + 2) as usize).max(1);
    let place = shown.iter().position(|i| *i == m.at).unwrap_or(0);
    if shown.iter().take(place).all(|i| m.items[*i].head) {
        m.top = 0;   // with the heading it is under
    }
    chrome::keep_in_view(place, &mut m.top, height);
    m.top = m.top.min(shown.len().saturating_sub(height));
    let top = m.top;
    let hint_cols = hints_.min((cols / 2).max(cols.saturating_sub(labels + 9)));
    let label_cols = labels.min(cols.saturating_sub(5 + 1 + if hint_cols > 0 { hint_cols + 3 } else { 0 }));
    m.placed.clear();
    m.area = area;
    for (row, index) in shown.iter().skip(top).take(height).enumerate() {
        let item = &m.items[*index];
        let y = y + row as u16;
        if item.head {
            frame.buffer_mut().set_line(inner.x, y, &Line::from(vec![Span::raw("   "), Span::styled(item.label.clone(), theme::faint())]), inner.width);
            continue;
        }
        let here = *index == m.at;
        let style = if item.off { theme::faint() } else { chrome::name(here) };
        let mut spans = vec![chrome::mark(here), Span::styled(if item.on { "✓ " } else { "  " }, theme::good()), Span::styled(text::pad(&item.label, label_cols), style)];
        if !item.hint.is_empty() {
            spans.push(Span::styled(format!("   {}", fit(&item.hint, hint_cols)), theme::faint()));
        }
        frame.buffer_mut().set_line(inner.x, y, &chrome::row(spans, cols, here), inner.width);
        m.placed.push((y, *index));
    }
    if m.landing().is_empty() {
        let said = match m.free && !m.filter.trim().is_empty() {
            true if m.base.is_none() => "Enter uses it",
            true if m.there => "Enter goes there",
            true => "Not there",
            false => m.none,
        };
        frame.buffer_mut().set_string(inner.x + 3, y, said, theme::faint());
    }
    chrome::scrollbar(frame.buffer_mut(), Rect { x: inner.x, y, width: inner.width, height: height as u16 }, top, shown.len());
    frame.buffer_mut().set_line(inner.x + 2, inner.bottom() - 1, &hints(&keys, cols.saturating_sub(3)), inner.width.saturating_sub(2));
}

pub fn draw(frame: &mut Frame, app: &mut App) {
    let screen = frame.area();
    let note = &app.note;
    let Some(overlay) = app.overlay.as_mut() else { return };
    match overlay {
        Overlay::Picker(m) => draw_picker(frame, screen, m),
        Overlay::Ask(m) => {
            let cols = 60usize.min(screen.width.saturating_sub(6) as usize);
            let mut lines: Vec<Line<'static>> = Vec::new();
            let lead = [Span::raw("  ")];
            for said in &m.body {
                lines.extend(wrap(&[Span::styled(said.clone(), theme::text())], cols, &lead, &lead));
            }
            let area = centered(screen, cols + 4, lines.len() + 5);
            let inner = panel(frame, area, &m.title);
            for (y, line) in lines.iter().enumerate().take(inner.height.saturating_sub(2) as usize) {
                frame.buffer_mut().set_line(inner.x, inner.y + 1 + y as u16, line, inner.width);
            }
            let mut x = inner.x + 2;
            let y = inner.bottom() - 1;
            for (i, (label, here)) in [(&m.yes, m.on_yes), (&m.no, !m.on_yes)].into_iter().enumerate() {
                let label = format!(" {label} ");
                let wide = width(&label) as u16;
                let style = if here { Style::default().fg(p().ink).bg(p().flame) } else { theme::dim() };
                frame.buffer_mut().set_string(x, y, &label, style);
                m.placed[i] = Rect { x, y, width: wide, height: 1 };
                x += wide + 2;
            }
        }
        Overlay::Typing(m) => {
            let cols = 76usize.min(screen.width.saturating_sub(4) as usize);
            let field_cols = cols.saturating_sub(5).max(4);
            m.cols = field_cols;
            let rows = m.field.rows(field_cols);
            let tall = if m.field.multi { (rows.len() + 1).clamp(6, (screen.height as usize).saturating_sub(8).max(6)) } else { rows.len().clamp(1, 4) };
            let extra = if m.hint.is_empty() { 4 } else { 5 };
            let area = centered(screen, cols, tall + extra);
            let inner = panel(frame, area, &m.title);
            let (row, col) = m.field.caret(field_cols);
            let top = (row + 1).saturating_sub(tall);
            for (y, (start, end)) in rows.iter().skip(top).take(tall).enumerate() {
                let piece = &m.field.text[*start..*end];
                let shown = if m.secret { "•".repeat(piece.chars().count()) } else { piece.to_string() };
                frame.buffer_mut().set_string(inner.x + 2, inner.y + y as u16, shown, theme::text());
            }
            m.placed = (Rect { x: inner.x + 2, y: inner.y, width: field_cols as u16 + 1, height: tall as u16 }, top);
            let col = if m.secret { m.field.text[rows[row].0..m.field.at.max(rows[row].0)].chars().count() } else { col };
            frame.set_cursor_position((inner.x + 2 + col as u16, inner.y + (row - top) as u16));
            let foot = inner.bottom() - 1;
            if !m.hint.is_empty() && foot > inner.y + tall as u16 {
                let hint = Span::styled(fit(&m.hint, field_cols), theme::faint());
                frame.buffer_mut().set_line(inner.x + 2, foot - 1, &Line::from(hint), inner.width - 2);
            }
            let keys: &[Key<'_>] = &[(if m.field.multi { "ctrl+s" } else { "enter" }, m.verb), ("esc", "back")];
            if foot >= inner.y + tall as u16 {
                frame.buffer_mut().set_line(inner.x + 1, foot, &hints(keys, field_cols), inner.width - 1);
            }
        }
        Overlay::Read(m) => {
            m.lay_out(screen.width as usize);
            frame.render_widget(Clear, screen);
            let right = if m.view.rows.len() > m.view.height && m.view.height > 0 {
                format!("{} of {}", (m.view.top + m.view.height).min(m.view.rows.len()), m.view.rows.len())
            } else {
                String::new()
            };
            let page = chrome::Page {
                title: &m.title,
                sub: "",
                right: vec![Span::styled(right, theme::dim())],
                keys: &[("arrows", "scroll"), ("/", "find"), ("esc", "back")],
                note,
            };
            let body = chrome::page(frame, screen, page);
            m.view.draw(frame.buffer_mut(), body);
            if let Some(line) = m.view.finding(screen.width as usize) {
                frame.buffer_mut().set_line(screen.x, body.bottom().min(screen.bottom() - 1), &line, screen.width);
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_path_is_gone_on_with_as_far_as_there_is_one_way() {
        let folder = std::env::temp_dir().join(format!("crucible-complete-{}", std::process::id()));
        std::fs::create_dir_all(folder.join("models/small")).unwrap();
        std::fs::write(folder.join("models/small.gguf"), "").unwrap();
        std::fs::write(folder.join("models/.hidden"), "").unwrap();
        assert_eq!(complete_path("mo", &folder).as_deref(), Some("models/"));
        assert_eq!(complete_path("models/", &folder).as_deref(), Some("models/small"));
        assert_eq!(complete_path("models/small", &folder), None, "two ways to go on");
        assert_eq!(complete_path("models/small.", &folder).as_deref(), Some("models/small.gguf"));
        assert_eq!(complete_path("models/.h", &folder).as_deref(), Some("models/.hidden"));
        assert_eq!(complete_path("nothing", &folder), None);
        // The home folder and the one above are a name of their own, and not
        // of anything that is in this one.
        assert_eq!(complete_path("~", &folder).as_deref(), Some("~/"));
        assert_eq!(complete_path("models/..", &folder).as_deref(), Some("models/../"));
        assert_eq!(complete_path("models/../mo", &folder).as_deref(), Some("models/../models/"));
        // A quote it starts with stays, and one that closes it is the end.
        assert_eq!(complete_path("\"mo", &folder).as_deref(), Some("\"models/"));
        assert_eq!(complete_path("'models/small.'", &folder), None);
        for odd in ["", " ", "\"", "''", "/", "~/", ".", "./", "models/.", "models//", "~nobody", "日本/語", "mo "] {
            complete_path(odd, &folder);
        }
        std::fs::remove_dir_all(&folder).unwrap();
    }

    fn picker(items: Vec<Item>) -> Picker {
        let mut app = App::new(crate::engine::Engine::none(), "/".into(), false);
        app.pick("T", items, |_, _| {});
        match app.overlay {
            Some(Overlay::Picker(m)) => m,
            _ => unreachable!(),
        }
    }

    #[test]
    fn a_list_is_narrowed_by_what_is_typed_and_never_lands_on_a_heading() {
        let mut m = picker(vec![Item::head("LOCAL"), Item::new("Qwen", "q").hint("4 GB"), Item::head("REMOTE"), Item::new("Claude", "c").on(true)]);
        assert_eq!(m.at, 3);
        m.step(-1);
        assert_eq!(m.at, 1);
        m.step(-8);
        assert_eq!(m.at, 1, "a page stops at the end");
        m.step(-1);
        assert_eq!(m.at, 3, "a step goes around it");
        m.step(1);
        assert_eq!(m.at, 1);
        m.typed("cl");
        assert_eq!((m.at, m.shown()), (3, vec![3]));
        m.filter = "4 gb".into();
        m.settle();
        assert_eq!(m.at, 1);
        m.typed("zz");
        assert!(m.landing().is_empty());
    }

    #[test]
    fn a_path_typed_into_a_list_of_files_is_gone_to() {
        let root = std::env::temp_dir().join(format!("crucible-browse-{}", std::process::id()));
        std::fs::create_dir_all(root.join("docs/tides")).unwrap();
        std::fs::write(root.join("docs/notes.txt"), "").unwrap();
        let mut app = App::new(crate::engine::Engine::none(), root.clone(), false);
        let answer = |_: &str, params: &serde_json::Value| {
            let here = PathBuf::from(s(params, "path"));
            let entries: Vec<String> = std::fs::read_dir(&here).map_err(|e| e.to_string())?.flatten().filter(|e| e.path().is_dir()).map(|e| e.file_name().to_string_lossy().to_string()).collect();
            Ok(json!({"path": here.to_string_lossy(), "parent": here.parent().map(|p| p.to_string_lossy().to_string()), "entries": entries, "files": []}))
        };
        let press = |app: &mut App, code: KeyCode| {
            key(app, KeyEvent::from(code));
            crate::pretend::settle_with(app, answer);
        };
        let list = |app: &App| match &app.overlay {
            Some(Overlay::Picker(m)) => (m.filter.clone(), m.there, m.landing().len()),
            _ => panic!("no list"),
        };
        let chosen = std::rc::Rc::new(std::cell::RefCell::new(String::new()));
        let keep = chosen.clone();
        app.browse("Work in", &root.to_string_lossy(), Wanted { folder: true, ..Default::default() }, move |_, path| *keep.borrow_mut() = path);
        crate::pretend::settle_with(&mut app, answer);
        for c in "docs/ti".chars() {
            press(&mut app, KeyCode::Char(c));
        }
        assert_eq!(list(&app), ("docs/ti".into(), false, 0));
        press(&mut app, KeyCode::Enter);
        assert_eq!(list(&app).0, "docs/ti", "what is not there is not gone to");
        press(&mut app, KeyCode::Tab);
        assert_eq!(list(&app), ("docs/tides/".into(), true, 0));
        press(&mut app, KeyCode::Enter);
        assert_eq!(list(&app), (String::new(), true, 2), "in it: this folder, and the one it is in");
        press(&mut app, KeyCode::Enter);
        assert!(app.overlay.is_none());
        assert_eq!(PathBuf::from(&*chosen.borrow()), root.join("docs/tides"));
        // A file is not a folder to work in.
        app.browse("Work in", &root.to_string_lossy(), Wanted { folder: true, ..Default::default() }, |_, _| {});
        crate::pretend::settle_with(&mut app, answer);
        for c in "docs/notes.txt".chars() {
            press(&mut app, KeyCode::Char(c));
        }
        assert!(!list(&app).1);
        std::fs::remove_dir_all(&root).unwrap();
    }
}
