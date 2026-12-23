// SPDX-License-Identifier: MIT
//! Measuring, cutting and wrapping text for a grid of cells.
//!
//! Counted by what is drawn as one character rather than by code point: an
//! emoji joined from four of them takes two cells, not eight, and a column
//! beside one counted the other way does not line up.

use ratatui::style::{Color, Style};
use ratatui::text::{Line, Span};
use unicode_segmentation::UnicodeSegmentation;
use unicode_width::UnicodeWidthStr;

/// How many cells `text` takes.
pub fn width(text: &str) -> usize {
    if text.is_ascii() {
        return text.bytes().filter(|b| !b.is_ascii_control()).count();
    }
    pieces(text).map(|(_, w)| w).sum()
}

/// Each character of `text` as it is drawn, with the cells it takes. A
/// control character takes none, since none is ever sent to the terminal.
pub fn pieces(text: &str) -> impl Iterator<Item = (&str, usize)> {
    text.graphemes(true).map(|g| {
        let w = if g.len() == 1 {
            usize::from(!g.as_bytes()[0].is_ascii_control())
        } else if g.contains(char::is_control) {
            0
        } else {
            UnicodeWidthStr::width(g)
        };
        (g, w)
    })
}

pub fn line_width(spans: &[Span<'_>]) -> usize {
    spans.iter().map(|s| width(&s.content)).sum()
}

/// `text` in at most `max` cells, with an ellipsis if some was cut.
pub fn fit(text: &str, max: usize) -> String {
    if width(text) <= max {
        return text.to_string();
    }
    if max == 0 {
        return String::new();
    }
    let mut out = String::new();
    let mut used = 0;
    for (piece, w) in pieces(text) {
        if used + w + 1 > max {
            break;
        }
        used += w;
        out.push_str(piece);
    }
    out.push('…');
    out
}

/// The same, keeping the end: the part of a path that differs is the end.
pub fn fit_left(text: &str, max: usize) -> String {
    let whole = width(text);
    if whole <= max {
        return text.to_string();
    }
    if max == 0 {
        return String::new();
    }
    let mut left = whole;
    let mut from = 0;
    for (piece, w) in pieces(text) {
        if left < max {
            break;
        }
        left -= w;
        from += piece.len();
    }
    format!("…{}", &text[from..])
}

/// The same, keeping both ends: a command's program and what it was pointed
/// at say more than its middle.
pub fn fit_middle(text: &str, max: usize) -> String {
    if width(text) <= max || max < 5 {
        return fit(text, max);
    }
    let tail = (max - 1) / 2;
    let head = max - 1 - tail;
    let start = fit(text, head + 1);
    let end = fit_left(text, tail + 1);
    format!("{}…{}", start.trim_end_matches('…'), end.trim_start_matches('…'))
}

pub fn pad(text: &str, cells: usize) -> String {
    let cut = fit(text, cells);
    let used = width(&cut);
    cut + &" ".repeat(cells.saturating_sub(used))
}

/// Set against the right of its column, as a number is.
pub fn pad_left(text: &str, cells: usize) -> String {
    let cut = fit(text, cells);
    let used = width(&cut);
    " ".repeat(cells.saturating_sub(used)) + &cut
}

/// "1 file", "2 files".
pub fn count(n: usize, one: &str) -> String {
    if n == 1 {
        format!("1 {one}")
    } else {
        format!("{n} {one}s")
    }
}

pub fn bytes(n: f64) -> String {
    const UNITS: [&str; 5] = ["B", "KB", "MB", "GB", "TB"];
    let mut value = n.max(0.0);
    let mut unit = 0;
    while value >= 1024.0 && unit < UNITS.len() - 1 {
        value /= 1024.0;
        unit += 1;
    }
    if unit == 0 || value >= 100.0 {
        format!("{value:.0} {}", UNITS[unit])
    } else {
        format!("{value:.1} {}", UNITS[unit])
    }
}

pub fn compact(n: f64) -> String {
    if n >= 1e6 {
        format!("{:.1}M", n / 1e6)
    } else if n >= 1e4 {
        format!("{:.0}k", n / 1e3)
    } else if n >= 1e3 {
        format!("{:.1}k", n / 1e3)
    } else {
        format!("{n:.0}")
    }
}

pub fn clock(seconds: u64) -> String {
    if seconds < 60 {
        format!("{seconds}s")
    } else if seconds < 3600 {
        format!("{}m {:02}s", seconds / 60, seconds % 60)
    } else {
        format!("{}h {:02}m", seconds / 3600, seconds % 3600 / 60)
    }
}

pub fn now() -> f64 {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map_or(0.0, |d| d.as_secs_f64())
}

/// A unix time as how long ago it was, in the app's words.
pub fn ago(unix: f64) -> String {
    if unix <= 0.0 {
        return String::new();
    }
    let s = (now() - unix).max(0.0);
    let of = |n: f64, one: &str| format!("{} ago", count(n.round() as usize, one));
    if s < 90.0 {
        "just now".to_string()
    } else if s < 3600.0 {
        of(s / 60.0, "minute")
    } else if s < 86400.0 * 2.0 {
        of(s / 3600.0, "hour")
    } else {
        of(s / 86400.0, "day")
    }
}

/// The first letter as a capital, for a sentence the engine starts small.
pub fn capitalized(text: &str) -> String {
    // A file's name, an address or a version is as it is written.
    let first = text.split_whitespace().next().unwrap_or("").trim_end_matches([':', ',', '.']);
    if first.contains(['.', '/', '\\', '_', '=']) {
        return text.to_string();
    }
    let mut chars = text.chars();
    match chars.next() {
        Some(c) => c.to_uppercase().collect::<String>() + chars.as_str(),
        None => String::new(),
    }
}

/// Whether nothing in `text` needs cleaning: see `clean`.
pub fn is_plain(text: &str) -> bool {
    !text.bytes().any(|b| (b < 0x20 && b != b'\n') || b == 0x7f) && !text.contains('\u{9b}')
}

/// What came from a model or a command, safe to put in a terminal: escape
/// sequences out, tabs as spaces, and a carriage return overwriting its line
/// the way it would have.
pub fn clean(text: &str) -> String {
    if is_plain(text) {
        return text.to_string();
    }
    let mut out = String::with_capacity(text.len());
    let mut chars = text.chars().peekable();
    while let Some(c) = chars.next() {
        match c {
            '\x1b' | '\u{9b}' => {
                let kind = if c == '\u{9b}' { Some('[') } else { chars.next() };
                match kind {
                    Some('[') => {
                        for n in chars.by_ref() {
                            if ('@'..='~').contains(&n) {
                                break;
                            }
                        }
                    }
                    Some(']' | 'P' | 'X' | '^' | '_') => {
                        while let Some(n) = chars.next() {
                            if n == '\x07' {
                                break;
                            }
                            if n == '\x1b' {
                                chars.next();
                                break;
                            }
                        }
                    }
                    _ => {}
                }
            }
            '\t' => out.push_str("    "),
            '\r' => {
                if chars.peek() != Some(&'\n') {
                    let start = out.rfind('\n').map_or(0, |i| i + 1);
                    out.truncate(start);
                }
            }
            '\n' => out.push('\n'),
            c if c.is_control() => {}
            c => out.push(c),
        }
    }
    out
}

/// The same on one line, for a place that has only one.
pub fn one_line(text: &str) -> String {
    clean(text).split_whitespace().collect::<Vec<_>>().join(" ")
}

/// A logical line as rows of at most `cols` cells, broken at spaces where it
/// can be. `first` goes in front of the first row and `rest` the others.
pub fn wrap(spans: &[Span<'static>], cols: usize, first: &[Span<'static>], rest: &[Span<'static>]) -> Vec<Line<'static>> {
    struct Cell {
        at: usize,
        wide: u8,
        space: bool,
        look: u16,
    }
    let mut joined = String::with_capacity(spans.iter().map(|s| s.content.len()).sum());
    let mut looks: Vec<Style> = Vec::with_capacity(spans.len());
    let mut cells: Vec<Cell> = Vec::new();
    for span in spans {
        let look = looks.len().min(u16::MAX as usize) as u16;
        looks.push(span.style);
        let from = joined.len();
        joined.push_str(&span.content);
        if span.content.is_ascii() {
            for (i, b) in span.content.bytes().enumerate() {
                cells.push(Cell { at: from + i, wide: u8::from(!b.is_ascii_control()), space: b == b' ', look });
            }
        } else {
            let mut at = from;
            for (piece, w) in pieces(&span.content) {
                cells.push(Cell { at, wide: w as u8, space: piece == " ", look });
                at += piece.len();
            }
        }
    }
    let room = |prefix: &[Span<'static>]| cols.saturating_sub(line_width(prefix)).max(1);
    let build = |from: usize, to: usize, prefix: &[Span<'static>]| {
        let mut row: Vec<Span<'static>> = Vec::with_capacity(prefix.len() + 4);
        row.extend(prefix.iter().cloned());
        let mut i = from;
        while i < to {
            let mut end = i + 1;
            while end < to && looks[cells[end].look as usize] == looks[cells[i].look as usize] {
                end += 1;
            }
            let stop = cells.get(end).map_or(joined.len(), |c| c.at);
            row.push(Span::styled(joined[cells[i].at..stop].to_string(), looks[cells[i].look as usize]));
            i = end;
        }
        Line::from(row)
    };

    let mut out = Vec::new();
    let mut start = 0;
    let mut i = 0;
    let mut used = 0;
    let mut gap: Option<usize> = None;
    let mut avail = room(first);
    while i < cells.len() {
        let wide = cells[i].wide as usize;
        if cells[i].space {
            gap = Some(i);
        }
        if used + wide > avail && i > start {
            let end = match gap {
                Some(g) if g > start => g,
                // A path or an address longer than the row is broken after a
                // slash, where there is one near enough to its end.
                _ => (start + 1..=i).rev().take((i - start).div_ceil(2)).find(|j| matches!(joined.as_bytes()[cells[*j - 1].at], b'/' | b'\\')).unwrap_or(i),
            };
            out.push(build(start, end, if out.is_empty() { first } else { rest }));
            start = if cells[end].space { end + 1 } else { end };
            i = start;
            used = 0;
            gap = None;
            avail = room(rest);
            continue;
        }
        used += wide;
        i += 1;
    }
    out.push(build(start.min(cells.len()), cells.len(), if out.is_empty() { first } else { rest }));
    out
}

/// A row filled out to `cols` cells in one background.
pub fn band(mut spans: Vec<Span<'static>>, cols: usize, bg: Color) -> Line<'static> {
    let used = line_width(&spans);
    if used < cols {
        spans.push(Span::raw(" ".repeat(cols - used)));
    }
    for span in &mut spans {
        span.style = span.style.bg(bg);
    }
    Line::from(spans)
}

/// Spans in at most `max` cells, the last that fits cut with an ellipsis.
pub fn fit_spans(spans: Vec<Span<'static>>, max: usize) -> Vec<Span<'static>> {
    if line_width(&spans) <= max {
        return spans;
    }
    let mut out = Vec::with_capacity(spans.len());
    let mut left = max;
    for span in spans {
        let w = width(&span.content);
        if w < left {
            left -= w;
            out.push(span);
        } else {
            out.push(Span::styled(fit(&format!("{}…", span.content), left), span.style));
            break;
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn plain(line: &Line<'_>) -> String {
        line.spans.iter().map(|s| s.content.as_ref()).collect()
    }

    #[test]
    fn wraps_at_spaces_and_never_past_the_width() {
        let spans = [Span::raw("the quick brown fox jumps over the lazy dog")];
        let rows = wrap(&spans, 12, &[Span::raw("> ")], &[Span::raw("  ")]);
        assert!(rows.len() > 1);
        assert!(plain(&rows[0]).starts_with("> the"));
        for row in &rows {
            assert!(width(&plain(row)) <= 12, "{:?}", plain(row));
        }
        let back: Vec<String> = rows.iter().map(|r| plain(r)[2..].to_string()).collect();
        assert_eq!(back.join(" "), "the quick brown fox jumps over the lazy dog");
    }

    #[test]
    fn a_word_longer_than_the_line_is_cut() {
        let spans = [Span::raw("x".repeat(25))];
        let rows = wrap(&spans, 10, &[], &[]);
        assert_eq!(rows.len(), 3);
        assert!(rows.iter().all(|r| width(&plain(r)) <= 10));
    }

    #[test]
    fn wide_characters_count_as_two() {
        let spans = [Span::raw("日本語のテキストです")];
        for row in wrap(&spans, 7, &[], &[]) {
            assert!(width(&plain(&row)) <= 7);
        }
        assert_eq!(fit("日本語", 4), "日…");
        assert_eq!(fit_left("日本語", 4), "…語");
    }

    #[test]
    fn an_emoji_of_several_parts_is_one_character() {
        let coder = "👩\u{200d}💻";
        assert_eq!(width(coder), 2);
        assert_eq!(pieces(coder).count(), 1);
        assert_eq!(width("🇯🇵"), 2);
        // Never cut inside one, and what is beside it stays where it was.
        assert_eq!(fit(&format!("{coder}{coder}"), 3), format!("{coder}…"));
        assert_eq!(width(&pad(coder, 6)), 6);
        let rows = wrap(&[Span::raw(format!("a{coder}b{coder}c"))], 4, &[], &[]);
        assert_eq!(rows.iter().map(plain).collect::<String>(), format!("a{coder}b{coder}c"));
        assert!(rows.iter().all(|r| width(&plain(r)) <= 4));
    }

    #[test]
    fn a_long_path_is_broken_after_a_slash() {
        let of = |said: &str, cols: usize| -> Vec<String> { wrap(&[Span::raw(said.to_string())], cols, &[], &[]).iter().map(|l| l.spans.iter().map(|s| s.content.as_ref()).collect()).collect() };
        assert_eq!(of("/home/me/work/tides", 12), vec!["/home/me/", "work/tides"]);
        // None near enough to the end, or none at all: as much as there is room for.
        assert_eq!(of("/a/bcdefghijklmnop", 12), vec!["/a/bcdefghij", "klmnop"]);
        assert_eq!(of("abcdefghijkl", 5), vec!["abcde", "fghij", "kl"]);
        // A space is still the first choice.
        assert_eq!(of("see /home/me/work", 10), vec!["see", "/home/me/", "work"]);
    }

    #[test]
    fn styles_survive_a_wrap() {
        let red = Style::default().fg(Color::Red);
        let rows = wrap(&[Span::raw("one "), Span::styled("two three", red)], 8, &[], &[]);
        assert_eq!(rows.iter().map(plain).collect::<Vec<_>>(), vec!["one two", "three"]);
        assert_eq!(rows[1].spans[0].style, red);
        assert_eq!(rows[0].spans[1].style, red);
    }

    #[test]
    fn a_cut_in_the_middle_keeps_both_ends() {
        assert_eq!(fit_middle("abcdefghij", 7), "abc…hij");
        assert_eq!(fit_middle("abc", 7), "abc");
        assert!(width(&fit_middle(&"日本".repeat(9), 11)) <= 11);
    }

    #[test]
    fn spans_are_cut_where_they_run_out_of_room() {
        let cut = fit_spans(vec![Span::raw("abcd"), Span::raw("efgh")], 6);
        assert_eq!(cut.iter().map(|s| s.content.as_ref()).collect::<String>(), "abcde…");
        let whole = fit_spans(vec![Span::raw("abcd"), Span::raw("ef")], 6);
        assert_eq!(whole.iter().map(|s| s.content.as_ref()).collect::<String>(), "abcdef");
    }

    #[test]
    fn an_empty_line_is_one_row() {
        assert_eq!(wrap(&[], 10, &[], &[]).len(), 1);
    }

    #[test]
    fn escape_codes_never_reach_the_terminal() {
        assert_eq!(clean("\x1b[31mred\x1b[0m"), "red");
        assert_eq!(clean("a\x1b]0;a title\x07b"), "ab");
        assert_eq!(clean("a\x1b]52;c;ZXZpbA==\x1b\\b"), "ab");
        assert_eq!(clean("a\u{9b}2Jb"), "ab");
        assert_eq!(clean("bell\x07 and\x08 back"), "bell and back");
    }

    #[test]
    fn a_carriage_return_overwrites_its_line() {
        assert_eq!(clean("10%\r50%\r100%\ndone"), "100%\ndone");
        assert_eq!(clean("windows\r\nline"), "windows\nline");
        assert_eq!(clean("a\tb"), "a    b");
        assert_eq!(one_line("a\n  b\tc "), "a b c");
    }

    #[test]
    fn numbers_read_at_a_glance() {
        assert_eq!(compact(950.0), "950");
        assert_eq!(compact(8400.0), "8.4k");
        assert_eq!(compact(12000.0), "12k");
        assert_eq!(bytes(1536.0), "1.5 KB");
        assert_eq!(bytes(733_000_000.0), "699 MB");
        assert_eq!(clock(75), "1m 15s");
        assert_eq!(clock(61), "1m 01s");
        assert_eq!(count(1, "file"), "1 file");
        assert_eq!(count(3, "file"), "3 files");
        assert_eq!(ago(now() - 200.0), "3 minutes ago");
        assert_eq!(ago(now() - 5.0), "just now");
    }
}
