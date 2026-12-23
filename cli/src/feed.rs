// SPDX-License-Identifier: MIT
//! The conversation on screen: which turns are drawn, where it is scrolled
//! to, and what a click on it opens.
//!
//! Only the newest turns are drawn at first, several screens of them, and the
//! ones before as somebody scrolls up to them. So opening a chat of three
//! hundred turns costs what is near its end, and so does every change of the
//! window's size, which draws each row again at its new width.

use crate::doing::Shown;
use crate::state::{Action, State, Turn};
use crate::text::{self, width};
use crate::theme::{self, p};
use crate::transcript::{self, Arriving, Live, Look, Rows};
use ratatui::buffer::Buffer;
use ratatui::layout::Rect;
use ratatui::style::Style;
use ratatui::text::Line;
use std::collections::HashSet;
use std::rc::Rc;
use std::time::Instant;

/// How much of a conversation is drawn at once: back until its turns hold
/// about this many characters, or there are this many of them.
const DRAWN_CHARS: usize = 40_000;
const DRAWN_TURNS: usize = 40;

/// A shell command typed with `!`, which is said among the turns and is not
/// one of them.
pub struct Local {
    /// How many turns it comes after.
    pub after: usize,
    pub command: String,
    pub began: Instant,
    pub done: Option<Action>,
}

/// What a click on a row does.
#[derive(Clone, Copy, Debug, PartialEq)]
enum Hot {
    /// Open or close the thinking of this turn.
    Thinking(usize),
    /// Open or fold its long output.
    Output(usize),
}

struct Cached {
    key: (u64, usize, usize, bool, bool),
    rows: Rows,
}

/// Some rows to draw, and whose they are.
struct Piece {
    rows: Rows,
    shift: u16,
    turn: usize,
}

/// What there is to draw.
pub struct What<'a> {
    pub state: &'a State,
    pub local: &'a [Local],
    pub shown: &'a Shown,
    pub open: bool,
    pub thinking: bool,
}

#[derive(Default)]
pub struct Feed {
    cached: Vec<Option<Cached>>,
    arriving: Arriving,
    /// The first turn drawn.
    from: Option<usize>,
    /// Rows from the end to the bottom of what is on screen.
    pub scroll: usize,
    pub total: usize,
    pub area: Rect,
    shape: (usize, bool, bool, bool),
    /// The row at the top of the screen, as the turn it is of and how far
    /// through that: what is kept in place when the rows are made again.
    anchor: Option<(usize, f64)>,
    thinking: HashSet<usize>,
    output: HashSet<usize>,
    hot: Vec<(u16, Hot)>,
}

/// Where a stretch of `turns` drawn at once starts, when it ends before `end`.
fn drawn_from(turns: &[Rc<Turn>], end: usize) -> usize {
    let last = end.min(turns.len());
    let mut from = last;
    let mut chars = 0;
    while from > 0 && last - from < DRAWN_TURNS && chars < DRAWN_CHARS {
        from -= 1;
        chars += turns[from].prompt.len() + turns[from].reply.len();
    }
    from
}

impl Feed {
    /// Every row made again: the colors changed, or a name did.
    pub fn clear(&mut self) {
        self.cached.clear();
        self.arriving = Arriving::default();
    }

    /// Another conversation.
    pub fn reset(&mut self) {
        *self = Feed { area: self.area, ..Default::default() };
    }

    pub fn scroll_by(&mut self, rows: isize) {
        self.scroll = self.scroll.saturating_add_signed(rows).min(self.total.saturating_sub(self.area.height as usize));
    }

    pub fn go_to_top(&mut self) {
        self.scroll = usize::MAX / 2;
    }

    fn turn_rows(&mut self, i: usize, turn: &Turn, what: &What<'_>, root: &str, cols: usize) -> Rows {
        let open = what.open != self.output.contains(&i);
        let thinking = what.thinking != self.thinking.contains(&i);
        // A revision names a turn word for word. One with none was made by
        // hand, and is told apart by what is in it.
        let key = (turn.rev, turn.reply.len(), turn.thought_len(), open, thinking);
        if let Some(Some(kept)) = self.cached.get(i) {
            if kept.key == key {
                return Rc::clone(&kept.rows);
            }
        }
        let rows = Rc::new(transcript::rows(turn, &Look { cols, open, thinking, root }, what.state));
        self.cached[i] = Some(Cached { key, rows: Rc::clone(&rows) });
        rows
    }

    fn gather(&mut self, from: usize, what: &What<'_>, live: &[(Rows, u16)], root: &str, cols: usize) -> Vec<Piece> {
        let mut out = Vec::new();
        let locals = |after: usize, out: &mut Vec<Piece>| {
            for one in what.local.iter().filter(|l| l.after == after) {
                let look = Look { cols, open: what.open, thinking: false, root };
                out.push(Piece { rows: Rc::new(transcript::local_rows(one, &look)), shift: 0, turn: after.saturating_sub(1) });
            }
        };
        if from == 0 {
            locals(0, &mut out);
        }
        let turns = &what.state.turns;
        for (i, turn) in turns.iter().enumerate().skip(from) {
            if turn.streaming && i + 1 == turns.len() {
                out.extend(live.iter().map(|(rows, shift)| Piece { rows: Rc::clone(rows), shift: *shift, turn: i }));
            } else {
                out.push(Piece { rows: self.turn_rows(i, turn, what, root, cols), shift: 0, turn: i });
            }
            locals(i + 1, &mut out);
        }
        out
    }

    /// Draw it in `area`, over `welcome` when nothing has been said yet.
    pub fn draw(&mut self, buf: &mut Buffer, area: Rect, what: &What<'_>, welcome: Vec<Line<'static>>) {
        self.area = area;
        self.hot.clear();
        let cols = (area.width as usize).saturating_sub(2).max(10);
        let height = area.height as usize;
        let turns = &what.state.turns;
        let shape = (cols, what.open, what.thinking, theme::is_light());
        let reshaped = shape != self.shape;
        if reshaped {
            self.shape = shape;
            self.clear();
        }
        self.cached.resize_with(turns.len(), || None);
        let mut from = match self.from {
            Some(from) if from <= turns.len() && !reshaped => from,
            // All of what was drawn is to be drawn again. From near what is
            // being read, then, and not from as far up as was ever scrolled.
            Some(_) if self.scroll > 0 => drawn_from(turns, self.anchor.map_or(turns.len(), |(turn, _)| turn + 1)),
            _ => drawn_from(turns, turns.len()),
        };
        let same_start = self.from == Some(from) && !reshaped;
        let root = what.state.root();

        let mut live = Vec::new();
        if let Some(turn) = turns.last().filter(|t| t.streaming) {
            let index = turns.len() - 1;
            let look = Look { cols, open: what.open != self.output.contains(&index), thinking: what.thinking != self.thinking.contains(&index), root: &root };
            let going = Live { kept: &mut self.arriving, shown: what.shown, index, tail: (height / 3).clamp(3, 14) };
            live = transcript::blocks(turn, &look, what.state, Some(going)).into_iter().map(|b| (b.rows, b.shift)).collect();
        }

        let sum = |pieces: &[Piece]| pieces.iter().map(|x| x.rows.len()).sum::<usize>();
        let mut pieces = self.gather(from, what, &live, &root, cols);
        if turns.is_empty() {
            pieces.insert(0, Piece { rows: Rc::new(welcome), shift: 0, turn: 0 });
        }
        let mut total = sum(&pieces);
        // Scrolled up, what is being read stays where it is while the turn
        // under it grows, or its tail goes; and when the rows were made again
        // at another width, whatever was at the top is put back there.
        if self.scroll > 0 {
            if same_start {
                self.scroll = self.scroll.saturating_add_signed(total as isize - self.total as isize);
            } else if let (true, Some((turn, through))) = (reshaped, self.anchor) {
                let before: usize = pieces.iter().take_while(|x| x.turn < turn).map(|x| x.rows.len()).sum();
                let of: usize = pieces.iter().filter(|x| x.turn == turn).map(|x| x.rows.len()).sum();
                let top = before + (through * of as f64).round() as usize;
                self.scroll = total.saturating_sub(top + height).max(1);
            }
        }
        while from > 0 && self.scroll + 2 * height > total {
            from = drawn_from(turns, from);
            pieces = self.gather(from, what, &live, &root, cols);
            total = sum(&pieces);
        }
        self.from = Some(from);
        self.total = total;
        self.scroll = self.scroll.min(total.saturating_sub(height));

        let last = total - self.scroll;
        let first = last.saturating_sub(height);
        self.anchor = None;
        let mut y = area.y;
        let mut seen = 0;
        let mut turn_at = (usize::MAX, 0);
        for piece in &pieces {
            let (start, end) = (seen, seen + piece.rows.len());
            seen = end;
            if piece.turn != turn_at.0 {
                turn_at = (piece.turn, start);
            }
            if end <= first || start >= last {
                continue;
            }
            if self.anchor.is_none() {
                let of: usize = pieces.iter().filter(|x| x.turn == piece.turn).map(|x| x.rows.len()).sum();
                self.anchor = Some((piece.turn, (first.max(start) - turn_at.1) as f64 / of.max(1) as f64));
            }
            for line in &piece.rows[first.max(start) - start..last.min(end) - start] {
                buf.set_line(area.x + 1 + piece.shift, y, line, area.width.saturating_sub(1 + piece.shift));
                self.hot.extend(hot(line, piece.turn, self.output.contains(&piece.turn)).map(|h| (y, h)));
                y += 1;
            }
        }
        if self.scroll > 0 {
            let label = format!(" {} below, esc ", text::count(self.scroll, "row"));
            let x = area.right().saturating_sub(width(&label) as u16 + 1).max(area.x);
            // Over a row that is there already, whose bold would show in it.
            buf.set_string(x, area.bottom().saturating_sub(1), label, Style::reset().fg(p().ink).bg(p().lit));
        }
    }

    /// A click at `y`. True when there was something there to open.
    pub fn click(&mut self, y: u16) -> bool {
        let Some((_, hot)) = self.hot.iter().find(|(at, _)| *at == y) else { return false };
        let (set, turn) = match hot {
            Hot::Thinking(turn) => (&mut self.thinking, *turn),
            Hot::Output(turn) => (&mut self.output, *turn),
        };
        if !set.remove(&turn) {
            set.insert(turn);
        }
        true
    }

    /// Open or close the thinking of one turn.
    pub fn toggle_thinking(&mut self, turn: usize) {
        if !self.thinking.remove(&turn) {
            self.thinking.insert(turn);
        }
    }
}

/// What a click on `line` would open, if anything: the thinking, by its mark,
/// and output that is folded, or that was opened this way and can be again.
fn hot(line: &Line<'_>, turn: usize, opened: bool) -> Option<Hot> {
    let first = line.spans.first()?.content.as_ref();
    let last = line.spans.last()?.content.as_ref();
    if first == "✻ " {
        Some(Hot::Thinking(turn))
    } else if last == "  ctrl+o" || (opened && first == "●") {
        Some(Hot::Output(turn))
    } else {
        None
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::{json, Value};

    fn long(turns: usize, lines: usize) -> State {
        let mut state = State::default();
        let list: Vec<Value> = (0..turns)
            .map(|i| {
                let reply: String = (0..lines).map(|l| format!("turn {i} line {l}, with some words after it to wrap\n\n")).collect();
                json!({"rev": i + 1, "prompt": format!("prompt {i}"), "reply": reply})
            })
            .collect();
        state.apply(json!({"turns": list}));
        state
    }

    struct Rig {
        feed: Feed,
        shown: Shown,
        area: Rect,
    }

    impl Rig {
        fn new(cols: u16, rows: u16) -> Rig {
            Rig { feed: Feed::default(), shown: Shown::default(), area: Rect::new(0, 0, cols, rows) }
        }
        fn draw(&mut self, state: &State) -> Vec<String> {
            let mut buf = Buffer::empty(self.area);
            let what = What { state, local: &[], shown: &self.shown, open: false, thinking: false };
            self.feed.draw(&mut buf, self.area, &what, vec![Line::from("welcome")]);
            (0..self.area.height).map(|y| (0..self.area.width).map(|x| buf[(x, y)].symbol()).collect::<String>().trim_end().to_string()).collect()
        }
    }

    #[test]
    fn a_long_chat_is_drawn_from_near_its_end_and_back_as_it_is_read() {
        let state = long(300, 20);
        let mut rig = Rig::new(80, 20);
        rig.draw(&state);
        let made = rig.feed.cached.iter().filter(|c| c.is_some()).count();
        assert!(made <= DRAWN_TURNS, "{made} turns made");
        let near = rig.feed.total;
        rig.feed.scroll_by((near - 30) as isize);
        rig.draw(&state);
        assert!(rig.feed.total > near, "the ones before it as it is scrolled to");
        rig.feed.go_to_top();
        let out = rig.draw(&state);
        assert!(out[0].contains("prompt 0"), "{out:?}");
        // Back at the end, another width is only the end of it made again.
        rig.feed.scroll = 0;
        rig.area = Rect::new(0, 0, 70, 20);
        rig.draw(&state);
        assert!(rig.feed.cached.iter().filter(|c| c.is_some()).count() <= DRAWN_TURNS);
    }

    #[test]
    fn what_is_being_read_stays_put_while_more_arrives() {
        let mut state = long(3, 10);
        let mut rig = Rig::new(60, 12);
        rig.draw(&state);
        rig.feed.scroll_by(15);
        let before = rig.draw(&state);
        let mut turns: Vec<Value> = (1..=3).map(|rev| json!({"rev": rev, "stub": true})).collect();
        turns.push(json!({"rev": 9, "prompt": "another", "reply": "a\n\nb\n\nc"}));
        state.apply(json!({"turns": turns}));
        let after = rig.draw(&state);
        assert_eq!(before[..10], after[..10]);
    }

    #[test]
    fn how_far_it_is_scrolled_is_said_in_one_style() {
        let mut state = State::default();
        state.apply(json!({"turns": [{"rev": 1, "prompt": "a", "reply": "**bold words over the whole of a row**\n\n".repeat(30)}]}));
        let mut rig = Rig::new(40, 10);
        rig.draw(&state);
        for up in 1..3 {
            rig.feed.scroll = up;
            let mut buf = Buffer::empty(rig.area);
            rig.feed.draw(&mut buf, rig.area, &What { state: &state, local: &[], shown: &rig.shown, open: false, thinking: false }, Vec::new());
            let label: Vec<_> = (0..40).map(|x| &buf[(x, 9)]).filter(|cell| cell.bg == p().lit).map(|cell| cell.style()).collect();
            assert!(label.len() > 10 && label.iter().all(|style| *style == label[0]), "{label:?}");
        }
    }

    #[test]
    fn a_new_width_keeps_the_same_words_at_the_top() {
        let state = long(12, 12);
        let mut rig = Rig::new(100, 14);
        rig.draw(&state);
        rig.feed.scroll_by(120);
        let word = |out: &[String]| out.iter().find(|l| l.contains("turn")).unwrap().trim().split(" line").next().unwrap().to_string();
        let was = word(&rig.draw(&state));
        rig.area = Rect::new(0, 0, 34, 14);
        let now = word(&rig.draw(&state));
        assert_eq!(was, now);
        rig.area = Rect::new(0, 0, 100, 14);
        assert_eq!(word(&rig.draw(&state)), was);
    }

    #[test]
    fn a_click_opens_one_turns_thinking_and_another_closes_it() {
        let mut state = State::default();
        state.apply(json!({"turns": [{"rev": 1, "prompt": "a", "reply": "one", "reasoning": "secret one"}, {"rev": 2, "prompt": "b", "reply": "two", "reasoning": "secret two"}]}));
        let mut rig = Rig::new(60, 24);
        let out = rig.draw(&state);
        assert!(!out.iter().any(|l| l.contains("secret")));
        let y = out.iter().position(|l| l.contains("Thought")).unwrap() as u16;
        assert!(rig.feed.click(y));
        assert!(!rig.feed.click(0));
        let out = rig.draw(&state);
        assert!(out.iter().any(|l| l.contains("secret one")) && !out.iter().any(|l| l.contains("secret two")));
        let y = out.iter().position(|l| l.contains("Thought")).unwrap() as u16;
        rig.feed.click(y);
        assert!(!rig.draw(&state).iter().any(|l| l.contains("secret")));
    }

    #[test]
    fn nothing_said_yet_is_the_welcome() {
        let mut rig = Rig::new(40, 10);
        assert_eq!(rig.draw(&State::default())[0].trim(), "welcome");
    }
}
