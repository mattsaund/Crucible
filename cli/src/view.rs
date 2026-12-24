// SPDX-License-Identifier: MIT
//! Something to read: rows that scroll, with a find in them. A file, a diff, a
//! document on the shelf and a page of help all move by the same keys.

use crate::chrome;
use crate::highlight;
use crate::markdown;
use crate::text::{self, pieces};
use crate::theme::{self, p};
use ratatui::buffer::Buffer;
use ratatui::crossterm::event::{KeyCode, KeyEvent, KeyModifiers};
use ratatui::layout::Rect;
use ratatui::style::Style;
use ratatui::text::{Line, Span};

#[derive(Default)]
pub struct View {
    pub rows: Vec<Line<'static>>,
    pub top: usize,
    pub height: usize,
    find: String,
    /// The rows with what is looked for in them, and which of those it is on.
    hits: Vec<usize>,
    hit: usize,
    /// What is being typed to look for, while it is.
    typing: Option<String>,
}

fn words_of(line: &Line<'_>) -> String {
    line.spans.iter().map(|s| s.content.as_ref()).collect()
}

/// Where `wanted` (in small letters already) is in `line`: how many cells in,
/// and how many it takes. By whole characters, whose small letters can be
/// more bytes than they are.
fn found_in(line: &str, wanted: &str) -> Vec<(usize, usize)> {
    let mut out = Vec::new();
    let cells: Vec<(String, usize)> = pieces(line).map(|(g, w)| (g.to_lowercase(), w)).collect();
    let mut i = 0;
    let mut x = 0;
    while i < cells.len() {
        let mut left = wanted;
        let mut j = i;
        while !left.is_empty() && j < cells.len() {
            match left.strip_prefix(cells[j].0.as_str()) {
                Some(rest) => left = rest,
                None => break,
            }
            j += 1;
        }
        if left.is_empty() && j > i {
            let wide = cells[i..j].iter().map(|c| c.1).sum();
            out.push((x, wide));
            x += wide;
            i = j;
        } else {
            x += cells[i].1;
            i += 1;
        }
    }
    out
}

impl View {
    /// The same place in new rows: the text was wrapped to another width, or
    /// read again.
    pub fn set(&mut self, rows: Vec<Line<'static>>) {
        let through = if self.rows.is_empty() { 0.0 } else { self.top as f64 / self.rows.len() as f64 };
        self.top = (through * rows.len() as f64).round() as usize;
        self.rows = rows;
        self.look();
    }

    fn look(&mut self) {
        let wanted = self.find.to_lowercase();
        self.hits = if wanted.is_empty() {
            Vec::new()
        } else {
            self.rows.iter().enumerate().filter(|(_, l)| !found_in(&words_of(l), &wanted).is_empty()).map(|(i, _)| i).collect()
        };
        self.hit = 0;
    }

    /// To the next row that has it, or the one before, round at the ends.
    fn step(&mut self, by: isize) {
        if self.hits.is_empty() {
            return;
        }
        self.hit = (self.hit as isize + by).rem_euclid(self.hits.len() as isize) as usize;
        self.top = self.hits[self.hit].saturating_sub(self.height / 3);
    }

    pub fn wheel(&mut self, by: isize) {
        self.top = self.top.saturating_add_signed(by);
    }

    /// A key that moves in it or looks for something. False for any other,
    /// which is the screen's.
    pub fn key(&mut self, key: KeyEvent) -> bool {
        let ctrl = key.modifiers.contains(KeyModifiers::CONTROL);
        if let Some(typed) = &mut self.typing {
            match key.code {
                KeyCode::Esc => self.typing = None,
                KeyCode::Char('c') if ctrl => self.typing = None,
                KeyCode::Enter => {
                    self.find = self.typing.take().unwrap_or_default();
                    self.look();
                    // From where it is being read, not from the start.
                    self.hit = self.hits.iter().position(|i| *i >= self.top).unwrap_or(0);
                    self.step(0);
                }
                KeyCode::Backspace => {
                    typed.pop();
                }
                KeyCode::Char(c) if !ctrl => typed.push(c),
                _ => {}
            }
            return true;
        }
        let page = self.height.saturating_sub(1).max(1);
        match key.code {
            KeyCode::Esc if !self.find.is_empty() => {
                self.find.clear();
                self.hits.clear();
            }
            KeyCode::Up | KeyCode::Char('k') => self.top = self.top.saturating_sub(1),
            KeyCode::Down | KeyCode::Char('j') => self.top += 1,
            KeyCode::PageUp => self.top = self.top.saturating_sub(page),
            KeyCode::PageDown | KeyCode::Char(' ') => self.top += page,
            KeyCode::Home | KeyCode::Char('g') => self.top = 0,
            KeyCode::End | KeyCode::Char('G') => self.top = usize::MAX / 2,
            KeyCode::Char('/') => self.typing = Some(String::new()),
            KeyCode::Char('f') if ctrl => self.typing = Some(String::new()),
            KeyCode::Char('n') if !self.find.is_empty() => self.step(1),
            KeyCode::Char('N') if !self.find.is_empty() => self.step(-1),
            _ => return false,
        }
        true
    }

    /// Pasted into what is being looked for, while something is.
    pub fn paste(&mut self, words: &str) {
        if let Some(typed) = &mut self.typing {
            typed.push_str(&text::one_line(words));
        }
    }

    /// The find, as it is typed and once it has been, for the line that says
    /// things. None when nothing is being looked for.
    pub fn finding(&self, cols: usize) -> Option<Line<'static>> {
        let said = match &self.typing {
            Some(typed) => format!("/{typed}▏"),
            None if self.find.is_empty() => return None,
            None if self.hits.is_empty() => format!("/{}   none", self.find),
            None => format!("/{}   {} of {}   n next", self.find, self.hit + 1, self.hits.len()),
        };
        Some(Line::from(vec![Span::raw(" "), Span::styled(text::fit(&said, cols.saturating_sub(2)), theme::lit())]))
    }

    pub fn draw(&mut self, buf: &mut Buffer, area: Rect) {
        self.height = area.height as usize;
        self.top = self.top.min(self.rows.len().saturating_sub(self.height));
        let wanted = self.find.to_lowercase();
        for (y, line) in self.rows.iter().skip(self.top).take(self.height).enumerate() {
            let y = area.y + y as u16;
            buf.set_line(area.x, y, line, area.width);
            if wanted.is_empty() {
                continue;
            }
            for (x, wide) in found_in(&words_of(line), &wanted) {
                for x in x..(x + wide).min(area.width as usize) {
                    buf[(area.x + x as u16, y)].set_style(Style::default().fg(p().ink).bg(p().lit));
                }
            }
        }
        chrome::scrollbar(buf, area, self.top, self.rows.len());
    }
}

/// Plain words as rows to read.
pub fn words(said: &str, cols: usize) -> Vec<Line<'static>> {
    let lead = [Span::raw(" ".repeat(chrome::EDGE))];
    let mut out = Vec::new();
    for line in text::clean(said).lines() {
        out.extend(text::wrap(&[Span::styled(line.to_string(), theme::text())], cols.saturating_sub(1), &lead, &lead));
    }
    if out.is_empty() {
        out.push(Line::from(Span::styled(format!("{}Nothing", " ".repeat(chrome::EDGE)), theme::faint())));
    }
    out
}

/// The engine's log: warnings and errors stand out of what it says on every
/// load, and a long line goes on under its own words.
pub fn log(said: &str, cols: usize) -> Vec<Line<'static>> {
    let lead = " ".repeat(chrome::EDGE);
    let mut out = Vec::new();
    for line in text::clean(said).lines() {
        let (level, rest) = line.split_once('|').map(|(a, b)| (a.trim(), b)).unwrap_or(("", line));
        let (known, style) = match level {
            "error" => (true, theme::bad()),
            "warn" => (true, theme::lit()),
            "info" | "debug" => (true, theme::dim()),
            _ => (false, theme::text()),
        };
        let (mark, rest) = if known { (format!("{level:<7}"), rest.trim()) } else { (String::new(), line) };
        let under = [Span::raw(format!("{lead}{}", " ".repeat(mark.len())))];
        let first = [Span::styled(format!("{lead}{mark}"), theme::faint())];
        out.extend(text::wrap(&[Span::styled(rest.to_string(), style)], cols.saturating_sub(1), &first, &under));
    }
    if out.is_empty() {
        out.push(Line::from(Span::styled(format!("{lead}Nothing"), theme::faint())));
    }
    out
}

/// The most of a file that is colored, or set as Markdown. Past it, it is
/// shown plain: coloring a few megabytes holds the screen.
const COLORED: usize = 200_000;

/// A file's own text: Markdown set, and code colored, with its line numbers.
pub fn file(content: &str, language: &str, set: bool, cols: usize) -> Vec<Line<'static>> {
    let cols = cols.saturating_sub(1).max(12);
    if set && ["md", "markdown"].contains(&language) && content.len() <= COLORED {
        let mut rows = markdown::render(content, cols.saturating_sub(chrome::EDGE).max(8));
        for row in &mut rows {
            row.spans.insert(0, Span::raw(" ".repeat(chrome::EDGE)));
        }
        return rows;
    }
    let lines = if content.len() > COLORED {
        content.split('\n').map(|l| vec![Span::styled(l.to_string(), theme::text())]).collect()
    } else {
        highlight::code(content, language)
    };
    let digits = lines.len().to_string().len();
    let mut out = Vec::with_capacity(lines.len());
    for (i, row) in lines.iter().enumerate() {
        // The end of the last line is not another line.
        if i + 1 == lines.len() && row.iter().all(|s| s.content.is_empty()) {
            break;
        }
        let first = [Span::styled(format!(" {:>digits$}  ", i + 1), theme::faint())];
        let rest = [Span::raw(" ".repeat(digits + 3))];
        out.extend(text::wrap(row, cols.max(digits + 9), &first, &rest));
    }
    out
}

/// What git says changed, in its colors.
pub fn diff(said: &str, cols: usize) -> Vec<Line<'static>> {
    let cols = cols.saturating_sub(1).max(8);
    let mut out = Vec::new();
    for line in text::clean(said).lines() {
        let (style, bg) = if ["+++", "---", "diff ", "index ", "new file", "deleted file", "similarity", "rename "].iter().any(|x| line.starts_with(x)) {
            (theme::dim(), None)
        } else if line.starts_with("@@") {
            (theme::lit(), None)
        } else if line.starts_with('+') {
            (theme::fg(p().add), Some(p().add_bg))
        } else if line.starts_with('-') {
            (theme::fg(p().del), Some(p().del_bg))
        } else {
            (theme::text(), None)
        };
        for row in text::wrap(&[Span::styled(line.to_string(), style)], cols, &[], &[]) {
            out.push(match bg {
                Some(color) => text::band(row.spans, cols, color),
                None => row,
            });
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn press(view: &mut View, code: KeyCode) -> bool {
        view.key(KeyEvent::new(code, KeyModifiers::NONE))
    }

    fn look_for(view: &mut View, what: &str) {
        press(view, KeyCode::Char('/'));
        for c in what.chars() {
            press(view, KeyCode::Char(c));
        }
        press(view, KeyCode::Enter);
    }

    #[test]
    fn a_log_says_its_levels_once_and_keeps_to_its_column() {
        let rows = log("info  | llama_context: n_ctx = 4096\nwarn  | a warning that is long enough to go on over the end of its row\nnot of the log\n", 40);
        let said: Vec<String> = rows.iter().map(|l| l.spans.iter().map(|s| s.content.as_ref()).collect()).collect();
        assert_eq!(said[0], "   info   llama_context: n_ctx = 4096");
        assert!(said[1].starts_with("   warn   a warning") && said[2].starts_with("          "), "{said:?}");
        assert_eq!(said.last().unwrap(), "   not of the log");
        assert_eq!(log("", 40).len(), 1);
    }

    #[test]
    fn a_find_goes_from_one_to_the_next_and_round() {
        let mut view = View::default();
        view.set((0..100).map(|i| Line::from(format!("row {i} {}", if i % 30 == 7 { "Needle" } else { "" }))).collect());
        let area = Rect::new(0, 0, 30, 10);
        let mut buf = Buffer::empty(area);
        view.draw(&mut buf, area);
        look_for(&mut view, "needle");
        view.draw(&mut buf, area);
        assert!(view.top <= 7 && view.top + 10 > 7);
        assert_eq!(buf[(6, 7 - view.top as u16)].bg, p().lit);
        press(&mut view, KeyCode::Char('n'));
        view.draw(&mut buf, area);
        assert!(view.top <= 37 && view.top + 10 > 37);
        press(&mut view, KeyCode::Char('N'));
        press(&mut view, KeyCode::Char('N'));
        assert_eq!(view.hits[view.hit], 97);
        let said: String = view.finding(40).unwrap().spans.iter().map(|s| s.content.to_string()).collect();
        assert_eq!(said, " /needle   4 of 4   n next");
        // Esc puts the find away before it leaves the page.
        assert!(press(&mut view, KeyCode::Esc));
        assert!(!press(&mut view, KeyCode::Esc));
    }

    #[test]
    fn what_is_found_is_measured_in_cells() {
        assert_eq!(found_in("日本 Straße straße", "straße"), vec![(5, 6), (12, 6)]);
        assert_eq!(found_in("aaa", "aa"), vec![(0, 2)]);
        assert_eq!(found_in("abc", ""), vec![]);
    }

    #[test]
    fn a_file_is_numbered_by_its_own_lines() {
        let said = |l: &Line<'_>| l.spans.iter().map(|s| s.content.to_string()).collect::<String>();
        let rows = file("one\ntwo is a good deal longer than the room there is\n", "txt", false, 24);
        assert!(said(&rows[0]).starts_with(" 1  one"));
        assert!(said(&rows[1]).starts_with(" 2  two"));
        assert!(said(&rows[2]).starts_with("   "), "what a line was wrapped to has no number");
        assert!(rows.iter().all(|r| text::width(&said(r)) <= 23));
        assert_eq!(rows.iter().filter(|r| said(r).starts_with(" 3")).count(), 0);
        // Markdown is set on the edge everything else is on.
        assert_eq!(said(&file("# One\n", "md", true, 24)[0]), "   One");
    }

    #[test]
    fn new_rows_are_opened_at_the_same_place() {
        let mut view = View::default();
        view.set(vec![Line::default(); 100]);
        view.top = 50;
        view.set(vec![Line::default(); 200]);
        assert_eq!(view.top, 100);
    }
}
