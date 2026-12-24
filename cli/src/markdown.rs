// SPDX-License-Identifier: MIT
//! A reply, as rows of styled text.

use crate::highlight;
use crate::text::{self, band, line_width, wrap};
use crate::theme::{self, p};
use pulldown_cmark::{Alignment, CodeBlockKind, Event, HeadingLevel, Options, Parser, Tag, TagEnd};
use ratatui::style::{Modifier, Style};
use ratatui::text::{Line, Span};
use std::rc::Rc;

/// The band of color that a block of code is on, `room` wide.
struct Band<'a> {
    room: usize,
    indent: &'a [Span<'static>],
}

impl Band<'_> {
    fn row(&self, spans: Vec<Span<'static>>) -> Line<'static> {
        let mut all = self.indent.to_vec();
        all.extend(band(spans, self.room, p().code_bg).spans);
        Line::from(all)
    }

    /// Over the code, with its language in the corner.
    fn head(&self, lang: &str) -> Line<'static> {
        let label = lang.trim().split([' ', ',', '{']).next().unwrap_or("");
        if label.is_empty() {
            return self.row(Vec::new());
        }
        let shift = self.room.saturating_sub(text::width(label) + 1);
        self.row(vec![Span::raw(" ".repeat(shift)), Span::styled(label.to_string(), theme::faint())])
    }

    fn line(&self, colored: &[Span<'static>], out: &mut Vec<Line<'static>>) {
        let lead = [Span::raw(" ")];
        out.extend(wrap(colored, self.room.saturating_sub(1).max(1), &lead, &lead).into_iter().map(|piece| self.row(piece.spans)));
    }
}

/// A block of code on its own band of color, its language in the corner.
pub fn code_block(code: &str, lang: &str, cols: usize, indent: &[Span<'static>]) -> Vec<Line<'static>> {
    let on = Band { room: cols.saturating_sub(line_width(indent)).max(4), indent };
    let mut out = vec![on.head(lang)];
    for row in highlight::code(code.strip_suffix('\n').unwrap_or(code), lang) {
        on.line(&row, &mut out);
    }
    out.push(on.row(Vec::new()));
    out
}

#[derive(Default)]
struct Table {
    aligns: Vec<Alignment>,
    rows: Vec<Vec<Vec<Span<'static>>>>,
    row: Vec<Vec<Span<'static>>>,
    head: bool,
}

struct Writer {
    out: Vec<Line<'static>>,
    cols: usize,
    spans: Vec<Span<'static>>,
    styles: Vec<Style>,
    lists: Vec<Option<u64>>,
    indents: Vec<usize>,
    bullet: Option<String>,
    quote: usize,
    code: Option<(String, String)>,
    table: Option<Table>,
    links: Vec<String>,
    gap: bool,
    /// Whether there is something above this already, drawn before it.
    under: bool,
}

impl Writer {
    fn new(cols: usize, gap: bool, under: bool) -> Writer {
        Writer {
            out: Vec::new(),
            cols: cols.max(8),
            spans: Vec::new(),
            styles: vec![theme::text()],
            lists: Vec::new(),
            indents: Vec::new(),
            bullet: None,
            quote: 0,
            code: None,
            table: None,
            links: Vec::new(),
            gap,
            under,
        }
    }

    fn style(&self) -> Style {
        *self.styles.last().unwrap_or(&theme::text())
    }

    fn push(&mut self, change: impl Fn(Style) -> Style) {
        self.styles.push(change(self.style()));
    }

    fn margin(&self) -> Vec<Span<'static>> {
        let mut m = Vec::new();
        if self.quote > 0 {
            m.push(Span::styled("▎ ".repeat(self.quote), theme::flame()));
        }
        let lead: usize = self.indents.iter().sum();
        if lead > 0 {
            m.push(Span::raw(" ".repeat(lead)));
        }
        m
    }

    fn before_block(&mut self) {
        if self.gap && (self.under || !self.out.is_empty()) {
            let margin = if self.quote > 0 {
                vec![Span::styled("▎ ".repeat(self.quote), theme::flame())]
            } else {
                Vec::new()
            };
            self.out.push(Line::from(margin));
        }
        self.gap = false;
    }

    fn flush(&mut self) {
        if self.spans.is_empty() && self.bullet.is_none() {
            return;
        }
        let spans = std::mem::take(&mut self.spans);
        let rest = self.margin();
        let mut first = rest.clone();
        if let Some(bullet) = self.bullet.take() {
            let w = text::width(&bullet);
            if let Some(last) = first.last_mut() {
                if last.style == Style::default() {
                    let keep = text::width(&last.content).saturating_sub(w);
                    *last = Span::raw(" ".repeat(keep));
                }
            }
            first.push(Span::styled(bullet, theme::flame()));
        }
        let mut lines: Vec<Vec<Span<'static>>> = vec![Vec::new()];
        for span in spans {
            let mut parts = span.content.split('\n');
            if let Some(head) = parts.next() {
                if !head.is_empty() {
                    lines.last_mut().unwrap().push(Span::styled(head.to_string(), span.style));
                }
            }
            for part in parts {
                lines.push(if part.is_empty() { Vec::new() } else { vec![Span::styled(part.to_string(), span.style)] });
            }
        }
        for (n, line) in lines.iter().enumerate() {
            let wrapped = wrap(line, self.cols, if n == 0 { &first } else { &rest }, &rest);
            self.out.extend(wrapped);
        }
    }

    fn cell_text(&mut self, content: String, style: Style) {
        self.spans.push(Span::styled(content, style));
    }

    fn table(&mut self, t: Table) {
        if t.rows.is_empty() {
            return;
        }
        let margin = self.margin();
        let room = self.cols.saturating_sub(line_width(&margin));
        let columns = t.rows.iter().map(Vec::len).max().unwrap_or(0);
        if columns == 0 {
            return;
        }
        let mut widths = vec![1usize; columns];
        for row in &t.rows {
            for (i, cell) in row.iter().enumerate() {
                widths[i] = widths[i].max(line_width(cell));
            }
        }
        let frame = 3 * columns + 1;
        let usable = room.saturating_sub(frame).max(columns);
        while widths.iter().sum::<usize>() > usable {
            let big = widths.iter().enumerate().max_by_key(|(_, w)| **w).map(|(i, _)| i).unwrap_or(0);
            if widths[big] <= 3 {
                break;
            }
            widths[big] -= 1;
        }
        let edge = theme::faint();
        let rule = |l: &str, m: &str, r: &str| {
            let mid: Vec<String> = widths.iter().map(|w| "─".repeat(w + 2)).collect();
            format!("{l}{}{r}", mid.join(m))
        };
        // Columns past what the narrowest of each leaves room for are cut at
        // the edge, where the ellipsis says so.
        let with_margin = |spans: Vec<Span<'static>>| {
            let mut all = margin.clone();
            all.extend(spans);
            Line::from(text::fit_spans(all, self.cols))
        };
        self.out.push(with_margin(vec![Span::styled(rule("┌", "┬", "┐"), edge)]));
        for (n, row) in t.rows.iter().enumerate() {
            let cells: Vec<Vec<Line<'static>>> = (0..columns)
                .map(|i| {
                    let empty = Vec::new();
                    wrap(row.get(i).unwrap_or(&empty), widths[i], &[], &[])
                })
                .collect();
            let height = cells.iter().map(Vec::len).max().unwrap_or(1);
            for y in 0..height {
                let mut spans = vec![Span::styled("│", edge)];
                for (i, cell) in cells.iter().enumerate() {
                    let piece = cell.get(y).map(|l| l.spans.clone()).unwrap_or_default();
                    let free = widths[i].saturating_sub(line_width(&piece));
                    let (left, right) = match t.aligns.get(i) {
                        Some(Alignment::Right) => (free, 0),
                        Some(Alignment::Center) => (free / 2, free - free / 2),
                        _ => (0, free),
                    };
                    spans.push(Span::raw(" ".repeat(left + 1)));
                    for s in piece {
                        let style = if n == 0 { s.style.add_modifier(Modifier::BOLD) } else { s.style };
                        spans.push(Span::styled(s.content, style));
                    }
                    spans.push(Span::raw(" ".repeat(right + 1)));
                    spans.push(Span::styled("│", edge));
                }
                self.out.push(with_margin(spans));
            }
            if n == 0 && t.rows.len() > 1 {
                self.out.push(with_margin(vec![Span::styled(rule("├", "┼", "┤"), edge)]));
            }
        }
        self.out.push(with_margin(vec![Span::styled(rule("└", "┴", "┘"), edge)]));
    }

    fn event(&mut self, event: Event<'_>) {
        match event {
            Event::Start(tag) => self.open(tag),
            Event::End(tag) => self.close(tag),
            Event::Text(content) => {
                if let Some((_, buffer)) = &mut self.code {
                    buffer.push_str(&content);
                } else {
                    let style = self.style();
                    self.cell_text(text::clean(&content), style);
                }
            }
            Event::Code(content) => {
                let style = theme::lit().bg(p().raised);
                self.cell_text(text::clean(&content), style);
            }
            Event::InlineMath(content) | Event::DisplayMath(content) => {
                let style = theme::lit();
                self.cell_text(text::clean(&content), style);
            }
            Event::Html(content) | Event::InlineHtml(content) => {
                self.cell_text(text::clean(&content), theme::dim());
            }
            Event::SoftBreak => {
                let style = self.style();
                self.cell_text(" ".into(), style);
            }
            Event::HardBreak => {
                let style = self.style();
                self.cell_text("\n".into(), style);
            }
            Event::Rule => {
                self.flush();
                self.before_block();
                let margin = self.margin();
                let room = self.cols.saturating_sub(line_width(&margin));
                let mut spans = margin;
                spans.push(Span::styled("─".repeat(room), theme::faint()));
                self.out.push(Line::from(spans));
                self.gap = true;
            }
            Event::TaskListMarker(done) => {
                let style = if done { theme::good() } else { theme::dim() };
                self.cell_text(if done { "☑ ".into() } else { "☐ ".into() }, style);
            }
            Event::FootnoteReference(name) => {
                self.cell_text(format!("[{name}]"), theme::dim());
            }
        }
    }

    fn open(&mut self, tag: Tag<'_>) {
        match tag {
            Tag::Paragraph | Tag::HtmlBlock => {
                self.flush_if_loose();
            }
            Tag::Heading { level, .. } => {
                self.flush();
                self.before_block();
                let color = if matches!(level, HeadingLevel::H1 | HeadingLevel::H2) { p().flame } else { p().lit };
                self.styles.push(Style::default().fg(color).add_modifier(Modifier::BOLD));
            }
            Tag::BlockQuote(_) => {
                self.flush();
                self.before_block();
                self.quote += 1;
                self.push(|s| s.fg(p().dim));
            }
            Tag::CodeBlock(kind) => {
                self.flush();
                self.before_block();
                let lang = match kind {
                    CodeBlockKind::Fenced(info) => info.to_string(),
                    CodeBlockKind::Indented => String::new(),
                };
                self.code = Some((lang, String::new()));
            }
            Tag::List(start) => {
                self.flush();
                if self.lists.is_empty() {
                    self.before_block();
                }
                self.lists.push(start);
            }
            Tag::Item => {
                self.flush();
                let depth = self.lists.len();
                let bullet = match self.lists.last_mut() {
                    Some(Some(n)) => {
                        let b = format!("{n}. ");
                        *n += 1;
                        b
                    }
                    _ => (if depth > 1 { "◦ " } else { "• " }).to_string(),
                };
                self.indents.push(text::width(&bullet));
                self.bullet = Some(bullet);
            }
            Tag::Table(aligns) => {
                self.flush();
                self.before_block();
                self.table = Some(Table { aligns, ..Default::default() });
            }
            Tag::TableHead => {
                if let Some(t) = &mut self.table {
                    t.head = true;
                }
            }
            Tag::TableRow | Tag::TableCell => {}
            Tag::Emphasis => self.push(|s| s.add_modifier(Modifier::ITALIC)),
            Tag::Strong => self.push(|s| s.add_modifier(Modifier::BOLD)),
            Tag::Strikethrough => self.push(|s| s.add_modifier(Modifier::CROSSED_OUT)),
            Tag::Link { dest_url, .. } => {
                self.links.push(dest_url.to_string());
                self.push(|s| s.fg(p().lit).add_modifier(Modifier::UNDERLINED));
            }
            Tag::Image { dest_url, .. } => {
                self.links.push(dest_url.to_string());
                self.push(|s| s.fg(p().dim));
            }
            _ => {}
        }
    }

    fn flush_if_loose(&mut self) {
        if !self.spans.is_empty() {
            self.flush();
        }
        if self.bullet.is_none() {
            self.before_block();
        }
    }

    fn close(&mut self, tag: TagEnd) {
        match tag {
            TagEnd::Paragraph => {
                self.flush();
                self.gap = true;
            }
            TagEnd::HtmlBlock => {
                // It is told a line at a time, each with its end.
                if let Some(last) = self.spans.last_mut() {
                    last.content = last.content.trim_end_matches('\n').to_string().into();
                }
                self.flush();
                self.gap = true;
            }
            TagEnd::Heading(_) => {
                self.flush();
                self.styles.pop();
                self.gap = true;
            }
            TagEnd::BlockQuote(_) => {
                self.flush();
                self.quote = self.quote.saturating_sub(1);
                self.styles.pop();
                self.gap = true;
            }
            TagEnd::CodeBlock => {
                if let Some((lang, code)) = self.code.take() {
                    let margin = self.margin();
                    let block = code_block(&text::clean(&code), &lang, self.cols, &margin);
                    self.out.extend(block);
                }
                self.gap = true;
            }
            TagEnd::List(_) => {
                self.flush();
                self.lists.pop();
                if self.lists.is_empty() {
                    self.gap = true;
                }
            }
            TagEnd::Item => {
                self.flush();
                self.indents.pop();
                self.bullet = None;
                self.gap = false;
            }
            TagEnd::Table => {
                if let Some(t) = self.table.take() {
                    self.table(t);
                }
                self.gap = true;
            }
            TagEnd::TableHead | TagEnd::TableRow => {
                if let Some(t) = &mut self.table {
                    let row = std::mem::take(&mut t.row);
                    t.rows.push(row);
                    t.head = false;
                }
            }
            TagEnd::TableCell => {
                let cell = std::mem::take(&mut self.spans);
                if let Some(t) = &mut self.table {
                    t.row.push(cell);
                }
            }
            TagEnd::Emphasis | TagEnd::Strong | TagEnd::Strikethrough => {
                self.styles.pop();
            }
            TagEnd::Link => {
                self.styles.pop();
                let url = self.links.pop().unwrap_or_default();
                let said: String = self.spans.iter().rev().take(1).map(|s| s.content.to_string()).collect();
                if !url.is_empty() && !said.contains(&url) && url.starts_with("http") {
                    self.cell_text(format!(" ({url})"), theme::faint());
                }
            }
            TagEnd::Image => {
                self.styles.pop();
                self.links.pop();
            }
            _ => {}
        }
    }
}

fn options() -> Options {
    Options::ENABLE_TABLES | Options::ENABLE_STRIKETHROUGH | Options::ENABLE_TASKLISTS | Options::ENABLE_GFM
}

/// Markdown as rows for a column `cols` wide.
pub fn render(source: &str, cols: usize) -> Vec<Line<'static>> {
    // Whole, before it is parsed: the parser splits text at a bracket, and an
    // escape code cut in two no longer looks like one.
    let source = text::clean(source);
    let mut writer = Writer::new(cols, false, false);
    for event in Parser::new_ext(&source, options()) {
        writer.event(event);
    }
    writer.flush();
    writer.out
}

/// A reply still arriving, drawn a block at a time.
///
/// What arrives next can only change the last block, so every one before it
/// is parsed and drawn once and kept. A long reply was otherwise made again in
/// full for every few words of it. The last can be a whole program, so the
/// lines of a block of code are kept as they are finished too.
#[derive(Default)]
pub struct Growing {
    cols: usize,
    light: bool,
    /// The source of the finished blocks, and their rows.
    source: String,
    done: Rc<Vec<Line<'static>>>,
    gap: bool,
    open: Option<Open>,
}

/// A block of code that has not ended.
struct Open {
    lang: String,
    /// What ends it: as many of these as it started with, or more.
    mark: char,
    marks: usize,
    /// Where the code starts in the source, and how many lines of it are in
    /// the rows that are kept.
    at: usize,
    lines: usize,
}

impl Open {
    fn ends_at(&self, line: &str) -> bool {
        let bare = line.trim_start_matches(' ');
        let after = bare.trim_start_matches(self.mark);
        line.len() - bare.len() < 4 && bare.len() - after.len() >= self.marks && after.trim_start_matches(' ').is_empty()
    }
}

impl Growing {
    /// The rows of the finished blocks of `source`, and of the one after them.
    /// `source` is clean already: a turn's reply is, as it is taken in.
    pub fn draw(&mut self, source: &str, cols: usize) -> (Rc<Vec<Line<'static>>>, Rc<Vec<Line<'static>>>) {
        if self.cols != cols || self.light != theme::is_light() || !source.starts_with(self.source.as_str()) {
            *self = Growing { cols, light: theme::is_light(), ..Default::default() };
        }
        if self.open.is_none() {
            self.settle(source, cols);
        }
        while let Some(open) = self.open.take() {
            if let Some(last) = self.code(open, source, cols) {
                return (Rc::clone(&self.done), Rc::new(last));
            }
            self.settle(source, cols);
        }
        let mut writer = Writer::new(cols, self.gap, !self.done.is_empty());
        for event in Parser::new_ext(&source[self.source.len()..], options()) {
            writer.event(event);
        }
        writer.flush();
        (Rc::clone(&self.done), Rc::new(writer.out))
    }

    /// Keep every block that is finished, and the start of a block of code.
    fn settle(&mut self, source: &str, cols: usize) {
        // By its whole lines. The one still arriving can yet turn out to be
        // more of what is above it, as a row of a table does.
        let rest = &source[self.source.len()..];
        let whole = &rest[..rest.rfind('\n').map_or(0, |i| i + 1)];
        let mut depth = 0usize;
        let mut last = 0;
        let mut lang = None;
        for (event, range) in Parser::new_ext(whole, options()).into_offset_iter() {
            if depth == 0 && !matches!(event, Event::End(_)) {
                // From the start of its line: what it is indented by says what
                // belongs to it.
                last = whole[..range.start].rfind('\n').map_or(0, |i| i + 1);
                lang = match &event {
                    Event::Start(Tag::CodeBlock(CodeBlockKind::Fenced(info))) => Some(info.to_string()),
                    _ => None,
                };
            }
            match event {
                Event::Start(_) => depth += 1,
                Event::End(_) => depth = depth.saturating_sub(1),
                _ => {}
            }
        }
        if last > 0 {
            let mut writer = Writer::new(cols, self.gap, !self.done.is_empty());
            for event in Parser::new_ext(&rest[..last], options()) {
                writer.event(event);
            }
            writer.flush();
            self.gap = writer.gap;
            Rc::make_mut(&mut self.done).append(&mut writer.out);
            self.source.push_str(&rest[..last]);
        }
        // One that is indented has as much taken off each of its lines, and is
        // left to the parser.
        let fence = &whole[last..whole[last..].find('\n').map_or(last, |i| last + i + 1)];
        if let (Some(lang), Some(mark @ ('`' | '~'))) = (lang, fence.chars().next()) {
            let mut writer = Writer::new(cols, self.gap, !self.done.is_empty());
            writer.before_block();
            writer.out.push(Band { room: writer.cols, indent: &[] }.head(&lang));
            Rc::make_mut(&mut self.done).append(&mut writer.out);
            self.source.push_str(fence);
            self.open = Some(Open { lang, mark, marks: fence.chars().take_while(|c| *c == mark).count(), at: self.source.len(), lines: 0 });
        }
    }

    /// As far as a block of code has come: its finished lines are kept, and
    /// what is after them is returned. None when it has ended.
    fn code(&mut self, mut open: Open, source: &str, cols: usize) -> Option<Vec<Line<'static>>> {
        let on = Band { room: cols.max(8), indent: &[] };
        let mut to = self.source.len();
        let mut end = None;
        while let Some(line) = source[to..].find('\n').map(|i| &source[to..=to + i]) {
            if open.ends_at(line.trim_end_matches('\n')) {
                end = Some(to + line.len());
                break;
            }
            to += line.len();
        }
        // The fence that ends it can be there before the end of its line is.
        // What could yet be the indent of one is not a line to the parser.
        let indent = |line: &str| line.len() < 4 && line.bytes().all(|b| b == b' ');
        let arriving = Some(&source[to..]).filter(|line| end.is_none() && !open.ends_at(line) && !indent(line)).unwrap_or_default();
        let mut rows = highlight::code_from(&source[open.at..to + arriving.len()], &open.lang, open.lines);
        let arriving = rows.pop().filter(|_| !arriving.is_empty());
        open.lines += rows.len();
        let done = Rc::make_mut(&mut self.done);
        for row in &rows {
            on.line(row, done);
        }
        // With no line in it, it is drawn with an empty one.
        let mut last = Vec::new();
        if let Some(row) = arriving.or_else(|| (open.lines == 0).then(Vec::new)) {
            on.line(&row, &mut last);
        }
        last.push(on.row(Vec::new()));
        self.source.push_str(&source[self.source.len()..end.unwrap_or(to)]);
        if end.is_some() {
            done.append(&mut last);
            self.gap = true;
            return None;
        }
        self.open = Some(open);
        Some(last)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn rows(source: &str, cols: usize) -> Vec<String> {
        render(source, cols).iter().map(|l| l.spans.iter().map(|s| s.content.as_ref()).collect::<String>()).collect()
    }

    #[test]
    fn numbered_lists_keep_their_numbers() {
        let out = rows("3. three\n4. four\n5. five\n", 40);
        assert_eq!(out, vec!["3. three", "4. four", "5. five"]);
    }

    #[test]
    fn nested_lists_indent_and_wrap_under_their_text() {
        let out = rows("- one\n  - inner item that wraps past the edge of it\n- two\n", 20);
        assert_eq!(out[0], "• one");
        assert!(out[1].starts_with("  ◦ inner"));
        assert!(out[2].starts_with("    "), "{:?}", out[2]);
        assert_eq!(out.last().unwrap(), "• two");
    }

    #[test]
    fn bold_around_code_has_no_stars_left() {
        let out = rows("**use `foo` here**", 40);
        assert_eq!(out, vec!["use foo here"]);
    }

    #[test]
    fn a_code_block_still_arriving_is_drawn() {
        let out = rows("before\n\n```python\nprint(1)\n", 30);
        assert!(out.iter().any(|l| l.contains("print(1)")));
        assert!(out.iter().any(|l| l.contains("python")));
    }

    #[test]
    fn every_row_fits() {
        let source = "# A heading long enough to wrap around\n\nA paragraph with `code` that goes on for a while and wraps.\n\n| a | b |\n|---|---|\n| one long cell of text | two |\n\n> quoted text that also wraps around the edge\n";
        for line in render(source, 24) {
            let width: usize = line.spans.iter().map(|s| text::width(&s.content)).sum();
            assert!(width <= 24, "{width}: {line:?}");
        }
    }

    #[test]
    fn a_table_lines_up() {
        let out = rows("| name | n |\n|---|--:|\n| a | 1 |\n| bb | 22 |\n", 40);
        let widths: Vec<usize> = out.iter().map(|l| text::width(l)).collect();
        assert!(widths.windows(2).all(|w| w[0] == w[1]), "{out:?}");
        assert!(out[1].contains("name"));
    }

    #[test]
    fn a_table_wider_than_the_page_is_cut_and_says_so() {
        let head: Vec<String> = (0..14).map(|i| format!("column {i}")).collect();
        let source = format!("| {} |\n|{}\n| {} |\n", head.join(" | "), "---|".repeat(14), head.join(" | "));
        for line in rows(&source, 40) {
            assert!(text::width(&line) <= 40, "{line}");
        }
        assert!(rows(&source, 40)[1].ends_with('…'));
    }

    const LONG: &str = "# One\n\nA paragraph with **bold** in it\nand a second line.\n\n- a\n- b\n\n  more of b\n\n1. x\n2. y\n\n> quoted\n> text\n\n```rust\nfn a() {\n\n    1\n}\n```\n\n| a | b |\n|---|--:|\n| 1 | 2 |\n\nSetext\n===\n\n---\n\n<b>html</b>\n\nThe end, 日本語 👩\u{200d}💻 and `code`.\n";

    #[test]
    fn a_reply_drawn_as_it_arrives_ends_as_one_drawn_whole() {
        for step in [1usize, 3, 17] {
            let mut growing = Growing::default();
            let mut to = 0;
            let mut got = Vec::new();
            while to < LONG.len() {
                to = (to + step).min(LONG.len());
                while !LONG.is_char_boundary(to) {
                    to += 1;
                }
                let (done, tail) = growing.draw(&LONG[..to], 30);
                got = done.iter().chain(tail.iter()).cloned().collect();
                // At every step, not only the last: what is on screen is
                // what the text so far would be drawn as.
                assert_eq!(got, render(&LONG[..to], 30), "after {to} bytes, {step} at a time");
            }
            assert_eq!(got, render(LONG, 30));
        }
    }

    #[test]
    fn code_drawn_as_it_arrives_is_the_code_whatever_its_fence() {
        for source in [
            "```python\nx = 1\n\n\"\"\"a string\nover lines\"\"\"\ndef f(): pass\n```\nafter\n",
            "```\n```\n\ntext\n\n```sh\n",
            "text right above\n~~~js title=\"a b\"\nlet a = `b`;\n```\n~~\n~~~~  \n# Next\n",
            "````md\n```\ninner\n```\n   ````\n````md\nnot closed\n    ````\n",
            "```rust\nfn a() { /* a long line that wraps around the edge of it, 日本語 */ }\n``` no\n\t```\n```\t\n```rust\nlet b = 2;\n",
            "- in a list\n  ```py\n  a = 1\n  ```\n\n  ```py\n  b = 2\n",
            "> ```py\n> a = 1\n> ```\n\n  ```py\n    b = 2\n  c\n  ```\n",
            "    indented = 1\n\n    more\n\n```c++,ignore\nint a;\n```\n```nonsense\n\n\n```\n<div>\n```\n</div>\n",
            "```\n\n\n",
            "one\n\n```a`b\nnot code\n```\ncode\n",
            "text\n\n  - one\n  - two\n    - in two\n\n   1. x\n   2. y\n\n   ~~~\n   code\n   ~~~\nthe end\n",
        ] {
            let source = &text::clean(source);
            for (step, cols) in [(1usize, 24), (2, 80), (7, 9)] {
                let mut growing = Growing::default();
                let mut to = 0;
                while to < source.len() {
                    to = (to + step).min(source.len());
                    while !source.is_char_boundary(to) {
                        to += 1;
                    }
                    let (done, last) = growing.draw(&source[..to], cols);
                    let got: Vec<_> = done.iter().chain(last.iter()).cloned().collect();
                    assert_eq!(got, render(&source[..to], cols), "{:?}, {step} at a time", &source[..to]);
                }
            }
        }
    }

    /// The same of replies put together from lines that are awkward beside
    /// one another, but for a link's address given on a line of its own: that
    /// can come after what it is of. `CRUCIBLE_REPLIES` makes more of them.
    #[test]
    fn a_reply_of_any_lines_is_drawn_as_it_arrives() {
        const LINES: [&str; 40] = [
            "", "", "", "words that go on for long enough to wrap", "*em* and **bold", "`code", "# Head", "===", "---", "- a", "- b", "  - in b", "    more", "  text", "1. x", "2) y", "   3. z",
            "> quoted", "> - q", ">", "```", "```", "```py", "  ```", "    ```", "````", "~~~", "~~~ js {a}", "x = [1, 'two']", "| a | b |", "|---|--:|", "| 1 | 2 | 3 |", "<div>", "</div>", "<!-- c", "-->",
            "[l](http://a.b) here", "- [x] done", "日本語 🎉 ❤\u{fe0f}", "a\\",
        ];
        let replies = std::env::var("CRUCIBLE_REPLIES").ok().and_then(|n| n.parse().ok()).unwrap_or(40u64);
        for seed in 0..replies {
            let mut dice = seed.wrapping_mul(0x9E37_79B9_7F4A_7C15) | 1;
            let mut roll = |n: usize| {
                dice ^= dice << 13;
                dice ^= dice >> 7;
                dice ^= dice << 17;
                (dice >> 20) as usize % n
            };
            let source = text::clean(&(0..12).map(|_| LINES[roll(LINES.len())]).collect::<Vec<_>>().join("\n"));
            let step = 1 + roll(5);
            let cols = 10 + roll(40);
            let mut growing = Growing::default();
            let mut to = 0;
            while to < source.len() {
                to = (to + step).min(source.len());
                while !source.is_char_boundary(to) {
                    to += 1;
                }
                let (done, last) = growing.draw(&source[..to], cols);
                let got: Vec<String> = done.iter().chain(last.iter()).map(|l| format!("{l:?}")).collect();
                let want: Vec<String> = render(&source[..to], cols).iter().map(|l| format!("{l:?}")).collect();
                assert_eq!(got, want, "reply {seed}, {step} at a time: {:?}", &source[..to]);
            }
        }
    }

    #[test]
    fn a_long_block_of_code_keeps_its_finished_lines() {
        let mut growing = Growing::default();
        let mut source = "```py\n".to_string();
        for i in 0..200 {
            source += &format!("value_{i} = {i}\nhalf a li");
            let (done, last) = growing.draw(&source, 60);
            assert_eq!((done.len(), last.len()), (i + 2, 2), "all but the line that is arriving, and the foot");
            source.truncate(source.len() - "half a li".len());
        }
    }

    #[test]
    fn a_reply_written_over_starts_again() {
        let mut growing = Growing::default();
        growing.draw("one\n\ntwo\n\nthree", 30);
        let (done, tail) = growing.draw("other\n\ntext", 30);
        let all: Vec<_> = done.iter().chain(tail.iter()).cloned().collect();
        assert_eq!(all, render("other\n\ntext", 30));
        let (done, tail) = growing.draw("other\n\ntext", 12);
        let all: Vec<_> = done.iter().chain(tail.iter()).cloned().collect();
        assert_eq!(all, render("other\n\ntext", 12));
    }

    #[test]
    fn html_keeps_its_lines() {
        assert_eq!(rows("before\n\n<div>\n  <b>x</b>\n</div>\n\nafter", 40), ["before", "", "<div>", "  <b>x</b>", "</div>", "", "after"]);
    }

    #[test]
    fn escape_codes_in_a_reply_are_gone() {
        let out = rows("hi \x1b[31mred\x1b[0m", 40);
        assert_eq!(out, vec!["hi red"]);
    }
}
