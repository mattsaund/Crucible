// SPDX-License-Identifier: MIT
//! A page of controls: rows with a label, a value and a way to change it,
//! and between them what there is to know. Settings is made of these, and so
//! is every other page that is filled in rather than read down.

use crate::chrome::{self, Key, EDGE};
use crate::text::{self, fit, fit_left, pad, wrap};
use crate::theme::{self, p};
use ratatui::buffer::Buffer;
use ratatui::crossterm::event::{KeyCode, KeyEvent, KeyModifiers};
use ratatui::layout::Rect;
use ratatui::style::Style;
use ratatui::text::{Line, Span};

/// How far the page moves when there is nothing nearer to go to.
const STEP: usize = 3;

#[derive(Clone)]
pub enum Kind {
    Head,
    Note,
    Bad,
    /// Something to know, beside what it is called.
    Fact(String, Style),
    /// How far along something is, and what goes after the bar.
    Bar(f64, String),
    /// Rows made elsewhere: a log, a curve.
    Lines(Vec<Line<'static>>),
    Toggle(bool),
    Num { value: f64, min: f64, max: f64, step: f64 },
    Text { value: String, secret: bool, multi: bool, placeholder: String },
    Choice { value: String, options: Vec<(String, String)> },
    /// Something to know that a key does something to.
    Item(String),
    /// One of several of a kind, by its name, with what is known of it.
    Thing(String),
    /// The same, set out by whoever made it.
    Line(Vec<Span<'static>>),
    Button,
}

#[derive(Clone)]
pub struct Row {
    pub id: String,
    pub label: String,
    /// Said of the row the keys are on, on the line over the hints.
    pub hint: String,
    pub kind: Kind,
    pub off: bool,
    /// What goes after the value, each in its own color.
    pub tags: Vec<Span<'static>>,
    /// What Enter does to it, where that is not to change it.
    pub enter: &'static str,
    /// The other keys it takes, what each does, and the name that goes by.
    pub more: Vec<(char, &'static str, String)>,
    /// What to show for a value that is not read as it is kept.
    pub said: String,
}

impl Row {
    fn make(id: &str, label: &str, hint: &str, kind: Kind) -> Row {
        let enter = match kind {
            Kind::Button => "select",
            _ => "change",
        };
        Row { id: id.into(), label: label.into(), hint: hint.into(), kind, off: false, tags: Vec::new(), enter, more: Vec::new(), said: String::new() }
    }
    pub fn head(label: &str) -> Row {
        Row::make("", label, "", Kind::Head)
    }
    pub fn note(text: &str) -> Row {
        Row::make("", text, "", Kind::Note)
    }
    pub fn bad(text: &str) -> Row {
        Row::make("", text, "", Kind::Bad)
    }
    pub fn fact(label: &str, value: &str) -> Row {
        Row::make("", label, "", Kind::Fact(value.into(), theme::text()))
    }
    /// The same, in a color that says how it is.
    pub fn told(label: &str, value: &str, style: Style) -> Row {
        Row::make("", label, "", Kind::Fact(value.into(), style))
    }
    pub fn bar(share: f64, said: &str) -> Row {
        Row::make("", "", "", Kind::Bar(share, said.into()))
    }
    /// Rows made elsewhere, for the room there is right of the edge.
    pub fn lines(lines: Vec<Line<'static>>) -> Row {
        Row::make("", "", "", Kind::Lines(lines))
    }
    pub fn toggle(id: &str, label: &str, value: bool, hint: &str) -> Row {
        Row::make(id, label, hint, Kind::Toggle(value))
    }
    /// A number between two ends, a step at a time, drawn as a slider. One
    /// with no last (an infinite end), or with too many steps to slide
    /// through, is written out instead.
    pub fn num(id: &str, label: &str, value: f64, range: (f64, f64, f64), hint: &str) -> Row {
        Row::make(id, label, hint, Kind::Num { value, min: range.0, max: range.1, step: range.2 })
    }
    pub fn text(id: &str, label: &str, value: &str, placeholder: &str, hint: &str) -> Row {
        Row::make(id, label, hint, Kind::Text { value: value.into(), secret: false, multi: false, placeholder: placeholder.into() })
    }
    pub fn secret(id: &str, label: &str, value: &str, placeholder: &str, hint: &str) -> Row {
        Row::make(id, label, hint, Kind::Text { value: value.into(), secret: true, multi: false, placeholder: placeholder.into() })
    }
    pub fn long(id: &str, label: &str, value: &str, hint: &str) -> Row {
        Row::make(id, label, hint, Kind::Text { value: value.into(), secret: false, multi: true, placeholder: String::new() })
    }
    pub fn choice(id: &str, label: &str, value: &str, options: &[(&str, &str)], hint: &str) -> Row {
        let options = options.iter().map(|(v, l)| ((*v).to_string(), (*l).to_string())).collect();
        Row::picks(id, label, value, options, hint)
    }
    pub fn picks(id: &str, label: &str, value: &str, options: Vec<(String, String)>, hint: &str) -> Row {
        Row::make(id, label, hint, Kind::Choice { value: value.into(), options })
    }
    /// Chosen from a list too long, or too much of a commitment, to be gone
    /// through with left and right.
    pub fn chosen(id: &str, label: &str, value: &str, hint: &str) -> Row {
        Row::picks(id, label, value, Vec::new(), hint).enter("choose")
    }
    pub fn item(id: &str, label: &str, value: &str, hint: &str) -> Row {
        Row::make(id, label, hint, Kind::Item(value.into()))
    }
    pub fn thing(id: &str, name: &str, known: &str, hint: &str) -> Row {
        Row::make(id, name, hint, Kind::Thing(known.into()))
    }
    pub fn line(id: &str, spans: Vec<Span<'static>>, hint: &str) -> Row {
        Row::make(id, "", hint, Kind::Line(spans))
    }
    /// One of a list to pick any number of, with what is known of it after.
    pub fn check(id: &str, label: &str, on: bool, known: &str) -> Row {
        let mark = Span::styled(if on { "■ " } else { "□ " }, if on { theme::flame() } else { theme::dim() });
        let name = Span::styled(label.to_string(), if on { theme::text() } else { theme::dim() });
        Row::line(id, vec![mark, name, Span::styled(format!("  {known}"), theme::faint())], "").enter(if on { "leave out" } else { "pick" })
    }
    pub fn button(id: &str, label: &str, hint: &str) -> Row {
        Row::make(id, label, hint, Kind::Button)
    }

    pub fn disabled(mut self, off: bool) -> Row {
        self.off = off;
        self
    }
    pub fn tag(mut self, said: &str, style: Style) -> Row {
        if !said.is_empty() {
            self.tags.push(Span::styled(said.to_string(), style));
        }
        self
    }
    /// What Enter does to it, in a word. Empty for one Enter does nothing to.
    pub fn enter(mut self, does: &'static str) -> Row {
        self.enter = does;
        self
    }
    pub fn said(mut self, shown: &str) -> Row {
        self.said = shown.to_string();
        self
    }
    /// Another key it takes.
    pub fn also(mut self, key: char, does: &'static str, id: &str) -> Row {
        self.more.push((key, does, id.to_string()));
        self
    }

    pub fn can_land(&self) -> bool {
        !matches!(self.kind, Kind::Head | Kind::Note | Kind::Bad | Kind::Fact(..) | Kind::Bar(..) | Kind::Lines(_))
    }
    /// Whether left and right change it.
    fn steps(&self) -> bool {
        !self.off
            && match &self.kind {
                Kind::Num { .. } | Kind::Toggle(_) => true,
                Kind::Choice { options, .. } => !options.is_empty(),
                _ => false,
            }
    }
}

#[derive(Default)]
pub struct Form {
    pub at: usize,
    /// Which row that is. The rows are made again for every frame, and one
    /// that appears above it must not leave the keys on another.
    id: String,
    top: usize,
    /// As it was last drawn: where, how tall it all is, and the rows of the
    /// screen each row took.
    area: Rect,
    total: usize,
    places: Vec<(usize, usize)>,
    /// To be brought into view when it is next drawn.
    follow: bool,
}

pub enum Did {
    /// Not one of its keys.
    Nothing,
    Moved,
    Act,
    Step(f64),
    Also(String),
}

impl Form {
    fn height(&self) -> usize {
        self.area.height as usize
    }

    fn next(rows: &[Row], from: usize, by: isize) -> Option<usize> {
        let mut i = from.checked_add_signed(by)?;
        loop {
            if rows.get(i)?.can_land() {
                return Some(i);
            }
            i = i.checked_add_signed(by)?;
        }
    }

    /// On the row it was on, wherever that is now, or the nearest there is.
    fn settle(&mut self, rows: &[Row]) {
        let here = |i: usize, id: &str| rows.get(i).is_some_and(|r| r.can_land() && r.id == id);
        if !self.id.is_empty() && !here(self.at, &self.id) {
            if let Some(i) = (0..rows.len()).find(|i| here(*i, &self.id)) {
                self.at = i;
            }
        }
        self.at = self.at.min(rows.len().saturating_sub(1));
        if rows.get(self.at).is_some_and(|r| !r.can_land()) {
            if let Some(i) = Form::next(rows, self.at, 1).or_else(|| Form::next(rows, self.at, -1)) {
                self.at = i;
            }
        }
        self.id = rows.get(self.at).map(|r| r.id.clone()).unwrap_or_default();
    }

    /// To the row with this name.
    pub fn land_on(&mut self, id: &str) {
        self.id = id.to_string();
        self.follow = true;
    }

    /// Whether a column of the screen is one of its own.
    pub fn is_over(&self, column: u16) -> bool {
        column >= self.area.x && column < self.area.right()
    }

    fn visible(&self, i: usize) -> bool {
        self.places.get(i).is_none_or(|(from, to)| *from >= self.top && *to <= self.top + self.height())
    }

    fn scroll(&mut self, by: isize) {
        self.top = self.top.saturating_add_signed(by).min(self.total.saturating_sub(self.height()));
    }

    fn take(&mut self, rows: &[Row], i: usize) {
        self.at = i;
        self.id = rows[i].id.clone();
        self.follow = true;
    }

    /// One row on. What there is only to read is not landed on, so a stretch
    /// of it is scrolled through on the way.
    fn go(&mut self, rows: &[Row], by: isize) {
        let next = Form::next(rows, self.at, by);
        if self.places.len() != rows.len() {
            if let Some(i) = next {
                self.take(rows, i);
            }
            return;
        }
        let far = by * STEP as isize;
        if !self.visible(self.at) {
            let shown = |i: &usize| rows[*i].can_land() && self.visible(*i);
            let found = if by > 0 { (0..rows.len()).find(shown) } else { (0..rows.len()).rev().find(shown) };
            return match found {
                Some(i) => self.take(rows, i),
                None => self.scroll(far),
            };
        }
        let near = next.filter(|i| {
            let (from, to) = self.places[*i];
            if by > 0 { to <= self.top + self.height() + STEP } else { from + STEP >= self.top }
        });
        match near {
            Some(i) => self.take(rows, i),
            None => self.scroll(far),
        }
    }

    fn page(&mut self, rows: &[Row], by: isize) {
        self.scroll(by * (self.height().saturating_sub(1).max(1)) as isize);
        let shown = |i: &usize| rows[*i].can_land() && self.visible(*i);
        let found = if by > 0 { (0..rows.len()).rev().find(shown) } else { (0..rows.len()).find(shown) };
        if let Some(i) = found {
            self.take(rows, i);
        }
    }

    pub fn wheel(&mut self, by: isize) {
        self.scroll(by);
        self.follow = false;
    }

    /// The row drawn at this place, with the keys put on it.
    pub fn click(&mut self, rows: &[Row], x: u16, y: u16) -> Did {
        let a = self.area;
        if x < a.x || x >= a.right() || y < a.y || y >= a.bottom() || self.places.len() != rows.len() {
            return Did::Nothing;
        }
        let line = self.top + (y - a.y) as usize;
        let Some(i) = self.places.iter().position(|(from, to)| line >= *from && line < *to) else { return Did::Nothing };
        if !rows[i].can_land() {
            return Did::Nothing;
        }
        self.take(rows, i);
        if rows[i].off || rows[i].enter.is_empty() { Did::Moved } else { Did::Act }
    }

    pub fn key(&mut self, rows: &[Row], key: KeyEvent) -> Did {
        self.settle(rows);
        let ctrl = key.modifiers.contains(KeyModifiers::CONTROL);
        match key.code {
            KeyCode::Up | KeyCode::Char('k') if !ctrl => self.go(rows, -1),
            KeyCode::Down | KeyCode::Char('j') if !ctrl => self.go(rows, 1),
            KeyCode::Char('p') if ctrl => self.go(rows, -1),
            KeyCode::Char('n') if ctrl => self.go(rows, 1),
            _ if ctrl => return Did::Nothing,
            // A row that can be moved is moved by the arrows with shift held.
            KeyCode::Up | KeyCode::Down if key.modifiers.contains(KeyModifiers::SHIFT) => {
                let way = if key.code == KeyCode::Up { 'K' } else { 'J' };
                return self.key(rows, KeyEvent::new(KeyCode::Char(way), KeyModifiers::NONE));
            }
            KeyCode::PageUp => self.page(rows, -1),
            KeyCode::PageDown => self.page(rows, 1),
            KeyCode::Home | KeyCode::Char('g') => {
                self.top = 0;
                if let Some(i) = (0..rows.len()).find(|i| rows[*i].can_land()) {
                    self.take(rows, i);
                    self.follow = false;
                }
            }
            KeyCode::End | KeyCode::Char('G') => {
                self.top = self.total.saturating_sub(self.height());
                if let Some(i) = (0..rows.len()).rev().find(|i| rows[*i].can_land()) {
                    self.take(rows, i);
                    self.follow = false;
                }
            }
            code => {
                let Some(row) = rows.get(self.at).filter(|r| r.can_land()) else { return Did::Nothing };
                let did = match code {
                    KeyCode::Enter | KeyCode::Char(' ') if !row.off && !row.enter.is_empty() => Did::Act,
                    KeyCode::Enter | KeyCode::Char(' ') => Did::Moved,
                    KeyCode::Left | KeyCode::Char('h') if row.steps() => Did::Step(-1.0),
                    KeyCode::Right | KeyCode::Char('l') if row.steps() => Did::Step(1.0),
                    KeyCode::Delete => row.more.iter().find(|(k, _, _)| *k == 'x').map_or(Did::Nothing, |(_, _, id)| Did::Also(id.clone())),
                    KeyCode::Char(c) => row.more.iter().find(|(k, _, _)| *k == c).map_or(Did::Nothing, |(_, _, id)| Did::Also(id.clone())),
                    _ => Did::Nothing,
                };
                // Nothing is done to a row that has been scrolled away from.
                if matches!(did, Did::Act | Did::Step(_) | Did::Also(_)) && !self.visible(self.at) {
                    self.follow = true;
                    return Did::Moved;
                }
                return did;
            }
        }
        Did::Moved
    }

    /// The keys the row under them takes, before `after`, which are the page's.
    pub fn keys<'a>(&mut self, rows: &'a [Row], after: &[Key<'a>]) -> Vec<Key<'a>> {
        // Which row that is can have changed with the rows, and on a page just
        // opened is not known yet.
        self.settle(rows);
        let mut keys: Vec<Key<'a>> = Vec::new();
        if let Some(row) = rows.get(self.at).filter(|r| r.can_land()) {
            if !row.off && !row.enter.is_empty() {
                keys.push(("enter", row.enter));
            }
            if row.steps() && matches!(row.kind, Kind::Num { .. }) {
                keys.push(("left, right", "adjust"));
            }
            for (key, does, _) in &row.more {
                keys.push((key_name(*key), does));
            }
        }
        keys.extend_from_slice(after);
        keys
    }

    /// What there is to say of the row the keys are on.
    pub fn hint<'a>(&self, rows: &'a [Row]) -> &'a str {
        rows.get(self.at).filter(|r| !matches!(r.kind, Kind::Button)).map_or("", |r| r.hint.as_str())
    }

    pub fn draw(&mut self, buf: &mut Buffer, area: Rect, rows: &[Row]) {
        let first = self.places.is_empty();
        let was_visible = self.visible(self.at);
        self.settle(rows);
        self.area = area;
        let cols = area.width as usize;
        let labels = (cols * 2 / 5).clamp(16, 32);
        let mut lines: Vec<Line<'static>> = Vec::new();
        self.places.clear();
        for (i, row) in rows.iter().enumerate() {
            let before = lines.len();
            // The room over a heading belongs to neither side of it.
            if matches!(row.kind, Kind::Head) && before > 0 {
                lines.push(Line::default());
            }
            let start = lines.len();
            row_lines(row, i == self.at && row.can_land(), cols, labels, &mut lines);
            self.places.push((start, lines.len()));
        }
        self.total = lines.len();
        let height = self.height();
        if self.follow || (!first && was_visible) {
            self.keep_in_view(rows);
        }
        self.follow = false;
        self.top = self.top.min(self.total.saturating_sub(height));
        for (y, line) in lines.iter().skip(self.top).take(height).enumerate() {
            buf.set_line(area.x, area.y + y as u16, line, area.width);
        }
        chrome::scrollbar(buf, area, self.top, self.total);
    }

    fn keep_in_view(&mut self, rows: &[Row]) {
        let Some(&(from, to)) = self.places.get(self.at) else { return };
        if from < self.top {
            // What it is under comes with it, as long as it all fits.
            let mut start = from;
            for i in (0..self.at).rev().take_while(|i| !rows[*i].can_land()) {
                if to - self.places[i].0 > self.height() {
                    break;
                }
                start = self.places[i].0;
            }
            self.top = start;
        } else if to > self.top + self.height() {
            self.top = to - self.height();
        }
    }
}

/// A key's name, as something that lasts longer than the row it is on.
fn key_name(key: char) -> &'static str {
    const ALL: &str = "abcdefghijklmnopqrstuvwxyzJK+-";
    ALL.find(key).map_or("?", |i| &ALL[i..=i])
}

/// As a decimal with as many places as it is stepped by.
fn number(value: f64, step: f64) -> String {
    if step.fract() == 0.0 { format!("{value:.0}") } else if step >= 0.1 { format!("{value:.1}") } else { format!("{value:.2}") }
}

fn slider(value: f64, min: f64, max: f64, said: &str) -> Vec<Span<'static>> {
    const CELLS: usize = 14;
    let share = if max > min { ((value - min) / (max - min)).clamp(0.0, 1.0) } else { 0.0 };
    let at = (share * (CELLS - 1) as f64).round() as usize;
    vec![
        Span::styled("━".repeat(at), theme::flame()),
        Span::styled("●", theme::lit()),
        Span::styled("━".repeat(CELLS - 1 - at), theme::fg(p().edge)),
        Span::styled(format!("  {said}"), theme::text()),
    ]
}

/// A path is known by its end and anything else by its start.
fn fit_value(value: &str, room: usize) -> String {
    let path = value.starts_with(['/', '~']) || value.get(1..3) == Some(":\\");
    if path { fit_left(value, room) } else { fit(value, room) }
}

fn row_lines(row: &Row, here: bool, cols: usize, labels: usize, out: &mut Vec<Line<'static>>) {
    // The last cell is the bar's that says how far down the page is.
    let room = cols.saturating_sub(1);
    let edge = [Span::raw(" ".repeat(EDGE))];
    let beside = [Span::raw(" ".repeat(EDGE + labels))];
    match &row.kind {
        // One with no words is only the room over it.
        Kind::Head => {
            if !row.label.is_empty() {
                out.push(chrome::heading(&row.label));
            }
            return;
        }
        Kind::Note | Kind::Bad => {
            let style = if matches!(row.kind, Kind::Bad) { theme::bad() } else { theme::dim() };
            for line in row.label.lines() {
                out.extend(wrap(&[Span::styled(text::clean(line), style)], room, &edge, &edge));
            }
            return;
        }
        Kind::Fact(value, style) => {
            let label = [Span::raw(" ".repeat(EDGE)), Span::styled(pad(&fit(&row.label, labels - 1), labels), theme::dim())];
            let last = value.lines().count().saturating_sub(1);
            // What is said of it in a word stays beside it, and the rest of it
            // gives way.
            let tags: usize = row.tags.iter().map(|t| 2 + text::width(&t.content)).sum();
            let free = if tags > 0 && last == 0 { room.saturating_sub(EDGE + labels + tags) } else { usize::MAX };
            for (i, line) in value.lines().enumerate() {
                let mut spans = vec![Span::styled(fit(&text::clean(line), free), *style)];
                if i == last {
                    spans.extend(row.tags.iter().flat_map(|t| [Span::raw("  "), t.clone()]));
                }
                out.extend(wrap(&spans, room, if i == 0 { &label } else { &beside }, &beside));
            }
            return;
        }
        Kind::Bar(share, said) => {
            let cells = (cols.saturating_sub(EDGE + 14)).clamp(8, 40);
            let mut spans = vec![Span::raw(" ".repeat(EDGE))];
            spans.extend(chrome::bar(*share, cells));
            spans.push(Span::styled(format!("  {said}"), theme::dim()));
            out.push(Line::from(text::fit_spans(spans, room)));
            return;
        }
        Kind::Lines(lines) => {
            for line in lines {
                let mut spans = vec![Span::raw(" ".repeat(EDGE))];
                spans.extend(line.spans.iter().cloned());
                out.push(Line::from(text::fit_spans(spans, room)));
            }
            return;
        }
        _ => {}
    }

    let mut spans = vec![chrome::mark(here)];
    if matches!(row.kind, Kind::Button) {
        // Its color runs a cell to each side of its words, which start where
        // all the others do.
        spans[0] = Span::styled(if here { " ❯" } else { "  " }, theme::flame());
        let style = match (row.off, here) {
            (true, _) => theme::faint(),
            (false, true) => Style::default().fg(p().ink).bg(p().flame),
            (false, false) => theme::lit(),
        };
        spans.push(Span::styled(format!(" {} ", row.label), style));
        if !row.hint.is_empty() {
            spans.push(Span::styled(format!(" {}", row.hint), theme::dim()));
        }
    } else if let Kind::Line(given) = &row.kind {
        spans.extend(given.iter().cloned());
    } else {
        let style = match row.kind {
            _ if row.off => theme::faint(),
            Kind::Thing(_) => chrome::name(here),
            _ if here => theme::text(),
            _ => theme::dim(),
        };
        spans.push(Span::styled(pad(&fit(&row.label, labels - 1), labels), style));
        let tags: usize = row.tags.iter().map(|t| text::width(&t.content) + 2).sum();
        spans.extend(value_spans(row, room.saturating_sub(EDGE + labels + tags)));
    }
    for tag in &row.tags {
        spans.push(Span::raw("  "));
        spans.push(tag.clone());
    }
    let spans = text::fit_spans(spans, room);
    if !here {
        out.push(Line::from(spans));
        return;
    }
    // A band under all of it but what has a color of its own already.
    let used = text::line_width(&spans);
    let mut line = Line::from(spans);
    line.spans.push(Span::raw(" ".repeat(cols.saturating_sub(used))));
    for span in &mut line.spans {
        if span.style.bg.is_none() {
            span.style = span.style.bg(p().hover);
        }
    }
    out.push(line);
}

fn value_spans(row: &Row, room: usize) -> Vec<Span<'static>> {
    let base = if row.off { theme::faint() } else { theme::text() };
    match &row.kind {
        Kind::Toggle(on) => vec![
            Span::styled(if *on { "■ " } else { "□ " }, if *on && !row.off { theme::flame() } else { theme::dim() }),
            Span::styled(if *on { "On" } else { "Off" }, if *on { base } else { theme::dim() }),
        ],
        Kind::Num { value, min, max, step } => {
            let ends = max.is_finite() && *max > *min && (max - min) / step <= 2000.0;
            let said = if !row.said.is_empty() { row.said.clone() } else if ends { number(*value, *step) } else if step.fract() == 0.0 { format!("{value:.0}") } else { value.to_string() };
            if ends { slider(*value, *min, *max, &said) } else { vec![Span::styled(said, base)] }
        }
        Kind::Text { value, placeholder, .. } if value.is_empty() => vec![Span::styled(fit(placeholder, room), theme::faint())],
        Kind::Text { value, secret: true, .. } => vec![Span::styled("•".repeat(value.chars().count().min(16)), base)],
        Kind::Text { value, multi: true, .. } => {
            let more = value.trim_end().lines().count();
            let tail = if more > 1 { format!("  and {}", text::count(more - 1, "more line")) } else { String::new() };
            let first = text::one_line(value.lines().next().unwrap_or(""));
            vec![Span::styled(fit(&first, room.saturating_sub(tail.len())), base), Span::styled(tail, theme::faint())]
        }
        Kind::Text { value, .. } => vec![Span::styled(fit_value(&text::one_line(if row.said.is_empty() { value } else { &row.said }), room), base)],
        Kind::Choice { value, options } => {
            let shown = options.iter().find(|(v, _)| v == value).map_or(value.as_str(), |(_, l)| l.as_str());
            let shown = if shown.is_empty() { "(none)" } else { shown };
            vec![Span::styled(fit_value(shown, room.saturating_sub(2)), base), Span::styled(" ▾", theme::faint())]
        }
        Kind::Item(value) => vec![Span::styled(fit_value(&text::one_line(value), room), base)],
        Kind::Thing(value) => vec![Span::styled(fit_value(&text::one_line(value), room), if row.off { base } else { theme::dim() })],
        _ => Vec::new(),
    }
}

/// What the row the keys are on becomes when it is stepped, for the kinds
/// that can be.
pub fn stepped(row: &Row, by: f64) -> Option<serde_json::Value> {
    use serde_json::json;
    match &row.kind {
        Kind::Toggle(on) => Some(json!(!on)),
        Kind::Num { value, min, max, step } => {
            // To the steps first and then the ends: the least of some is -1,
            // which is not one of their steps.
            let next = ((value + step * by) / step).round() * step;
            let next = if max > min { next.clamp(*min, *max) } else { next };
            Some(if step.fract() == 0.0 { json!(next as i64) } else { json!((next * 1000.0).round() / 1000.0) })
        }
        Kind::Choice { value, options } if !options.is_empty() => {
            let at = options.iter().position(|(v, _)| v == value).unwrap_or(0) as isize;
            let next = (at + by as isize).rem_euclid(options.len() as isize) as usize;
            Some(json!(options[next].0))
        }
        _ => None,
    }
}

/// What was typed for a number: between its ends, whole where its steps are,
/// and with a comma where one belongs, in 8,192 as in 0,7. Nothing for words.
pub fn typed(row: &Row, words: &str) -> Option<f64> {
    let Kind::Num { min, max, step, .. } = row.kind else { return None };
    let whole = step.fract() == 0.0;
    let value: f64 = words.trim().replace(',', if whole { "" } else { "." }).parse().ok()?;
    if !value.is_finite() {
        return None;
    }
    let value = if whole { value.round() } else { value };
    Some(if max > min { value.clamp(min, max) } else { value })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn press(form: &mut Form, rows: &[Row], code: KeyCode) -> Did {
        let did = form.key(rows, KeyEvent::new(code, KeyModifiers::NONE));
        draw(form, rows);
        did
    }

    fn draw(form: &mut Form, rows: &[Row]) -> Vec<String> {
        let area = Rect::new(0, 0, 60, 8);
        let mut buf = Buffer::empty(area);
        form.draw(&mut buf, area, rows);
        chrome::shown(&buf)
    }

    fn page() -> Vec<Row> {
        let mut rows = vec![Row::head("FIRST"), Row::toggle("a", "A", true, ""), Row::button("b", "B", "")];
        rows.extend((0..30).map(|i| Row::note(&format!("line {i}"))));
        rows.push(Row::button("c", "C", ""));
        rows.extend((0..12).map(|i| Row::note(&format!("after {i}"))));
        rows
    }

    #[test]
    fn everything_there_is_to_read_can_be_reached() {
        let rows = page();
        let mut form = Form::default();
        let mut seen = std::collections::HashSet::new();
        seen.extend(draw(&mut form, &rows));
        for _ in 0..60 {
            press(&mut form, &rows, KeyCode::Down);
            seen.extend(draw(&mut form, &rows));
        }
        for i in 0..30 {
            assert!(seen.contains(&format!("   line {i}")), "{i}");
        }
        assert!(seen.contains("   after 11"));
        // And all the way back, to the heading over the first of them.
        for _ in 0..60 {
            press(&mut form, &rows, KeyCode::Up);
        }
        assert_eq!(form.at, 1);
        assert_eq!(draw(&mut form, &rows)[0], "   FIRST");
    }

    #[test]
    fn nothing_is_done_to_a_row_that_is_out_of_sight() {
        let rows = page();
        let mut form = Form::default();
        draw(&mut form, &rows);
        assert!(matches!(press(&mut form, &rows, KeyCode::Enter), Did::Act));
        form.wheel(20);
        draw(&mut form, &rows);
        assert!(matches!(press(&mut form, &rows, KeyCode::Enter), Did::Moved));
        assert!(matches!(press(&mut form, &rows, KeyCode::Enter), Did::Act));
    }

    #[test]
    fn rows_that_appear_above_do_not_move_the_keys_to_another() {
        let mut rows = page();
        let mut form = Form::default();
        draw(&mut form, &rows);
        press(&mut form, &rows, KeyCode::Down);
        assert_eq!(rows[form.at].id, "b");
        rows.insert(0, Row::button("stop", "Stop", ""));
        rows.insert(0, Row::bar(0.5, "50%"));
        draw(&mut form, &rows);
        assert_eq!(rows[form.at].id, "b");
    }

    #[test]
    fn a_page_that_starts_with_facts_opens_on_them() {
        let mut rows: Vec<Row> = (0..20).map(|i| Row::fact(&format!("fact {i}"), "so")).collect();
        rows.push(Row::button("go", "Go", ""));
        let mut form = Form::default();
        assert!(draw(&mut form, &rows)[0].starts_with("   fact 0"));
        for _ in 0..10 {
            press(&mut form, &rows, KeyCode::Down);
        }
        let shown = draw(&mut form, &rows);
        assert!(shown.iter().any(|l| l.contains("❯ Go")), "{shown:?}");
    }

    #[test]
    fn values_line_up_and_none_is_wider_than_the_page() {
        let long = "word ".repeat(40);
        let rows = vec![
            Row::toggle("a", "On", true, ""),
            Row::num("b", "Number", 0.7, (0.0, 1.0, 0.01), ""),
            Row::text("c", "Path", &format!("/home/somebody/{}", "deep/".repeat(20)), "", ""),
            Row::long("d", "Long", &format!("{long}\nsecond"), ""),
            Row::picks("e", "日本語の名前がここにある", "x", vec![("x".into(), long.clone())], ""),
            Row::item("f", "Item", &long, "").tag("default", theme::good()),
            Row::fact("Kit", &long).tag("missing", theme::bad()),
            Row::fact("Fact", &long),
        ];
        let mut form = Form::default();
        let shown = draw(&mut form, &rows);
        let value_at = |line: &str, what: &str| line.find(what).map(|i| text::width(&line[..i]));
        for (line, what) in [(0, "■ On"), (1, "━"), (3, "word"), (4, "word"), (5, "word"), (6, "word"), (7, "word")] {
            assert_eq!(value_at(&shown[line], what), Some(27), "{shown:?}");
        }
        assert!(shown[2].contains("…"), "{shown:?}");
        assert!(shown[3].ends_with("and 1 more line"), "{shown:?}");
        assert!(shown[5].ends_with("default"), "{shown:?}");
        assert!(shown[6].ends_with("…  missing"), "{shown:?}");
        assert!(shown.iter().all(|l| text::width(l) <= 60));
    }

    #[test]
    fn a_number_typed_is_one_and_stays_in_range() {
        let whole = Row::num("a", "A", 512.0, (256.0, 4096.0, 128.0), "");
        assert_eq!(typed(&whole, " 1,024 "), Some(1024.0));
        assert_eq!(typed(&whole, "1000.4"), Some(1000.0));
        assert_eq!(typed(&whole, "0"), Some(256.0));
        assert_eq!(typed(&whole, "1e9"), Some(4096.0));
        let part = Row::num("a", "A", 0.7, (0.0, 2.0, 0.01), "");
        assert_eq!(typed(&part, "0,85"), Some(0.85));
        assert_eq!(typed(&part, "-3"), Some(0.0));
        let port = Row::num("a", "A", 8338.0, (1.0, 65535.0, 1.0), "");
        assert_eq!(typed(&port, "99999"), Some(65535.0));
        assert_eq!(value_spans(&port, 40).iter().map(|s| s.content.as_ref()).collect::<String>(), "8338");
        let endless = Row::num("a", "A", 0.0, (0.0, f64::INFINITY, 0.1), "");
        assert_eq!(typed(&endless, "120.5"), Some(120.5));
        for words in ["", "nan", "inf", "-inf", "1e999", "seven", "1.2.3"] {
            assert_eq!(typed(&endless, words), None, "{words}");
        }
        assert_eq!(typed(&Row::button("a", "A", ""), "1"), None);
    }

    #[test]
    fn stepping_stays_in_range() {
        let row = Row::num("a", "A", 0.99, (0.0, 1.0, 0.01), "");
        assert_eq!(stepped(&row, 1.0), Some(serde_json::json!(1.0)));
        assert_eq!(stepped(&row, 5.0), Some(serde_json::json!(1.0)));
        let row = Row::num("a", "A", 30.0, (10.0, 200.0, 10.0), "");
        assert_eq!(stepped(&row, -1.0), Some(serde_json::json!(20)));
        let row = Row::choice("a", "A", "z", &[("x", "X"), ("z", "Z")], "");
        assert_eq!(stepped(&row, 1.0), Some(serde_json::json!("x")));
        assert_eq!(stepped(&Row::button("a", "A", ""), 1.0), None);
    }
}
