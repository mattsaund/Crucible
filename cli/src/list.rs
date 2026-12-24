// SPDX-License-Identifier: MIT
//! A list to go up and down in, and what is beside it. Every screen that has
//! one moves in it by the same keys, draws the chosen row the same way, and
//! takes the same click.

use crate::chrome;
use crate::text;
use crate::theme::p;
use ratatui::buffer::Buffer;
use ratatui::crossterm::event::{KeyCode, KeyEvent, KeyModifiers};
use ratatui::layout::Rect;
use ratatui::text::{Line, Span};
use ratatui::Frame;

#[derive(Default)]
pub struct List {
    pub at: usize,
    top: usize,
    /// How it was last drawn: where, how many, and how many rows each takes.
    area: Rect,
    total: usize,
    tall: usize,
}

impl List {
    pub fn step(&mut self, by: isize, total: usize) {
        self.at = self.at.saturating_add_signed(by).min(total.saturating_sub(1));
    }

    /// A key that moves in it. False for any other, which is the screen's.
    pub fn key(&mut self, key: KeyEvent, total: usize) -> bool {
        if key.modifiers.intersects(KeyModifiers::CONTROL | KeyModifiers::ALT) {
            let by = match key.code {
                KeyCode::Char('p') => -1,
                KeyCode::Char('n') => 1,
                _ => return false,
            };
            self.step(by, total);
            return true;
        }
        let page = (self.area.height as usize / self.tall.max(1)).saturating_sub(1).max(1) as isize;
        match key.code {
            KeyCode::Up | KeyCode::Char('k') => self.step(-1, total),
            KeyCode::Down | KeyCode::Char('j') => self.step(1, total),
            KeyCode::PageUp => self.step(-page, total),
            KeyCode::PageDown => self.step(page, total),
            KeyCode::Home | KeyCode::Char('g') => self.at = 0,
            KeyCode::End | KeyCode::Char('G') => self.at = total.saturating_sub(1),
            _ => return false,
        }
        true
    }

    pub fn wheel(&mut self, by: isize) {
        self.step(by.signum(), self.total);
    }

    /// The one drawn at this place on the screen.
    pub fn hit(&self, x: u16, y: u16) -> Option<usize> {
        let a = self.area;
        if x < a.x || x >= a.right() || y < a.y || y >= a.bottom() {
            return None;
        }
        let i = self.top + (y - a.y) as usize / self.tall.max(1);
        (i < self.total).then_some(i)
    }

    /// Draw it, each of `total` made by `row` in `tall` rows. The words of a
    /// row start after its mark. `lit` says whether the keys are its own: the
    /// chosen one stays marked while they are the other side's, and is no
    /// longer in a band of color.
    pub fn draw(&mut self, buf: &mut Buffer, area: Rect, total: usize, tall: usize, lit: bool, mut row: impl FnMut(usize, bool) -> Vec<Vec<Span<'static>>>) {
        self.area = area;
        self.total = total;
        self.tall = tall.max(1);
        self.at = self.at.min(total.saturating_sub(1));
        let fits = (area.height as usize / self.tall).max(1);
        chrome::keep_in_view(self.at, &mut self.top, fits);
        self.top = self.top.min(total.saturating_sub(fits));
        let cols = area.width as usize;
        for (place, i) in (self.top..total).take(fits).enumerate() {
            let here = i == self.at;
            for (n, spans) in row(i, here && lit).into_iter().take(self.tall).enumerate() {
                let y = area.y + (place * self.tall + n) as u16;
                if y >= area.bottom() {
                    break;
                }
                let mut all = vec![chrome::mark(here && n == 0)];
                all.extend(spans);
                // A cell is left at the end for the bar that says how far
                // down it is.
                let room = cols.saturating_sub(usize::from(total > fits));
                let spans = text::fit_spans(all, room);
                let line = if here && lit { text::band(spans, cols, p().hover) } else { Line::from(spans) };
                buf.set_line(area.x, y, &line, area.width);
            }
        }
        chrome::scrollbar(buf, area, self.top * self.tall, total * self.tall);
    }
}

/// How wide a window has to be to hold a list and what is beside it.
const BOTH: u16 = 84;

/// Whether there is room for a list and what is beside it at once.
pub fn has_both(area: Rect) -> bool {
    area.width >= BOTH
}

fn list_cols(body: Rect, wanted: u16) -> u16 {
    wanted.clamp(24, body.width * 2 / 5)
}

/// How wide what is beside a list will be, for laying it out ahead of time.
pub fn beside(body: Rect, wanted: u16) -> u16 {
    body.width.saturating_sub(if has_both(body) { list_cols(body, wanted) + 2 } else { 1 })
}

/// The room for a list and for what is beside it. In a window too narrow for
/// both, all of it is for whichever has the keys.
pub fn split(frame: &mut Frame, body: Rect, wanted: u16, in_view: bool) -> (Option<Rect>, Option<Rect>) {
    let width = beside(body, wanted);
    let view = Rect { x: body.right() - width, width, ..body };
    if !has_both(body) {
        return if in_view { (None, Some(view)) } else { (Some(body), None) };
    }
    let list = list_cols(body, wanted);
    chrome::rule(frame, body.x + list, body, in_view);
    (Some(Rect { width: list, ..body }), Some(view))
}

#[cfg(test)]
mod tests {
    use super::*;

    fn press(list: &mut List, code: KeyCode, total: usize) -> bool {
        list.key(KeyEvent::new(code, KeyModifiers::NONE), total)
    }

    #[test]
    fn a_list_never_leaves_its_ends() {
        let mut list = List::default();
        assert!(press(&mut list, KeyCode::Up, 3));
        assert_eq!(list.at, 0);
        press(&mut list, KeyCode::End, 3);
        press(&mut list, KeyCode::Down, 3);
        assert_eq!(list.at, 2);
        press(&mut list, KeyCode::Down, 0);
        assert_eq!(list.at, 0);
        assert!(!press(&mut list, KeyCode::Char('x'), 3));
    }

    #[test]
    fn a_click_is_on_the_row_that_was_drawn_there() {
        let mut list = List { at: 9, ..Default::default() };
        let area = Rect::new(0, 2, 20, 6);
        let mut buf = Buffer::empty(Rect::new(0, 0, 20, 10));
        list.draw(&mut buf, area, 10, 2, true, |i, _| vec![vec![Span::raw(format!("row {i}"))], vec![Span::raw("under it")]]);
        // Three of two rows each fit, and the last is chosen.
        assert_eq!(list.hit(3, 2), Some(7));
        assert_eq!(list.hit(3, 5), Some(8));
        assert_eq!(list.hit(3, 7), Some(9));
        assert_eq!(list.hit(3, 8), None);
        assert_eq!(list.hit(30, 3), None);
        assert_eq!(buf[(1, 6)].symbol(), "❯");
        assert_eq!(buf[(1, 6)].bg, p().hover);
        assert_eq!(buf[(1, 7)].symbol(), " ");
    }
}
