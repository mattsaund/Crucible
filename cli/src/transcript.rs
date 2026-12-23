// SPDX-License-Identifier: MIT
//! A turn, as rows: what was asked, who has it, what it did, what it said.

use crate::diff;
use crate::doing::{self, Shown};
use crate::feed::Local;
use crate::highlight;
use crate::markdown::{self, Growing};
use crate::state::{Action, Activity, State, Turn};
use crate::text::{self, band, capitalized, compact, count, wrap};
use crate::theme::{self, p};
use ratatui::style::{Modifier, Style};
use ratatui::text::{Line, Span};
use std::rc::Rc;

const OUTPUT_ROWS: usize = 8;
const DIFF_ROWS: usize = 22;
const PROMPT_LINES: usize = 12;
/// The most rows of a command shown before the rest of it is folded.
const COMMAND_ROWS: usize = 4;

/// Rows drawn once and shared with every frame they are in.
pub type Rows = Rc<Vec<Line<'static>>>;

/// Some rows, and how many cells they are in from the left.
pub struct Block {
    pub rows: Rows,
    pub shift: u16,
}

impl Block {
    fn of(rows: Vec<Line<'static>>) -> Block {
        Block { rows: Rc::new(rows), shift: 0 }
    }
}

/// How a turn is to be drawn.
pub struct Look<'a> {
    pub cols: usize,
    /// Long output, diffs and prompts in full.
    pub open: bool,
    /// The thinking in full. It starts closed.
    pub thinking: bool,
    /// The project's folder, which is on screen already and comes off paths.
    pub root: &'a str,
}

/// What has been drawn of the turn still arriving, so that each push costs
/// what it adds and not the whole of the turn again: a long page written
/// early in one was otherwise matched and colored for every push of the rest.
#[derive(Default)]
pub struct Arriving {
    of: (usize, usize, bool, bool),
    actions: Vec<(usize, Rows)>,
    reply: Growing,
}

/// The turn still arriving, and what goes with it.
pub struct Live<'a> {
    pub kept: &'a mut Arriving,
    pub shown: &'a Shown,
    pub index: usize,
    /// The most rows of what it is writing or printing.
    pub tail: usize,
}

fn indent(line: &Line<'static>, by: usize) -> Line<'static> {
    let mut spans = vec![Span::raw(" ".repeat(by))];
    spans.extend(line.spans.iter().cloned());
    Line::from(spans)
}

/// A command's line: what it ran and how it ended, read off its summary.
fn command_of(summary: &str) -> Option<(&str, String, bool)> {
    for tail in ["  (timed out)", "  (stopped)"] {
        if let Some(head) = summary.strip_suffix(tail) {
            return Some((head, tail.trim().trim_matches(['(', ')']).to_string(), false));
        }
    }
    let at = summary.rfind("  (exit ")?;
    let code = summary[at + 8..].strip_suffix(')')?;
    code.parse::<i32>().ok()?;
    Some((&summary[..at], if code == "0" { String::new() } else { format!("exit {code}") }, code == "0"))
}

/// What a command was given to, and the command: the shell, one it named, or
/// Python.
fn prompt_of(command: &str) -> (&str, &str) {
    if let Some(code) = command.strip_prefix("python: ") {
        return ("python ", code);
    }
    match command.split_once("$ ") {
        Some((shell, rest)) if shell.len() < 12 && shell.bytes().all(|c| c.is_ascii_alphanumeric()) => (&command[..shell.len() + 2], rest),
        _ => ("$ ", command),
    }
}

fn marked(mark: Span<'static>, spans: &[Span<'static>], cols: usize) -> Vec<Line<'static>> {
    wrap(spans, cols, &[mark, Span::raw(" ")], &[Span::raw("  ")])
}

fn more(lines: usize, lead: &str) -> Line<'static> {
    Line::from(vec![
        Span::styled(format!("{lead}… +{}", count(lines, "line")), theme::dim()),
        Span::styled("  ctrl+o", theme::faint()),
    ])
}

/// What a command printed. Folded, the start of it, or of one that failed
/// the end, which is where it says why.
fn output_rows(body: &str, look: &Look<'_>, failed: bool, out: &mut Vec<Line<'static>>) {
    let body = body.trim_end();
    if body.is_empty() {
        return;
    }
    // Of the characters boxes are drawn with, which terminals draw themselves.
    let first = [Span::styled("  └ ", theme::faint())];
    let rest = [Span::raw("    ")];
    let limit = if look.open { usize::MAX } else { OUTPUT_ROWS };
    let row = |line: &str| wrap(&[Span::styled(line.to_string(), theme::dim())], look.cols, &rest, &rest);
    let total = body.lines().count();
    let mut kept: Vec<Line<'static>> = Vec::new();
    let mut lines = 0;
    if failed && total > limit {
        for line in body.lines().rev() {
            let wrapped = row(line);
            if !kept.is_empty() && kept.len() + wrapped.len() > limit {
                break;
            }
            kept.splice(0..0, wrapped);
            lines += 1;
        }
        let cut = kept.len().saturating_sub(limit);
        kept.drain(..cut);
        kept.insert(0, more(total - lines, "    "));
    } else {
        for line in body.lines() {
            let wrapped = row(line);
            if !kept.is_empty() && kept.len() + wrapped.len() > limit {
                break;
            }
            kept.extend(wrapped);
            lines += 1;
        }
        kept.truncate(limit);
        if lines < total {
            kept.push(more(total - lines, "    "));
        }
    }
    if let Some(line) = kept.first_mut() {
        if line.spans.first().is_some_and(|s| s.content == rest[0].content) {
            line.spans[0] = first[0].clone();
        }
    }
    out.extend(kept);
}

/// A step's summary with the project's folder taken off the paths in it. The
/// folder is on screen already, and it can take up whole lines. Commands are
/// left exactly as they were run.
fn from_project(summary: &str, root: &str) -> String {
    let root = root.trim_end_matches(['/', '\\']);
    if root.is_empty() {
        return summary.to_string();
    }
    // A longer path that only has it in it is another one.
    let of_a_path = |c: char| c.is_alphanumeric() || "/\\._-".contains(c);
    let mut out = String::new();
    let mut rest = summary;
    while let Some(at) = rest.find(root) {
        out.push_str(&rest[..at]);
        rest = &rest[at + root.len()..];
        let inner = rest.strip_prefix(['/', '\\']).filter(|inner| inner.starts_with(|c: char| !c.is_whitespace()));
        if out.ends_with(of_a_path) || inner.is_none() && rest.trim_start_matches(['/', '\\']).starts_with(of_a_path) {
            out.push_str(root);
        } else if let Some(inner) = inner {
            rest = inner;
        } else {
            out.push('.');
            rest = rest.trim_start_matches(['/', '\\']);
        }
    }
    out + rest
}

/// The command that was run, over as many rows as it has lines, up to a few.
fn command_rows(command: &str, ending: &str, how: Style, look: &Look<'_>, out: &mut Vec<Line<'static>>) {
    let mark = Span::styled("●", how);
    let (prompt, command) = prompt_of(command);
    let lines: Vec<&str> = command.trim_end().lines().collect();
    let mut rows: Vec<Line<'static>> = Vec::new();
    for (i, line) in lines.iter().enumerate() {
        let mut spans = vec![Span::styled(if i == 0 { prompt.to_string() } else { "  ".into() }, theme::faint()), Span::styled((*line).to_string(), theme::bold(theme::text()))];
        if i == 0 && !ending.is_empty() {
            spans.push(Span::styled(format!("  {ending}"), theme::bad()));
        }
        rows.extend(marked(if i == 0 { mark.clone() } else { Span::raw(" ") }, &spans, look.cols));
    }
    if !look.open && rows.len() > COMMAND_ROWS {
        let hidden = rows.len() - COMMAND_ROWS + 1;
        rows.truncate(COMMAND_ROWS - 1);
        rows.push(more(hidden, "    "));
    }
    out.extend(rows);
}

fn action_rows(action: &Action, look: &Look<'_>) -> Vec<Line<'static>> {
    let mut out = Vec::new();
    let summary = action.summary.trim();
    if summary.is_empty() && action.body.is_empty() {
        return out;
    }

    if let Some((who, why)) = summary.split_once(" takes over: ") {
        return marked(
            Span::styled("◆", theme::lit()),
            &[
                Span::styled(who.to_string(), theme::bold(theme::lit())),
                Span::styled(" takes over  ", theme::dim()),
                Span::styled(text::one_line(why), theme::text()),
            ],
            look.cols,
        );
    }

    if let Some((command, ending, ok)) = command_of(summary) {
        command_rows(command, &ending, if ok { theme::good() } else { theme::bad() }, look, &mut out);
        output_rows(&action.body, look, !ok, &mut out);
        return out;
    }

    if !action.language.is_empty() {
        if let Some((rows, cut)) = diff::of_written(&action.body) {
            let (added, removed) = diff::counts(&rows);
            let verb = summary.split(' ').next().unwrap_or("Edited");
            let mut spans = vec![
                Span::styled(capitalized(verb), theme::bold(theme::text())),
                Span::styled(format!(" {}  ", action.language), theme::lit()),
            ];
            if added > 0 {
                spans.push(Span::styled(format!("+{added} "), theme::fg(p().add)));
            }
            if removed > 0 {
                spans.push(Span::styled(format!("-{removed}"), theme::fg(p().del)));
            }
            out.extend(marked(Span::styled("●", theme::flame()), &spans, look.cols));
            let limit = if look.open { usize::MAX } else { DIFF_ROWS };
            out.extend(diff::draw(&rows, &action.language, look.cols, limit, &[Span::raw("  ")]));
            if !cut.is_empty() {
                out.push(Line::from(Span::styled(format!("    {}", cut.trim_matches(['(', ')'])), theme::faint())));
            }
            return out;
        }
    }

    let failed = summary.starts_with("declined") || summary.starts_with("could not") || summary.contains(" could not ");
    let mark = Span::styled("●", if failed { theme::bad() } else { theme::faint() });
    let style = if failed { theme::bad() } else { theme::dim() };
    let said = capitalized(&from_project(&text::one_line(summary), look.root));
    out.extend(marked(mark, &[Span::styled(said, style)], look.cols));
    if !action.picture.is_empty() {
        let room = look.cols.saturating_sub(4);
        let shown = text::fit_left(&from_project(&action.picture, look.root), room);
        out.push(Line::from(vec![Span::styled("  └ ", theme::faint()), Span::styled(shown, theme::dim())]));
    }
    if look.open {
        output_rows(&action.body, look, false, &mut out);
    }
    out
}

/// One stretch of thinking, where it happened among the work. A single line
/// until /showthinking opens them all. `waiting` is the one there from a
/// turn's first moment, with dots in it until the thinking starts.
fn thought_rows(said: &str, live: bool, waiting: bool, hint: bool, look: &Look<'_>) -> Vec<Line<'static>> {
    let word = if live || waiting { "Thinking" } else { "Thought" };
    let style = if live || waiting { theme::lit() } else { theme::dim() };
    let mut head = vec![Span::styled("✻ ", if live || waiting { theme::flame() } else { theme::faint() }), Span::styled(word, style)];
    if waiting && !look.thinking {
        head.push(Span::styled(" ...", theme::faint()));
    }
    if hint && !look.thinking {
        head.push(Span::styled("  /showthinking", theme::faint()));
    }
    let mut out = vec![Line::from(head)];
    if look.thinking {
        let lead = [Span::raw("  ")];
        if waiting {
            out.push(Line::from(Span::styled("  ...", theme::faint())));
        }
        let italic = theme::dim().add_modifier(Modifier::ITALIC);
        for line in said.trim().lines() {
            out.extend(wrap(&[Span::styled(line.to_string(), italic)], look.cols, &lead, &lead));
        }
    }
    out
}

/// What was asked, in a band of its own, under what was sent with it.
fn asked_rows(turn: &Turn, look: &Look<'_>) -> Vec<Line<'static>> {
    let mut out = Vec::new();
    for one in &turn.attachments {
        let label = if one.label.is_empty() { "FILE" } else { one.label.as_str() };
        out.push(Line::from(text::fit_spans(
            vec![Span::styled("+ ", theme::flame()), Span::styled(one.name.clone(), theme::dim()), Span::styled(format!("  {label}"), theme::faint())],
            look.cols,
        )));
    }
    let lines: Vec<&str> = turn.prompt.lines().collect();
    let shown = if look.open { lines.len() } else { lines.len().min(PROMPT_LINES) };
    for (i, line) in lines.iter().take(shown).enumerate() {
        let first = [Span::styled(if i == 0 { "❯ " } else { "  " }, theme::flame())];
        for row in wrap(&[Span::styled((*line).to_string(), theme::text())], look.cols, &first, &[Span::raw("  ")]) {
            out.push(band(row.spans, look.cols, p().raised));
        }
    }
    if lines.len() > shown {
        out.push(band(more(lines.len() - shown, "  ").spans, look.cols, p().raised));
    }
    out
}

/// Who answered. How it was routed is said only when the delegator could not
/// (its keywords, or the default expert), and the load only when there was
/// one, as turnWho in ui/chat.js has it.
fn who_row(turn: &Turn, state: &State, cols: usize) -> Option<Line<'static>> {
    let route = turn.route.as_ref()?;
    let who = if route.expert.is_empty() { "Crucible".to_string() } else { state.expert_name(&route.expert) };
    let mut spans = vec![Span::styled("◆ ", theme::lit()), Span::styled(who, theme::bold(theme::lit()))];
    if ["keywords", "fallback"].contains(&route.source.as_str()) {
        spans.push(Span::styled(format!("  {}", route.source), theme::faint()));
    }
    // One that failed has its time as well, and most often it is that the
    // model did not come in.
    if turn.load_ms > 0.0 && !turn.failed {
        spans.push(Span::styled(format!("  swapped in {:.1}s", turn.load_ms / 1000.0), theme::faint()));
    }
    Some(Line::from(text::fit_spans(spans, cols)))
}

fn meta_row(turn: &Turn) -> Option<Line<'static>> {
    let mut bits = Vec::new();
    if turn.tps > 0.0 {
        bits.push(format!("{:.1} tok/s", turn.tps));
    }
    if turn.prompt_tokens > 0.0 {
        bits.push(format!("{} in", compact(turn.prompt_tokens)));
    }
    if turn.output_tokens > 0.0 {
        bits.push(format!("{} out", compact(turn.output_tokens)));
    }
    if turn.interrupted {
        bits.push("interrupted".to_string());
    } else if turn.canceled {
        bits.push("stopped".to_string());
    }
    (!bits.is_empty()).then(|| Line::from(Span::styled(format!("  {}", bits.join("   ")), theme::faint())))
}

/// The last lines of a file being written, or of what a command has printed,
/// at the foot of the turn, where they arrive. Cut rather than wrapped, so
/// that it is as many rows as it has lines and holds still.
fn tail_rows(kind: &str, tail: &str, language: &str, look: &Look<'_>, most: usize) -> Vec<Line<'static>> {
    let mut lines: Vec<&str> = tail.split('\n').collect();
    if lines.last() == Some(&"") {
        lines.pop();
    }
    let shown = &lines[lines.len().saturating_sub(most)..];
    if kind == "run" {
        let room = look.cols.saturating_sub(4);
        return shown
            .iter()
            .enumerate()
            .map(|(i, line)| {
                let lead = if i == 0 { Span::styled("  └ ", theme::faint()) } else { Span::raw("    ") };
                Line::from(vec![lead, Span::styled(text::fit(line, room), theme::dim())])
            })
            .collect();
    }
    let named = highlight::language_of(language);
    let lang = if named.is_empty() { language } else { named.as_str() };
    let room = look.cols.saturating_sub(2);
    highlight::once(&shown.join("\n"), lang)
        .into_iter()
        .map(|line| {
            let mut spans = vec![Span::raw(" ")];
            spans.extend(text::fit_spans(line, room.saturating_sub(1)));
            indent(&band(spans, room, p().code_bg), 2)
        })
        .collect()
}

/// What a model is in the middle of asking for, in the words of its reply. One
/// with no tools to call writes `WRITE: path` and then the file, or `RUN:` and
/// a command, and the engine takes that back out of the reply once it is done.
/// Until then it is drawn as what it is, and not as the words.
#[derive(Debug, PartialEq)]
enum Asked<'a> {
    /// A file, as far as it has got, colored by its name.
    File(&'a str, &'a str),
    Edit(&'a str),
    Command(String),
    /// Something over as soon as it is asked: a file read, a search.
    Glance,
}

/// What `reply` says, and what it goes on to ask for, if it does.
fn asking(reply: &str) -> (&str, Option<Asked<'_>>) {
    // The first of them: one call to a reply, and nothing comes after it. A
    // file being written can have any words at all in it.
    for (colon, _) in reply.match_indices(':') {
        let head = &reply[..colon];
        let head = head.strip_suffix(" bash").or_else(|| head.strip_suffix(" powershell")).unwrap_or(head);
        let said = head.trim_end_matches(|c: char| c.is_ascii_uppercase());
        if said.ends_with(char::is_alphanumeric) {
            continue;
        }
        let rest = &reply[colon + 1..];
        let (line, after) = rest.split_once('\n').unwrap_or((rest, ""));
        let (line, ended) = (line.trim(), rest.contains('\n'));
        let after = after.trim_start();
        let last = after.is_empty();
        let fenced = last || ["```", "<<<"].iter().any(|open| after.starts_with(open) || open.starts_with(after));
        // What is inside the fence, without the end of it.
        let body = after.split_once('\n').map_or("", |(_, body)| body);
        let body = body.trim_end().strip_suffix("\n```").unwrap_or(body);
        let asked = match &head[said.len()..] {
            "WRITE" if fenced && !(ended && line.is_empty()) => Asked::File(if ended { line } else { "" }, body),
            "PYTHON" if fenced && line.is_empty() => Asked::File("python", body),
            "EDIT" if fenced && !(ended && line.is_empty()) => Asked::Edit(if after.starts_with('<') { after } else { body }),
            "RUN" | "START" if last && !(ended && line.is_empty()) => Asked::Command(line.to_string()),
            "GIT" if last => Asked::Command(format!("git {line}")),
            "GH" if last => Asked::Command(format!("gh {line}")),
            "LIST" | "READ" | "FIND" | "SEARCH" | "FETCH" | "RENDER" if last => Asked::Glance,
            _ => continue,
        };
        return (said.trim_end(), Some(asked));
    }
    (reply, None)
}

/// The command running now, as it will be drawn once it is done, over the last
/// of what it has printed. None when what is running is not one.
fn running_rows(doing: &Activity, look: &Look<'_>, most: usize) -> Option<Vec<Line<'static>>> {
    if doing.kind != "run" || doing.language != "shell" || doing.detail.is_empty() {
        return None;
    }
    let command = match doing.label.as_str() {
        "git" | "gh" => format!("{} {}", doing.label, doing.detail),
        "Running Python" => format!("python: {}", doing.detail),
        _ => doing.detail.clone(),
    };
    let mut out = Vec::new();
    command_rows(&command, "", theme::lit(), look, &mut out);
    if !doing.tail.is_empty() {
        out.extend(tail_rows(&doing.kind, &doing.tail, &doing.language, look, most));
    }
    Some(out)
}

/// The last of what an edit takes out and puts in.
fn edit_tail(body: &str, look: &Look<'_>, most: usize) -> Vec<Line<'static>> {
    let mut side = ' ';
    let mut lines: Vec<(char, &str)> = Vec::new();
    for line in body.lines() {
        match line.get(..7) {
            Some("<<<<<<<") => side = '-',
            Some("=======") => side = '+',
            Some(">>>>>>>") => side = ' ',
            _ if side != ' ' => lines.push((side, line)),
            _ => {}
        }
    }
    // The next mark, still being written.
    if lines.last().is_some_and(|(_, line)| ["=======", ">>>>>>>"].iter().any(|mark| !line.is_empty() && mark.starts_with(line))) {
        lines.pop();
    }
    let room = look.cols.saturating_sub(2);
    lines[lines.len().saturating_sub(most)..]
        .iter()
        .map(|(side, line)| {
            let (style, bg) = if *side == '+' { (theme::fg(p().add), p().add_bg) } else { (theme::fg(p().del), p().del_bg) };
            indent(&band(vec![Span::styled(format!(" {side} {}", text::fit(line, room.saturating_sub(4))), style)], room, bg), 2)
        })
        .collect()
}

/// Every block of rows of one exchange, in order. With `live`, of the turn
/// still arriving: who has it and what it is doing is said as it happens, and
/// the last of what it is making is at its foot.
pub fn blocks(turn: &Turn, look: &Look<'_>, state: &State, mut live: Option<Live<'_>>) -> Vec<Block> {
    let mut out: Vec<Block> = Vec::new();
    let blank = Rc::new(vec![Line::default()]);
    let space = |out: &mut Vec<Block>| out.push(Block { rows: Rc::clone(&blank), shift: 0 });

    let asked = asked_rows(turn, look);
    if !asked.is_empty() {
        out.push(Block::of(asked));
        space(&mut out);
    }
    match &live {
        Some(live) => out.push(Block::of(vec![doing::header(turn, state, live.shown, look.cols)])),
        None => out.extend(who_row(turn, state, look.cols).map(|row| Block::of(vec![row]))),
    }

    // The thinking in among the work, in the order it happened. The last
    // stretch is still going while the turn says it is thinking, and there is
    // one from the turn's first moment, before there is a word in it.
    let early = turn.streaming && !turn.has_thought() && turn.reply.trim().is_empty() && turn.actions.is_empty();
    let thinking_now = state.activity.as_ref().is_some_and(|a| a.kind == "think");
    let mut hint = true;
    let mut big = false;
    // A block of more than a line stands apart from what is around it.
    let mut stack = |out: &mut Vec<Block>, rows: Rows| {
        if rows.is_empty() {
            return;
        }
        let tall = rows.len() > 1;
        if (big || tall) && !out.is_empty() {
            space(out);
        }
        big = tall;
        out.push(Block { rows, shift: 0 });
    };
    if early {
        stack(&mut out, Rc::new(thought_rows("", true, true, true, look)));
    }
    if let Some(live) = &mut live {
        let of = (live.index, look.cols, look.open, theme::is_light());
        if live.kept.of != of {
            *live.kept = Arriving { of, ..Default::default() };
        }
        live.kept.actions.truncate(turn.actions.len());
    }
    for (i, thought) in turn.thoughts.iter().enumerate() {
        if !thought.trim().is_empty() {
            let now = turn.streaming && thinking_now && i + 1 == turn.thoughts.len();
            stack(&mut out, Rc::new(thought_rows(thought, now, false, hint, look)));
            hint = false;
        }
        let Some(action) = turn.actions.get(i) else { continue };
        let rows = match &mut live {
            None => Rc::new(action_rows(action, look)),
            Some(live) => {
                let kept = &mut live.kept.actions;
                let size = action.summary.len() + action.body.len();
                match kept.get(i) {
                    Some((was, rows)) if *was == size => Rc::clone(rows),
                    _ => {
                        let rows = Rc::new(action_rows(action, look));
                        kept.truncate(i);
                        if kept.len() == i {
                            kept.push((size, Rc::clone(&rows)));
                        }
                        rows
                    }
                }
            }
        };
        stack(&mut out, rows);
    }

    let mut foot: Vec<Line<'static>> = Vec::new();
    if turn.failed {
        space(&mut out);
        let said = if turn.reply.trim().is_empty() { "It could not answer." } else { turn.reply.trim() };
        let mut rows = Vec::new();
        for (i, line) in said.lines().enumerate() {
            let lead = if i == 0 { Span::styled("✗ ", theme::bad()) } else { Span::raw("  ") };
            rows.extend(wrap(&[Span::styled(line.to_string(), theme::bad())], look.cols, &[lead], &[Span::raw("  ")]));
        }
        out.push(Block::of(rows));
    } else if !turn.reply.trim().is_empty() {
        let cols = look.cols.saturating_sub(2);
        match &mut live {
            Some(live) => {
                let (said, asked) = asking(&turn.reply);
                if !said.is_empty() {
                    space(&mut out);
                    let (done, last) = live.kept.reply.draw(said, cols);
                    out.push(Block { rows: done, shift: 2 });
                    out.push(Block { rows: last, shift: 2 });
                }
                foot = match asked {
                    Some(Asked::File(name, body)) if !body.is_empty() => tail_rows("write", body, name, look, live.tail),
                    Some(Asked::Edit(body)) => edit_tail(body, look, live.tail),
                    Some(Asked::Command(command)) => {
                        let mut rows = Vec::new();
                        command_rows(&command, "", theme::lit(), look, &mut rows);
                        rows
                    }
                    _ => Vec::new(),
                };
            }
            None => {
                space(&mut out);
                out.push(Block { rows: Rc::new(markdown::render(&turn.reply, cols)), shift: 2 });
            }
        }
    }
    if let (Some(live), Some(doing)) = (&live, state.activity.as_ref().filter(|_| state.busy)) {
        // What it is doing now, over what it asked for: they are the same
        // command, and this one has what it printed.
        if let Some(rows) = running_rows(doing, look, live.tail) {
            foot = rows;
        } else if !doing.tail.is_empty() {
            foot = tail_rows(&doing.kind, &doing.tail, &doing.language, look, live.tail);
        }
    }
    if !foot.is_empty() {
        space(&mut out);
        out.push(Block::of(foot));
    }
    if !turn.streaming {
        if let Some(row) = meta_row(turn) {
            space(&mut out);
            out.push(Block::of(vec![row]));
        }
    }
    space(&mut out);
    out
}

/// A command typed with `!`, as it runs and once it has.
pub fn local_rows(one: &Local, look: &Look<'_>) -> Vec<Line<'static>> {
    let mut out = match &one.done {
        Some(action) => action_rows(action, look),
        None => {
            let took = text::clock(one.began.elapsed().as_secs());
            marked(
                Span::styled("●", theme::lit()),
                &[Span::styled("$ ", theme::faint()), Span::styled(one.command.clone(), theme::bold(theme::text())), Span::styled(format!("  {took}"), theme::faint())],
                look.cols,
            )
        }
    };
    out.push(Line::default());
    out
}

/// Every row of one finished exchange.
pub fn rows(turn: &Turn, look: &Look<'_>, state: &State) -> Vec<Line<'static>> {
    let mut out = Vec::new();
    for block in blocks(turn, look, state, None) {
        match block.shift {
            0 => out.extend(block.rows.iter().cloned()),
            by => out.extend(block.rows.iter().map(|line| indent(line, by as usize))),
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::{json, Value};
    use std::time::Instant;

    fn text_of(lines: &[Line<'_>]) -> Vec<String> {
        lines.iter().map(|l| l.spans.iter().map(|s| s.content.as_ref()).collect::<String>().trim_end().to_string()).collect()
    }

    const LOOK: Look<'static> = Look { cols: 60, open: false, thinking: false, root: "/work/app" };

    fn state(turn: Value) -> State {
        let mut state = State::default();
        state.apply(json!({"turns": [turn], "experts": [{"id": "a", "name": "Programming", "phase": "active"}], "linked": "a"}));
        state
    }

    fn drawn(turn: Value, look: &Look<'_>) -> Vec<String> {
        let state = state(turn);
        text_of(&rows(&state.turns[0], look, &state))
    }

    fn worked() -> Value {
        json!({"rev": 1, "prompt": "go", "reasoning": "about to readabout to answer",
               "actions": [{"summary": "read a.py", "thought_at": 13}]})
    }

    #[test]
    fn thinking_sits_among_the_work_and_starts_closed() {
        let out = drawn(worked(), &LOOK);
        let at = |needle: &str| out.iter().position(|l| l.contains(needle)).unwrap();
        assert!(at("Thought  /showthinking") < at("Read a.py"));
        assert!(at("Read a.py") < out.iter().rposition(|l| l.contains("Thought")).unwrap());
        assert_eq!(out.iter().filter(|l| l.contains("/showthinking")).count(), 1);
        assert!(!out.iter().any(|l| l.contains("about to read")));
    }

    #[test]
    fn showthinking_opens_it() {
        let out = drawn(worked(), &Look { thinking: true, ..LOOK });
        let at = |needle: &str| out.iter().position(|l| l.contains(needle)).unwrap();
        assert!(at("about to read") < at("Read a.py"));
        assert!(at("Read a.py") < at("about to answer"));
    }

    fn live(push: Value, look: &Look<'_>, tail: usize) -> Vec<String> {
        let mut state = State::default();
        state.apply(push);
        let mut shown = Shown::default();
        shown.follow(&state, Instant::now());
        let mut kept = Arriving::default();
        let mut out = Vec::new();
        for block in blocks(&state.turns[0], look, &state, Some(Live { kept: &mut kept, shown: &shown, index: 0, tail })) {
            out.extend(block.rows.iter().map(|l| indent(l, block.shift as usize)));
        }
        text_of(&out)
    }

    fn arriving(turn: Value, activity: Value) -> Value {
        json!({"busy": true, "mood": "thinking", "linked": "a", "turns": [turn], "activity": activity,
               "experts": [{"id": "a", "name": "Programming", "phase": "active"}]})
    }

    #[test]
    fn the_thinking_is_there_from_the_first_moment() {
        let push = arriving(json!({"rev": 1, "prompt": "go", "streaming": true}), json!({"kind": "read", "label": "Reading the prompt", "since": 1}));
        let out = live(push.clone(), &LOOK, 8);
        assert!(out.iter().any(|l| l == "✻ Thinking ...  /showthinking"), "{out:?}");
        assert!(out.iter().any(|l| l.starts_with("◆ Programming  Reading the prompt")));
        let out = live(push, &Look { thinking: true, ..LOOK }, 8);
        assert!(out.windows(2).any(|w| w[0] == "✻ Thinking" && w[1] == "  ..."), "{out:?}");
        // Gone with the first word of an answer from a model that did not think.
        let push = arriving(json!({"rev": 2, "prompt": "go", "streaming": true, "reply": "Yes"}), Value::Null);
        assert!(!live(push, &LOOK, 8).iter().any(|l| l.contains("Think")));
    }

    #[test]
    fn the_stretch_still_going_says_so() {
        let mut turn = worked();
        turn["streaming"] = json!(true);
        let out = live(arriving(turn.clone(), json!({"kind": "think", "label": "Thinking"})), &LOOK, 8);
        assert!(out.iter().any(|l| l == "✻ Thinking"));
        assert_eq!(out.iter().filter(|l| l.contains("✻ Thought")).count(), 1);
        let out = live(arriving(turn, json!({"kind": "run", "label": "Running", "detail": "ls"})), &LOOK, 8);
        assert_eq!(out.iter().filter(|l| l.contains("✻ Thought")).count(), 2);
    }

    #[test]
    fn the_last_of_what_it_is_making_is_at_its_foot() {
        let tail: String = (1..=20).map(|i| format!("line {i}\n")).collect();
        let turn = json!({"rev": 1, "prompt": "go", "streaming": true, "reply": "On it."});
        let out = live(arriving(turn.clone(), json!({"kind": "run", "label": "Running", "detail": "make", "tail": tail, "language": "shell"})), &LOOK, 5);
        let at = |needle: &str| out.iter().position(|l| l.trim() == needle);
        assert!(at("On it.") < at("└ line 16"), "{out:?}");
        assert!(at("line 20").is_some() && at("line 15").is_none());
        let out = live(arriving(turn, json!({"kind": "write", "label": "Writing", "detail": "a.py", "tail": "x = 1\ny = ", "language": "a.py"})), &LOOK, 5);
        assert!(out.iter().any(|l| l == "   x = 1") && out.iter().any(|l| l == "   y ="), "{out:?}");
    }

    #[test]
    fn what_a_reply_asks_for_is_told_from_what_it_says() {
        assert_eq!(asking("Here it is. WRITE: a.py\n```python\nx = 1\ny ="), ("Here it is.", Some(Asked::File("a.py", "x = 1\ny ="))));
        assert_eq!(asking("WRITE: a.py\n```\nx = 1\n```\n"), ("", Some(Asked::File("a.py", "x = 1"))));
        assert_eq!(asking("On it.\n\nWRITE: src/a"), ("On it.", Some(Asked::File("", ""))), "its name is still coming");
        assert_eq!(asking("On it.\n\nWRITE: a.py\n``"), ("On it.", Some(Asked::File("a.py", ""))));
        assert_eq!(asking("EDIT: a.css\n<<<<<<< SEARCH\nred\n"), ("", Some(Asked::Edit("<<<<<<< SEARCH\nred\n"))));
        assert_eq!(asking("PYTHON:\n```\nprint(1)"), ("", Some(Asked::File("python", "print(1)"))));
        assert_eq!(asking("Now it: RUN: npm test"), ("Now it:", Some(Asked::Command("npm test".into()))));
        assert_eq!(asking("RUN bash: ls -l\n"), ("", Some(Asked::Command("ls -l".into()))));
        assert_eq!(asking("GIT: status"), ("", Some(Asked::Command("git status".into()))));
        assert_eq!(asking("I will look.\nREAD: a.py 1-20"), ("I will look.", Some(Asked::Glance)));
        // Words that are a file's are not another call.
        assert_eq!(asking("WRITE: a.md\n```\nRUN: npm test"), ("", Some(Asked::File("a.md", "RUN: npm test"))));
        for prose in ["REWRITE: a.py\n```\n", "The verb WRITE: makes a file\nand nothing else", "WRITE:\n```\nx", "PYTHON: is a language\n```\n", "NOTE: it is slow", "RUN: it\n\nand then look", "no verbs: none"] {
            assert_eq!(asking(prose), (prose, None), "{prose}");
        }
    }

    #[test]
    fn a_command_is_drawn_as_one_from_when_it_is_asked_for() {
        let turn = |reply: &str| json!({"rev": 1, "prompt": "go", "streaming": true, "reply": reply});
        let out = live(arriving(turn("Checking. RUN: npm te"), Value::Null), &LOOK, 5);
        assert!(out.iter().any(|l| l == "● $ npm te") && !out.iter().any(|l| l.contains("RUN")), "{out:?}");
        let out = live(arriving(turn("Checking. RUN: npm test"), json!({"kind": "run", "label": "Running", "detail": "npm test", "language": "shell", "tail": "ok 1\n"})), &LOOK, 5);
        assert_eq!(out.iter().filter(|l| l.contains("$ npm test")).count(), 1);
        assert!(out.windows(2).any(|w| w[0] == "● $ npm test" && w[1] == "  └ ok 1"), "{out:?}");
        let out = live(arriving(turn(""), json!({"kind": "run", "label": "git", "detail": "status", "language": "shell"})), &LOOK, 5);
        assert!(out.iter().any(|l| l == "● $ git status"), "{out:?}");
    }

    #[test]
    fn a_file_being_written_is_its_last_lines_and_not_the_whole_of_it() {
        let reply = format!("On it. WRITE: a.py\n```\n{}", (1..=20).map(|i| format!("x{i} = 1\n")).collect::<String>());
        let turn = json!({"rev": 1, "prompt": "go", "streaming": true, "reply": reply});
        let out = live(arriving(turn, json!({"kind": "write", "label": "Writing", "detail": "a.py"})), &LOOK, 5);
        let at = |needle: &str| out.iter().position(|l| l.trim() == needle);
        assert!(at("On it.") < at("x16 = 1"), "{out:?}");
        assert!(at("x20 = 1").is_some() && at("x15 = 1").is_none());
        assert!(!out.iter().any(|l| l.contains("WRITE") || l.contains("```")));
        let turn = json!({"rev": 1, "prompt": "go", "streaming": true, "reply": "EDIT: a.css\n<<<<<<< SEARCH\nred\n=======\nblue"});
        let out = live(arriving(turn, Value::Null), &LOOK, 5);
        assert!(out.iter().any(|l| l == "   - red") && out.iter().any(|l| l == "   + blue"), "{out:?}");
        assert_eq!(edit_tail("<<<<<<< SEARCH\nred\n===", &LOOK, 5).len(), 1);
    }

    #[test]
    fn a_turn_drawn_as_it_arrives_is_drawn_the_same_once_it_is_done() {
        let turn = json!({"rev": 1, "prompt": "go", "reply": "# Done\n\nAll of it.", "reasoning": "hm", "route": {"expert": "a"},
                          "actions": [{"summary": "wrote a.py", "language": "a.py", "body": "@@ line 1 @@\n+x = 1\n"}, {"summary": "ls  (exit 0)", "body": "a.py"}]});
        let whole = drawn(turn.clone(), &LOOK);
        let mut going = turn;
        going["streaming"] = json!(true);
        let out = live(arriving(going, Value::Null), &LOOK, 8);
        assert_eq!(out, whole);
    }

    fn action(summary: &str, body: &str, language: &str) -> Vec<String> {
        let a = Action { summary: summary.into(), body: body.into(), language: language.into(), ..Default::default() };
        text_of(&action_rows(&a, &Look { cols: 40, ..LOOK }))
    }

    #[test]
    fn a_command_reads_as_a_command() {
        let out = action("$ npm test  (exit 1)", "failed\n", "");
        assert_eq!(out[0], "● $ npm test  exit 1");
        assert!(out[1].contains("failed"));
        let quiet = action("git status  (exit 0)", "", "");
        assert_eq!(quiet, vec!["● $ git status"]);
    }

    #[test]
    fn a_command_of_several_lines_keeps_them() {
        let out = action("$ python3 - <<EOF\nimport sys\nprint(1)\nEOF  (exit 0)", "1", "");
        assert_eq!(out[..4], ["● $ python3 - <<EOF", "    import sys", "    print(1)", "    EOF"]);
        let out = action("$ a\nb\nc\nd\ne\nf  (exit 0)", "", "");
        assert_eq!(out, vec!["● $ a", "    b", "    c", "    … +3 lines  ctrl+o"]);
    }

    #[test]
    fn long_output_folds() {
        let body: String = (0..30).map(|i| format!("line {i}\n")).collect();
        let out = action("ls  (exit 0)", &body, "");
        assert_eq!(out.len(), 10);
        assert!(out[1].ends_with("└ line 0"));
        assert!(out.last().unwrap().contains("+22 lines"));
        // One that failed says why at its end.
        let out = action("ls  (exit 2)", &body, "");
        assert_eq!(out.len(), 10);
        assert!(out[1].contains("+22 lines") && out.last().unwrap().ends_with("line 29"), "{out:?}");
    }

    #[test]
    fn an_edit_shows_its_diff() {
        let out = action("edited a.py  +1 -1", "@@ line 3 @@\n-old\n+new\n", "a.py");
        assert!(out[0].starts_with("● Edited a.py"));
        assert!(out.iter().any(|l| l.contains("- old")));
        assert!(out.iter().any(|l| l.contains("+ new")));
    }

    #[test]
    fn the_project_folder_comes_off_a_steps_path() {
        assert_eq!(action("read /work/app/src/a.py", "", ""), vec!["● Read src/a.py"]);
        assert_eq!(action("listed /work/app (3 entries)", "", ""), vec!["● Listed . (3 entries)"]);
        assert_eq!(action("listed /work/app/ (3 entries)", "", ""), vec!["● Listed . (3 entries)"]);
        // The name of another can start the same, or have it further in.
        for other in ["read /work/application/a.py", "read /work/app-2/a.py", "read /work/app.bak", "read /home/work/app/a.py", "read /work/app 2"] {
            assert_eq!(from_project(other, "/work/app"), other.replace("/work/app 2", ". 2"));
        }
        assert_eq!(from_project("moved /work/app/a.py to /work/app/b/a.py", "/work/app/"), "moved a.py to b/a.py");
        assert_eq!(from_project("read /etc/hosts", "/"), "read /etc/hosts");
        assert_eq!(from_project(r"read C:\work\app\src\a.py", r"C:\work\app"), r"read src\a.py");
        assert_eq!(action("$ cat /work/app/a  (exit 0)", "", "")[0], "● $ cat /work/app/a");
        assert_eq!(action("bash$ echo $ x  (exit 0)", "", "")[0], "● bash$ echo $ x");
        assert_eq!(action("python: print(1)  (exit 0)", "", "")[0], "● python print(1)");
        assert_eq!(action("a.css: those lines are not in the file", "", "")[0], "● a.css: those lines are not in the file");
    }

    #[test]
    fn a_handoff_names_who_took_it() {
        let out = action("Writing takes over: the docs", "", "");
        assert!(out[0].starts_with("◆ Writing takes over"));
    }

    #[test]
    fn who_answered_says_no_more_than_the_app_does() {
        let with = |source: &str, load: f64, failed: bool| {
            let out = drawn(json!({"rev": 1, "prompt": "p", "reply": "r", "load_ms": load, "failed": failed, "route": {"expert": "a", "confidence": 0.56, "source": source}}), &LOOK);
            out.into_iter().find(|l| l.starts_with('◆')).unwrap()
        };
        assert_eq!(with("router model", 0.0, false), "◆ Programming");
        assert_eq!(with("pinned", 0.0, false), "◆ Programming");
        assert_eq!(with("keywords", 1234.0, false), "◆ Programming  keywords  swapped in 1.2s");
        assert_eq!(with("keywords", 1234.0, true), "◆ Programming  keywords");
    }

    #[test]
    fn a_turn_says_how_it_was_cut_short() {
        let last = |end: Value| {
            let mut turn = json!({"rev": 1, "prompt": "p", "reply": "r", "output_tokens": 12, "route": {"expert": "a"}});
            turn.as_object_mut().unwrap().extend(end.as_object().unwrap().clone());
            drawn(turn, &LOOK).into_iter().rfind(|l| !l.trim().is_empty()).unwrap().trim().to_string()
        };
        assert_eq!(last(json!({})), "12 out");
        assert_eq!(last(json!({"canceled": true})), "12 out   stopped");
        // By Crucible closing, which is a stop as well: the one word for it.
        assert_eq!(last(json!({"canceled": true, "interrupted": true})), "12 out   interrupted");
    }

    #[test]
    fn nothing_is_wider_than_the_page() {
        let turn = json!({"rev": 1, "prompt": "p ".repeat(80), "reply": "w".repeat(200), "reasoning": "t ".repeat(90), "route": {"expert": "a"},
                          "attachments": [{"name": "n".repeat(90), "label": "PDF"}],
                          "actions": [{"summary": format!("read {}", "x/".repeat(60)), "picture": "/p/".repeat(40)}, {"summary": format!("{}  (exit 3)", "c".repeat(90)), "body": "日本".repeat(50)},
                                      {"summary": "wrote a.py", "language": "a.py", "body": format!("@@ line 1 @@\n+{}\n", "y".repeat(99))}]});
        for (cols, thinking) in [(24, false), (57, true)] {
            let state = state(turn.clone());
            for line in rows(&state.turns[0], &Look { cols, thinking, open: thinking, ..LOOK }, &state) {
                assert!(text::line_width(&line.spans) <= cols, "{cols}: {line:?}");
            }
        }
    }
}
