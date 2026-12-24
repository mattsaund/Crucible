// SPDX-License-Identifier: MIT
//! The pieces every screen is made of, so that a heading, a chosen row, a
//! hint and an empty page look the same on all of them.
//!
//! One edge runs down every screen: text starts in the fourth column, and
//! what marks it (the row chosen, who is speaking, what was done) hangs in
//! the two before that.

use crate::text::{self, fit, fit_left, fit_spans, line_width, width};
use crate::theme::{self, p};
use ratatui::buffer::Buffer;
use ratatui::layout::Rect;
use ratatui::style::Style;
use ratatui::text::{Line, Span};
use ratatui::Frame;

/// Where text starts, from the left of whatever it is in.
pub const EDGE: usize = 3;

/// A key and what it does.
pub type Key<'a> = (&'a str, &'a str);

/// What was last said, whether it went wrong, and when.
pub type Note = Option<(String, bool, std::time::Instant)>;

/// The keys that do something here, along the foot. Those that do not fit are
/// left out from the end, but for the last, which is the way back.
pub fn hints(keys: &[Key<'_>], cols: usize) -> Line<'static> {
    let long = |k: &Key<'_>| width(k.0) + 1 + width(k.1);
    let mut kept = keys.to_vec();
    while kept.len() > 1 && 1 + kept.iter().map(long).sum::<usize>() + 3 * (kept.len() - 1) >= cols {
        kept.remove(kept.len() - 2);
    }
    let mut spans = vec![Span::raw(" ")];
    for (i, (key, what)) in kept.iter().enumerate() {
        if i > 0 {
            spans.push(Span::raw("   "));
        }
        spans.push(Span::styled((*key).to_string(), theme::dim()));
        spans.push(Span::styled(format!(" {what}"), theme::faint()));
    }
    Line::from(fit_spans(spans, cols))
}

/// What there is of a page: its name, which part of it is showing, what it is
/// about, the keys, and anything just said.
pub struct Page<'a> {
    pub title: &'a str,
    pub sub: &'a str,
    pub right: Vec<Span<'static>>,
    pub keys: &'a [Key<'a>],
    pub note: &'a Note,
}

/// What there is to say of the row chosen on a page, on the line that what
/// was just said takes when there is any.
pub fn hint(frame: &mut Frame, area: Rect, said: &str, note: &Note) {
    if note.is_some() || said.is_empty() || area.height < SHORT {
        return;
    }
    let room = (area.width as usize).saturating_sub(2);
    let y = area.bottom() - 2;
    frame.buffer_mut().set_string(area.x + 1, y, fit(&text::one_line(said), room), theme::dim());
}

/// A window with fewer rows than this has one line at the foot, not two.
const SHORT: u16 = 14;

/// Draw a page's frame, and return the room inside it.
///
/// What was said has a line of its own over the keys, so that neither moves
/// or hides the other. A window too short for that shows one or the other.
pub fn page(frame: &mut Frame, area: Rect, page: Page<'_>) -> Rect {
    let cols = area.width as usize;
    let buf = frame.buffer_mut();
    let mut head = vec![Span::raw(" "), Span::styled(page.title.to_string(), theme::bold(theme::flame()))];
    if !page.sub.is_empty() {
        let room = cols.saturating_sub(line_width(&head) + 3);
        head.push(Span::styled(format!("  {}", fit_left(page.sub, room)), theme::lit()));
    }
    // What is on the right gives way before the name does.
    let room = cols.saturating_sub(line_width(&head) + 3);
    let right = if line_width(&page.right) > room {
        match page.right.as_slice() {
            [one] => vec![Span::styled(fit_left(&one.content, room), one.style)],
            many => fit_spans(many.to_vec(), room),
        }
    } else {
        page.right
    };
    let free = cols.saturating_sub(line_width(&head) + line_width(&right) + 1);
    head.push(Span::raw(" ".repeat(free)));
    head.extend(right);
    buf.set_line(area.x, area.y, &Line::from(head), area.width);
    buf.set_string(area.x, area.y + 1, "─".repeat(cols), theme::fg(p().edge));

    let short = area.height < SHORT;
    let foot = area.bottom().saturating_sub(1);
    let said = page.note.as_ref().map(|(said, bad, _)| note_line(said, *bad, cols));
    if !short || said.is_none() {
        buf.set_line(area.x, foot, &hints(page.keys, cols), area.width);
    }
    if let Some(line) = said {
        buf.set_line(area.x, if short { foot } else { foot - 1 }, &line, area.width);
    }
    let taken = if short { 3 } else { 4 };
    Rect { x: area.x, y: area.y + 2, width: area.width, height: area.height.saturating_sub(taken) }
}

pub fn note_line(said: &str, bad: bool, cols: usize) -> Line<'static> {
    let style = if bad { theme::bad() } else { theme::lit() };
    Line::from(vec![Span::raw(" "), Span::styled(fit(&text::one_line(said), cols.saturating_sub(2)), style)])
}

/// The mark in front of a row: whether it is the one chosen.
pub fn mark(here: bool) -> Span<'static> {
    Span::styled(if here { " ❯ " } else { "   " }, theme::flame())
}

/// The words a row is known by.
pub fn name(here: bool) -> Style {
    if here { theme::bold(theme::text()) } else { theme::text() }
}

/// A row of a list, filled out in the color of the one chosen when it is.
pub fn row(spans: Vec<Span<'static>>, cols: usize, here: bool) -> Line<'static> {
    let spans = fit_spans(spans, cols);
    if here { text::band(spans, cols, p().hover) } else { Line::from(spans) }
}

/// What a list or a page says when there is nothing in it, or not yet, or
/// why it has not: that is read to its end, over as many rows as it takes.
pub fn empty(frame: &mut Frame, area: Rect, said: &str) {
    let margin = [Span::raw(" ".repeat(EDGE))];
    let cols = (area.width as usize).saturating_sub(1);
    let said = if area.height > 1 { text::one_line(said) } else { fit(said, cols.saturating_sub(EDGE)) };
    let rows = text::wrap(&[Span::styled(said, theme::dim())], cols, &margin, &margin);
    for (y, row) in (area.y..area.bottom()).zip(&rows) {
        frame.buffer_mut().set_line(area.x, y, row, area.width);
    }
}

pub fn heading(words: &str) -> Line<'static> {
    Line::from(vec![Span::raw(" ".repeat(EDGE)), Span::styled(words.to_string(), theme::bold(theme::flame()))])
}

/// The one shown lit, of a few to go between.
pub fn tabs(names: &[&str], at: usize) -> Vec<Span<'static>> {
    let mut out = Vec::new();
    for (i, one) in names.iter().enumerate() {
        out.push(if i == at {
            Span::styled(format!(" {one} "), Style::default().fg(p().ink).bg(p().flame))
        } else {
            Span::styled(format!(" {one} "), theme::dim())
        });
    }
    out
}

/// The tab that is at this place on a page `cols` wide: they are at the end
/// of its top row, where `page` puts them.
pub fn tab_hit(names: &[&str], cols: usize, x: u16, y: u16) -> Option<usize> {
    let mut end = cols.saturating_sub(1);
    for (i, one) in names.iter().enumerate().rev() {
        let start = end.saturating_sub(text::width(one) + 2);
        if y == 0 && (start..end).contains(&(x as usize)) {
            return Some(i);
        }
        end = start;
    }
    None
}

/// A bar `cells` wide, filled as far as `share` of one.
pub fn bar(share: f64, cells: usize) -> Vec<Span<'static>> {
    let filled = (share.clamp(0.0, 1.0) * cells as f64).round() as usize;
    vec![
        Span::styled("━".repeat(filled), theme::flame()),
        Span::styled("━".repeat(cells - filled), theme::fg(p().edge)),
    ]
}

/// A share as a percentage that takes four cells whatever it is, so that
/// what is after it stays where it is.
pub fn percent(share: f64) -> String {
    format!("{:<4}", format!("{:.0}%", share.clamp(0.0, 1.0) * 100.0))
}

/// How far down a long list or text is, at the right edge of it. Nothing for
/// one that is all on screen.
pub fn scrollbar(buf: &mut Buffer, area: Rect, top: usize, total: usize) {
    let height = area.height as usize;
    if total <= height || height < 3 || area.width < 4 {
        return;
    }
    let thumb = (height * height / total).max(1);
    let travel = height - thumb;
    let at = (top * travel).div_ceil((total - height).max(1)).min(travel);
    let x = area.right() - 1;
    for y in at..at + thumb {
        buf.set_string(x, area.y + y as u16, "▐", theme::fg(p().edge));
    }
}

/// The top of a list `height` rows tall, moved as little as keeps `at` in it.
pub fn keep_in_view(at: usize, top: &mut usize, height: usize) {
    if at < *top {
        *top = at;
    }
    if height > 0 && at >= *top + height {
        *top = at + 1 - height;
    }
}

/// The line between a list and what is beside it, lit when the keys are the
/// right side's.
pub fn rule(frame: &mut Frame, x: u16, area: Rect, lit: bool) {
    for y in area.y..area.bottom() {
        frame.buffer_mut().set_string(x, y, "│", theme::fg(if lit { p().flame } else { p().edge }));
    }
}

/// What a buffer shows, row by row, as somebody reads it: without the cell
/// that a wide character covers, the bar, or the blanks at the end.
#[cfg(test)]
pub fn shown(buf: &Buffer) -> Vec<String> {
    (buf.area.top()..buf.area.bottom())
        .map(|y| {
            let mut row = String::new();
            let mut x = buf.area.left();
            while x < buf.area.right() {
                let cell = buf[(x, y)].symbol();
                row.push_str(cell);
                x += width(cell).max(1) as u16;
            }
            row.trim_end_matches(['▐', ' ']).to_string()
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn said(line: &Line<'_>) -> String {
        line.spans.iter().map(|s| s.content.as_ref()).collect()
    }

    #[test]
    fn a_tab_is_where_the_page_drew_it() {
        let names = ["Results", "Yours"];
        let mut screen = ratatui::Terminal::new(ratatui::backend::TestBackend::new(40, 8)).unwrap();
        screen
            .draw(|frame| {
                let area = frame.area();
                page(frame, area, Page { title: "Bench", sub: "", right: tabs(&names, 0), keys: &[], note: &None });
            })
            .unwrap();
        let top: String = (0..40).map(|x| screen.backend().buffer()[(x, 0)].symbol().to_string()).collect();
        for (i, name) in names.iter().enumerate() {
            let at = top.find(name).unwrap() as u16;
            assert_eq!(tab_hit(&names, 40, at, 0), Some(i), "{top}");
            assert_eq!(tab_hit(&names, 40, at + name.len() as u16 - 1, 0), Some(i));
            assert_eq!(tab_hit(&names, 40, at, 1), None);
        }
        assert_eq!(tab_hit(&names, 40, 3, 0), None);
    }

    #[test]
    fn why_there_is_nothing_is_read_to_its_end() {
        let why = "Hugging Face could not be reached (curl: (6) Could not resolve host: huggingface.co)";
        let shown = |height: u16| {
            let mut screen = ratatui::Terminal::new(ratatui::backend::TestBackend::new(40, 6)).unwrap();
            screen.draw(|frame| empty(frame, Rect { x: 0, y: 1, width: 36, height }, why)).unwrap();
            let buf = screen.backend().buffer().clone();
            (0..6).map(|y| (0..40).map(|x| buf[(x, y)].symbol().to_string()).collect::<String>().trim_end().to_string()).collect::<Vec<_>>()
        };
        let rows = shown(5);
        assert_eq!(rows[1..5].iter().map(|r| r.trim()).collect::<Vec<_>>().join(" ").trim(), why);
        assert!(rows.iter().all(|r| r.is_empty() || r.starts_with("   ") && width(r) <= 35), "{rows:#?}");
        assert_eq!(shown(1)[1], "   Hugging Face could not be reach…");
        assert!(shown(1)[2].is_empty() && shown(0).iter().all(String::is_empty));
    }

    #[test]
    fn the_way_back_is_the_last_hint_to_go() {
        let keys = [("enter", "open"), ("d", "download"), ("s", "save as"), ("esc", "back")];
        assert_eq!(said(&hints(&keys, 80)), " enter open   d download   s save as   esc back");
        // A column stays free at the right, as it is at the left.
        assert_eq!(said(&hints(&keys, 36)), " enter open   d download   esc back");
        assert_eq!(said(&hints(&keys, 35)), " enter open   esc back");
        assert_eq!(said(&hints(&keys, 12)), " esc back");
        for cols in 1..60 {
            assert!(width(&said(&hints(&keys, cols))) <= cols.max(1), "{cols}");
        }
    }

    #[test]
    fn a_percentage_never_changes_width() {
        for share in [0.0, 0.07, 0.5, 1.0, 1.4, -1.0] {
            assert_eq!(width(&percent(share)), 4);
        }
    }

    #[test]
    fn the_scrollbar_ends_where_the_text_does() {
        let area = Rect::new(0, 0, 10, 10);
        for (top, total) in [(0, 40), (30, 40), (15, 40), (1, 11)] {
            let mut buf = Buffer::empty(area);
            scrollbar(&mut buf, area, top, total);
            let rows: Vec<u16> = (0..10).filter(|y| buf[(9, *y)].symbol() == "▐").collect();
            assert!(!rows.is_empty());
            assert_eq!(rows[0] == 0, top == 0, "{top} of {total}");
            assert_eq!(*rows.last().unwrap() == 9, top + 10 == total, "{top} of {total}");
        }
    }

    #[test]
    fn a_list_moves_as_little_as_it_has_to() {
        let mut top = 5;
        keep_in_view(7, &mut top, 5);
        assert_eq!(top, 5);
        keep_in_view(10, &mut top, 5);
        assert_eq!(top, 6);
        keep_in_view(2, &mut top, 5);
        assert_eq!(top, 2);
    }
}
