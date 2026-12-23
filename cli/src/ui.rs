// SPDX-License-Identifier: MIT
//! The chat screen: the conversation, the line saying what it is doing, the
//! box, and the line under it.

use crate::app::{App, Screen};
use crate::attach;
use crate::bench;
use crate::chrome;
use crate::commands;
use crate::diff;
use crate::doing;
use crate::feed::What;
use crate::models;
use crate::overlay;
use crate::reasoning;
use crate::screens;
use crate::settings;
use crate::state::{b, list, n, s, State};
use crate::text::{self, bytes, clock, compact, count, fit, fit_left, line_width, width};
use crate::theme::{self, p};
use ratatui::layout::Rect;
use ratatui::style::Style;
use ratatui::text::{Line, Span};
use ratatui::widgets::{Block, BorderType, Borders, Clear, Widget};
use ratatui::Frame;
use serde_json::Value;
use std::rc::Rc;

const FLAME: [&str; 12] = [
    "⠀⠀⠀⠀⠀⠀⢱⣆⠀⠀⠀⠀⠀⠀",
    "⠀⠀⠀⠀⠀⠀⠈⣿⣷⡀⠀⠀⠀⠀",
    "⠀⠀⠀⠀⠀⠀⢸⣿⣿⣷⣧⠀⠀⠀",
    "⠀⠀⠀⠀⡀⢠⣿⡟⣿⣿⣿⡇⠀⠀",
    "⠀⠀⠀⠀⣳⣼⣿⡏⢸⣿⣿⣿⢀⠀",
    "⠀⠀⠀⣰⣿⣿⡿⠁⢸⣿⣿⡟⣼⡆",
    "⢰⢀⣾⣿⣿⠟⠀⠀⣾⢿⣿⣿⣿⣿",
    "⢸⣿⣿⣿⡏⠀⠀⠀⠃⠸⣿⣿⣿⡿",
    "⢳⣿⣿⣿⠀⠀⠀⠀⠀⠀⢹⣿⡿⡁",
    "⠀⠹⣿⣿⡄⠀⠀⠀⠀⠀⢠⣿⡞⠁",
    "⠀⠀⠈⠛⢿⣄⠀⠀⠀⣠⠞⠋⠀⠀",
    "⠀⠀⠀⠀⠀⠀⠉⠀⠀⠀⠀⠀⠀⠀",
];

pub fn draw(frame: &mut Frame, app: &mut App) {
    let area = frame.area();
    if area.width < 20 || area.height < 8 {
        frame.buffer_mut().set_string(0, 0, fit("Too small", area.width as usize), theme::dim());
        return;
    }
    // The pages lay themselves out by it too, and the chat is not drawn, nor
    // told that the window has changed, while one of them is showing.
    app.feed.area.width = area.width;
    match app.screen {
        Screen::Chat => chat(frame, app, area),
        Screen::Settings(_) => settings::draw(frame, app, area),
        Screen::Models(_) => models::draw(frame, app, area),
        Screen::Page(_) => screens::draw(frame, app, area),
    }
    overlay::draw(frame, app);
    selection(frame, app);
    theme::paint(frame.buffer_mut());
    if !app.truecolor {
        theme::downgrade(frame.buffer_mut());
    }
}

fn selection(frame: &mut Frame, app: &mut App) {
    let Some(sel) = app.selection else { return };
    if sel.from == sel.to {
        return;
    }
    let (a, b) = if (sel.from.1, sel.from.0) <= (sel.to.1, sel.to.0) { (sel.from, sel.to) } else { (sel.to, sel.from) };
    let area = frame.area();
    let buf = frame.buffer_mut();
    let mut copied = String::new();
    for y in a.1..=b.1.min(area.height.saturating_sub(1)) {
        let left = if y == a.1 { a.0 } else { 0 };
        let right = if y == b.1 { b.0 } else { area.width.saturating_sub(1) };
        let mut row = String::new();
        let mut x = left;
        while x <= right.min(area.width.saturating_sub(1)) {
            if let Some(cell) = buf.cell_mut((x, y)) {
                let symbol = cell.symbol().to_string();
                let wide = width(&symbol) > 1;
                row.push_str(&symbol);
                cell.set_style(Style::default().fg(p().ink).bg(p().flame));
                if wide {
                    x += 1;
                    if let Some(next) = buf.cell_mut((x, y)) {
                        next.set_style(Style::default().fg(p().ink).bg(p().flame));
                    }
                }
            }
            x += 1;
        }
        copied.push_str(row.trim_end());
        if y != b.1 {
            copied.push('\n');
        }
    }
    if sel.done {
        crate::copy_to_clipboard(&copied);
        app.selection = None;
        app.say("Copied");
    }
}

/// What is going on, in one short line that stays put until it moves on to
/// something else, or what was last said when nothing is.
fn working(app: &App, cols: usize) -> Line<'static> {
    let state = &app.state;
    let ms = app.born.elapsed().as_millis() as usize;
    if let Some(edit) = &state.pending_edit {
        return Line::from(vec![
            Span::styled("◆ ", theme::lit()),
            Span::styled("Waiting on you", theme::bold(theme::lit())),
            Span::styled(format!("  {}", fit_left(&edit.path, cols.saturating_sub(20))), theme::dim()),
        ]);
    }
    // Scrolled away, Esc comes back first.
    let stop = if state.busy && app.feed.scroll == 0 { "esc to stop" } else { "" };
    // Shown whatever else is going on: picking an expert loads it with no
    // prompt running, and that is a load to watch like any other.
    if let Some((name, share)) = doing::loading(state) {
        let lead = share.map_or("Loading".to_string(), |v| format!("Loading {}", chrome::percent(v)));
        return doing::indicator(ms, &lead, &name, stop, cols);
    }
    if state.busy {
        let seconds = app.began.map_or(0, |t| t.elapsed().as_secs());
        let lead = if app.shown.step.lead.is_empty() { "Working" } else { &app.shown.step.lead };
        return doing::indicator(ms, &format!("{lead} {}", clock(seconds)), &app.shown.step.said, stop, cols);
    }
    if let Some(out) = &app.outbox {
        let name = out.tiles.iter().find(|t| t.waiting).map(|t| t.name.clone()).unwrap_or_default();
        return doing::indicator(ms, "Reading", &name, "", cols);
    }
    if app.first_push {
        return doing::indicator(ms, "Starting", "", "", cols);
    }
    // Words of their own start where the words beside a mark do.
    let words = |said: &str, style: Style| Line::from(vec![Span::raw("  "), Span::styled(fit(&text::one_line(said), cols.saturating_sub(2)), style)]);
    if let Some((said, bad, _)) = &app.note {
        return words(said, if *bad { theme::bad() } else { theme::lit() });
    }
    if let Some(setup) = state.raw.get("setup").filter(|x| b(x, "running")) {
        if let Some(now) = list(setup, "items").iter().find(|i| s(i, "state") == "working") {
            let share = now.get("progress").and_then(Value::as_f64).map_or(String::new(), |v| format!(" {}", chrome::percent(v)));
            return doing::indicator(ms, &format!("Setting up{share}"), &s(now, "label"), "/setup", cols);
        }
    }
    if let Some(d) = list(&state.raw, "downloads").iter().find(|d| models::is_going(d)) {
        let total = n(d, "total");
        let share = if total > 0.0 { n(d, "done") / total } else { 0.0 };
        return doing::indicator(ms, &format!("Downloading {}", chrome::percent(share)), &s(d, "repo"), "/models", cols);
    }
    if let Some((share, name)) = state.bench.as_ref().and_then(bench::going) {
        return doing::indicator(ms, &format!("Benchmarking {}", chrome::percent(share)), &name, "/bench", cols);
    }
    // News for a moment, and an error until something else happens.
    let fresh = app.status_at.is_some_and(|at| at.elapsed().as_secs() < 6);
    if !state.status.is_empty() && (state.mood == "error" || fresh) {
        return words(&text::capitalized(&state.status), if state.mood == "error" { theme::bad() } else { theme::dim() });
    }
    let problem = s(&state.raw, "delegator_problem");
    if !problem.is_empty() {
        return words(&format!("Delegator: {problem}"), theme::bad());
    }
    Line::default()
}

/// A part of the line under the box, and how much it matters: the least goes
/// first when there is not room for all of them.
struct Part {
    worth: u8,
    spans: Vec<Span<'static>>,
}

/// The foot: who has it, how it is set up, what it has cost.
fn status_line(app: &App, cols: usize) -> Line<'static> {
    let state = &app.state;
    let raw = &state.raw;
    let mut left: Vec<Part> = Vec::new();
    let mut right: Vec<Part> = Vec::new();
    let add = |side: &mut Vec<Part>, worth: u8, said: String, style: Style| side.push(Part { worth, spans: vec![Span::styled(said, style)] });

    // Who prompts go to when that was chosen, and who has the turn while one
    // runs. Between turns with nobody chosen, the delegator.
    let target = app.route_target();
    let now = if state.busy { state.expert_now().or_else(|| target.as_ref().and_then(|id| state.expert(id))) } else { target.as_ref().and_then(|id| state.expert(id)) };
    match now {
        Some(e) => {
            left.push(Part { worth: 100, spans: vec![Span::styled("◆ ", theme::lit()), Span::styled(e.name.clone(), theme::bold(theme::lit()))] });
            add(&mut left, 50, fit(e.model_name(), 34), theme::dim());
            if !e.provider.is_empty() {
                add(&mut left, 30, e.provider.clone(), theme::faint());
            }
        }
        None => left.push(Part { worth: 100, spans: vec![Span::styled("◇ ", theme::dim()), Span::styled("Delegator", theme::dim())] }),
    }
    for said in reasoning::said(app) {
        add(&mut left, 60, said, theme::dim());
    }
    if b(raw, "auto_edits") {
        add(&mut left, 95, "auto edits".into(), theme::flame());
    } else {
        add(&mut left, 40, "ask before edits".into(), theme::faint());
    }
    // The seat it is given says so in its name, once there is one.
    if let Some((_, name)) = app.testing.as_ref().filter(|_| target.is_none()) {
        add(&mut left, 85, format!("testing {name}"), theme::lit());
    }

    let tps = n(raw, "tokens_per_second");
    if state.busy && tps > 0.0 {
        add(&mut right, 35, format!("{tps:.0} tok/s"), theme::faint());
    }
    if raw.get("update").is_some() {
        add(&mut right, 70, "/update".into(), theme::lit());
    }
    let made = app.shelf.made();
    if made > 0 {
        add(&mut right, 55, format!("{made} on the /shelf"), theme::dim());
    }
    let usage = raw.get("session_usage").cloned().unwrap_or(Value::Null);
    add(&mut right, 45, format!("{} in  {} out", compact(n(&usage, "input_tokens")), compact(n(&usage, "output_tokens"))), theme::faint());
    let size = n(raw, "context_size");
    let used = if size > 0.0 { (n(raw, "context_used") / size * 100.0).round() } else { 0.0 };
    // A context nearly full is about to start forgetting the beginning, and
    // nothing else says so.
    add(&mut right, if used >= 75.0 { 98 } else { 90 }, format!("{used:.0}% context"), if used >= 75.0 { theme::lit() } else { theme::faint() });

    let long = |parts: &[Part], gap: usize| parts.iter().map(|x| line_width(&x.spans)).sum::<usize>() + gap * parts.len().saturating_sub(1);
    while long(&left, 3) + long(&right, 2) + 2 > cols && left.len() + right.len() > 1 {
        let least = left.iter().chain(right.iter()).map(|x| x.worth).min().unwrap_or(0);
        left.retain(|x| x.worth != least);
        right.retain(|x| x.worth != least);
    }
    let free = cols.saturating_sub(long(&left, 3) + long(&right, 2));
    let mut spans = Vec::new();
    for (parts, gap) in [(left, 3), (right, 2)] {
        for (i, part) in parts.into_iter().enumerate() {
            if i > 0 {
                spans.push(Span::raw(" ".repeat(gap)));
            }
            spans.extend(part.spans);
        }
        if gap == 3 {
            spans.push(Span::raw(" ".repeat(free)));
        }
    }
    Line::from(text::fit_spans(spans, cols))
}

/// What stands between this and a first answer, one thing at a time in the
/// order they have to be fixed, or that there is nothing.
fn readiness(app: &App) -> (String, &'static str) {
    let state = &app.state;
    if state.experts.is_empty() && app.config.is_null() {
        return ("Starting".into(), "");
    }
    let seated = state.seated().count();
    let local = state.seated().any(|e| e.provider.is_empty());
    let no_runtime = app.data.get("runtimes").is_some_and(|r| b(r, "loadable") && !list(r, "runtimes").iter().any(|x| b(x, "installed")));
    let installing = state.raw.get("setup").is_some_and(|x| b(x, "running"));
    if no_runtime && (local || seated == 0) && !installing {
        // Only when something local wants one. A roster answered entirely by
        // providers needs no runtime, and is not told to install one.
        return ("No runtime".into(), "/runtimes");
    }
    if seated == 0 {
        let any = app.data.get("models").is_some_and(|m| !list(m, "models").is_empty());
        return ("No model selected".into(), if any { "/experts" } else { "/models" });
    }
    (format!("{} ready", count(seated, "expert")), "")
}

/// What Crucible is fetching for itself, while it is, and what failed.
fn setup_rows(state: &State, cols: usize) -> Vec<Line<'static>> {
    let Some(setup) = state.raw.get("setup") else { return Vec::new() };
    let items = list(setup, "items");
    let any = |phase: &str| items.iter().any(|i| s(i, "state") == phase);
    if !b(setup, "running") && !any("failed") && !any("stopped") {
        return Vec::new();
    }
    let head = if b(setup, "running") { "SETTING UP" } else if any("failed") { "SETUP FAILED" } else { "STOPPED" };
    let mut out = vec![Line::default(), chrome::heading(head)];
    let labels = items.iter().map(|i| width(&s(i, "label"))).max().unwrap_or(0).min(cols / 2);
    for item in items {
        let phase = s(item, "state");
        let detail = s(item, "detail");
        let size = n(item, "download");
        let (said, style) = match phase.as_str() {
            "done" => ("Ready".to_string(), theme::good()),
            "waiting" => (if size > 0.0 { format!("Waiting, {}", bytes(size)) } else { "Waiting".into() }, theme::faint()),
            "failed" => (if detail.is_empty() { "Failed".into() } else { detail }, theme::bad()),
            _ => (if detail.is_empty() { text::capitalized(&phase) } else { text::capitalized(&detail) }, theme::lit()),
        };
        let mut spans = vec![Span::raw("   "), Span::styled(text::pad(&s(item, "label"), labels), theme::text()), Span::raw("  ")];
        if let Some(share) = item.get("progress").and_then(Value::as_f64).filter(|_| phase == "working") {
            spans.extend(chrome::bar(share, 14));
            spans.push(Span::styled(format!("  {}  ", chrome::percent(share)), theme::lit()));
        }
        spans.push(Span::styled(said, style));
        out.push(Line::from(text::fit_spans(spans, cols)));
    }
    if !b(setup, "running") {
        out.push(Line::from(vec![Span::raw("   "), Span::styled("/setup", theme::lit()), Span::styled(" to go on", theme::dim())]));
    }
    out
}

fn welcome(app: &App, cols: usize, rows: usize) -> Vec<Line<'static>> {
    let state = &app.state;
    let (ready, fix) = readiness(app);
    // The mark is drawn where there is room for it, and left out where it
    // would push what is said off the screen.
    let setup = setup_rows(state, cols);
    let tall = cols >= 58 && rows >= FLAME.len() + 2 + setup.len();
    let room = cols.saturating_sub(if tall { 24 } else { 4 });
    let mut info = vec![
        Line::from(vec![Span::styled("Crucible", theme::bold(theme::flame())), Span::styled(format!("  {}", s(&state.raw, "version")), theme::dim())]),
        Line::from(Span::styled(fit_left(&state.project_display(), room), theme::text())),
        Line::from(vec![Span::styled(ready, if fix.is_empty() { theme::dim() } else { theme::lit() }), Span::styled(if fix.is_empty() { String::new() } else { format!("  {fix}") }, theme::dim())]),
        Line::default(),
    ];
    let keys = [("/help", "commands"), ("/models", "download"), ("/settings", "")];
    let mut line: Vec<Span<'static>> = Vec::new();
    for (key, what) in keys {
        let one = format!("{key} {what}");
        if line_width(&line) + width(&one) + 3 > room {
            break;
        }
        line.push(Span::styled(key.to_string(), theme::lit()));
        line.push(Span::styled(format!(" {what}   "), theme::dim()));
    }
    info.push(Line::from(line));
    let mut out = vec![Line::default()];
    if tall {
        for (i, row) in FLAME.iter().enumerate() {
            let mut spans = vec![Span::raw("  "), Span::styled((*row).to_string(), theme::flame()), Span::raw("    ")];
            if let Some(line) = i.checked_sub(4).and_then(|i| info.get(i)) {
                spans.extend(line.spans.iter().cloned());
            }
            out.push(Line::from(spans));
        }
    } else {
        out.extend(info.into_iter().map(|line| {
            let mut spans = vec![Span::raw("  ")];
            spans.extend(line.spans);
            Line::from(spans)
        }));
    }
    out.extend(setup);
    out.push(Line::default());
    out
}

/// The question about an edit, in place above the box, in at most `room` rows.
fn edit_rows(app: &App, cols: usize, room: usize) -> Vec<Line<'static>> {
    let Some(edit) = &app.state.pending_edit else { return Vec::new() };
    let rows = diff::of_files(&edit.before, &edit.after);
    let (added, removed) = diff::counts(&rows);
    let mut out = vec![Line::from(text::fit_spans(
        vec![
            Span::styled("● ", theme::flame()),
            Span::styled(if edit.before.is_empty() { "New file " } else { "Edit " }, theme::bold(theme::text())),
            Span::styled(fit_left(&edit.path, cols.saturating_sub(24)), theme::lit()),
            Span::styled(format!("  +{added}"), theme::fg(p().add)),
            Span::styled(if removed > 0 { format!(" -{removed}") } else { String::new() }, theme::fg(p().del)),
        ],
        cols,
    ))];
    let limit = room.saturating_sub(4).max(1);
    if rows.is_empty() {
        out.push(Line::from(Span::styled("  no change", theme::dim())));
    } else {
        out.extend(diff::draw(&rows, &edit.path, cols, limit, &[Span::raw("  ")]));
    }
    out.push(Line::from(vec![
        Span::styled("  y", theme::bold(theme::good())),
        Span::styled(" allow   ", theme::dim()),
        Span::styled("n", theme::bold(theme::bad())),
        Span::styled(" deny   ", theme::dim()),
        Span::styled("a", theme::bold(theme::lit())),
        Span::styled(" allow all from now on", theme::dim()),
    ]));
    out
}

/// The whole of the edit being asked about, to read before answering.
pub fn read_edit(app: &mut App) {
    let Some(edit) = app.state.pending_edit.clone() else { return };
    let (path, rows) = (edit.path.clone(), diff::of_files(&edit.before, &edit.after));
    app.read(&edit.path, move |cols| diff::draw(&rows, &path, cols.saturating_sub(4).max(20), usize::MAX, &[Span::raw("  ")]));
}

fn chat(frame: &mut Frame, app: &mut App, area: Rect) {
    let cols = area.width as usize;
    // Its text on the same edge as everything said above it.
    let inner_cols = cols.saturating_sub(5).max(8);
    let box_rows = app.input.rows(inner_cols);
    let tiles = u16::from(!app.attached.is_empty());
    let box_inner = (box_rows.len() as u16).clamp(1, (area.height / 3).max(3).min(area.height.saturating_sub(6 + tiles)).max(1));
    let box_h = box_inner + tiles + 2;
    let queued = (app.queue.len() as u16).min(3).min(area.height.saturating_sub(box_h + 6));
    let foot = box_h + 2 + queued;
    let feed_h = area.height.saturating_sub(foot);
    let mut feed = Rect { x: area.x, y: area.y, width: area.width, height: feed_h };
    let queue_area = Rect { x: area.x + 1, y: feed.bottom(), width: area.width.saturating_sub(2), height: queued };
    let work = Rect { x: area.x + 1, y: queue_area.bottom(), width: area.width.saturating_sub(2), height: 1 };
    let box_area = Rect { x: area.x, y: work.bottom(), width: area.width, height: box_h };
    let foot_line = Rect { x: area.x + 1, y: box_area.bottom(), width: area.width.saturating_sub(2), height: 1 };
    let feed_cols = cols.saturating_sub(2).max(10);

    // --- an edit waiting on an answer ------------------------------------------
    //
    // Under the conversation rather than over it, so that what led to it can
    // still be read.
    if app.state.pending_edit.is_some() {
        let room = (feed.height as usize * 2 / 3).max(5).min(feed.height as usize);
        let rows = match &app.edit_drawn {
            Some((c, r, rows)) if (*c, *r) == (feed_cols, room) => Rc::clone(rows),
            _ => {
                let rows = Rc::new(edit_rows(app, feed_cols, room));
                app.edit_drawn = Some((feed_cols, room, Rc::clone(&rows)));
                rows
            }
        };
        let h = (rows.len() as u16).min(feed.height);
        feed.height -= h;
        for (i, line) in rows.iter().take(h as usize).enumerate() {
            frame.buffer_mut().set_line(feed.x + 1, feed.bottom() + i as u16, line, feed.width.saturating_sub(1));
        }
    }

    // --- the conversation ---------------------------------------------------
    let welcome = if app.state.turns.is_empty() { welcome(app, feed_cols, feed.height as usize) } else { Vec::new() };
    let App { feed: talk, state, local, shown, open, show_thinking, .. } = app;
    let what = What { state, local, shown, open: *open, thinking: *show_thinking };
    talk.draw(frame.buffer_mut(), feed, &what, welcome);

    // --- what is next, and the line above the box ---------------------------------
    for (i, next) in app.queue.iter().take(queued as usize).enumerate() {
        let more = app.queue.len() - i;
        let said = if i + 1 == queued as usize && more > 1 { format!("{} more", more) } else { text::one_line(next) };
        let line = Line::from(vec![Span::styled("↳ ", theme::faint()), Span::styled(fit(&said, feed_cols.saturating_sub(2)), theme::dim())]);
        frame.buffer_mut().set_line(queue_area.x, queue_area.y + i as u16, &line, queue_area.width);
    }
    let line = working(app, work.width as usize);
    frame.buffer_mut().set_line(work.x, work.y, &line, work.width);

    // --- the box ---------------------------------------------------------------
    let edge = if app.state.busy { p().flame } else { p().edge };
    let block = Block::default().borders(Borders::ALL).border_type(BorderType::Rounded).border_style(theme::fg(edge));
    let mut inner = block.inner(box_area);
    block.render(box_area, frame.buffer_mut());
    if tiles > 0 {
        let line = attach::row(&app.attached, inner_cols + 2);
        frame.buffer_mut().set_line(inner.x, inner.y, &line, inner.width);
        inner.y += 1;
        inner.height -= 1;
    }
    let (row, col) = app.input.caret(inner_cols);
    let top = (row + 1).saturating_sub(box_inner as usize);
    // A line for the shell says so, since it goes nowhere near a model.
    let shell = app.input.text.starts_with('!');
    let mark = if top > 0 { "⋮" } else if shell { "$" } else { "❯" };
    frame.buffer_mut().set_string(inner.x, inner.y, mark, if shell { theme::good() } else { theme::flame() });
    if app.input.text.is_empty() {
        let hint = if app.state.pending_edit.is_some() {
            "y, n or a"
        } else if app.state.busy {
            "Queue the next prompt"
        } else if app.testing.is_some() {
            "Ask it something. /keep or /endtest"
        } else {
            "Ask anything"
        };
        frame.buffer_mut().set_string(inner.x + 2, inner.y, fit(hint, inner_cols), theme::faint());
    }
    let chips = app.input.chips();
    for (i, (start, end)) in box_rows.iter().skip(top).take(box_inner as usize).enumerate() {
        let (x, y) = (inner.x + 2, inner.y + i as u16);
        frame.buffer_mut().set_string(x, y, &app.input.text[*start..*end], theme::text());
        // What a chip stands for is not in the box, so it is told apart from
        // the words that are.
        for (from, to) in chips.iter().map(|(from, to)| (*from.max(start), *to.min(end))).filter(|(from, to)| from < to) {
            let (before, wide) = (width(&app.input.text[*start..from]) as u16, width(&app.input.text[from..to]) as u16);
            frame.buffer_mut().set_style(Rect { x: x + before, y, width: wide, height: 1 }.intersection(box_area), theme::lit());
        }
    }
    app.box_at = (Rect { x: inner.x + 2, y: inner.y, width: inner_cols as u16 + 1, height: box_inner }, top);
    if app.overlay.is_none() {
        frame.set_cursor_position((inner.x + 2 + col as u16, inner.y + (row - top) as u16));
    }

    // --- the line under it -------------------------------------------------------
    let line = status_line(app, foot_line.width as usize);
    frame.buffer_mut().set_line(foot_line.x, foot_line.y, &line, foot_line.width);

    slash_menu(frame, app, Rect { x: area.x, y: area.y, width: area.width, height: work.y - area.y });
}

/// The menu, over the bottom of the conversation, in as many rows as there
/// are above the box and no more than ten.
fn slash_menu(frame: &mut Frame, app: &mut App, over: Rect) {
    app.menu.placed.clear();
    if !commands::menu_open(app) {
        return;
    }
    let entries = commands::menu(app).to_vec();
    let shown = entries.len().min(10).min(over.height as usize);
    if shown == 0 {
        return;
    }
    let menu = Rect { x: over.x, y: over.bottom() - shown as u16, width: over.width, height: shown as u16 };
    frame.render_widget(Clear, menu);
    let at = app.menu_at.min(entries.len() - 1);
    let top = (at + 1).saturating_sub(shown);
    let cols = menu.width as usize;
    let names = entries.iter().map(|c| width(&c.name)).max().unwrap_or(10);
    let name_cols = if entries.iter().all(|c| c.what.is_empty()) { cols.saturating_sub(chrome::EDGE + 1) } else { names.min(cols / 2) };
    for (i, choice) in entries.iter().enumerate().skip(top).take(shown) {
        let here = i == at;
        // The end of a path says which file it is.
        let name = if choice.what.is_empty() { fit_left(&choice.name, name_cols) } else { choice.name.clone() };
        let mut spans = vec![chrome::mark(here), Span::styled(text::pad(&name, name_cols), if here { theme::bold(theme::lit()) } else { theme::lit() })];
        if !choice.what.is_empty() {
            spans.push(Span::styled(format!("   {}", choice.what), theme::dim()));
        }
        let y = menu.y + (i - top) as u16;
        let line = text::band(text::fit_spans(spans, cols), cols, if here { p().hover } else { p().raised });
        frame.buffer_mut().set_line(menu.x, y, &line, menu.width);
        app.menu.placed.push((y, i));
    }
    chrome::scrollbar(frame.buffer_mut(), menu, top, entries.len());
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::engine::Msg;
    use crate::pretend;
    use ratatui::backend::TestBackend;
    use ratatui::crossterm::event::{Event, KeyCode, KeyEvent, KeyModifiers, MouseButton, MouseEvent, MouseEventKind};

    /// What is on the screen, row by row, in a window of this size. Whatever
    /// it is, nothing in it moves the terminal's cursor, and nothing two
    /// columns wide hangs over an edge.
    fn drawn(app: &mut App, cols: u16, rows: u16) -> Vec<String> {
        let mut screen = ratatui::Terminal::new(TestBackend::new(cols, rows)).unwrap();
        screen.draw(|frame| draw(frame, app)).unwrap();
        let buf = screen.backend().buffer();
        (0..rows)
            .map(|y| {
                let (mut row, mut x) = (String::new(), 0);
                while x < cols {
                    let symbol = buf[(x, y)].symbol();
                    assert!(!symbol.chars().any(char::is_control), "{symbol:?} at {x}, {y}");
                    let wide = width(symbol).max(1) as u16;
                    assert!(x + wide <= cols, "{symbol:?} hangs over the edge at {x}, {y}");
                    row.push_str(symbol);
                    x += wide;
                }
                row
            })
            .collect()
    }

    fn press(app: &mut App, code: KeyCode, modifiers: KeyModifiers) {
        app.handle(Msg::Term(Event::Key(KeyEvent::new(code, modifiers))));
        pretend::settle(app);
    }

    /// Esc is the way back out of anything, in no more steps than somebody
    /// would think to take.
    fn back_out(app: &mut App, from: &str) {
        for _ in 0..8 {
            if matches!(app.screen, Screen::Chat) && app.overlay.is_none() {
                return;
            }
            // The one thing it asks about before it lets go of it.
            if matches!(&app.overlay, Some(overlay::Overlay::Picker(p)) if p.title == "It is not saved") {
                press(app, KeyCode::End, KeyModifiers::NONE);
                press(app, KeyCode::Enter, KeyModifiers::NONE);
            }
            press(app, KeyCode::Esc, KeyModifiers::NONE);
        }
        panic!("Esc does not lead out of {from}: {:#?}", drawn(app, 110, 32));
    }

    #[test]
    fn every_page_is_drawn_in_any_window() {
        for command in commands::COMMANDS {
            let mut app = pretend::app();
            commands::run(&mut app, command.name);
            pretend::settle(&mut app);
            let page = !matches!(app.screen, Screen::Chat);
            for (cols, rows) in [(1, 1), (20, 8), (33, 9), (60, 15), (84, 24), (110, 32), (230, 70)] {
                let shown = drawn(&mut app, cols, rows);
                if page && cols >= 60 {
                    assert!(shown[0].trim_start().starts_with(char::is_uppercase), "/{} at {cols}: {:?}", command.name, shown[0]);
                    assert!(shown[rows as usize - 1].contains("esc "), "/{} at {cols}: {:?}", command.name, shown[rows as usize - 1]);
                }
            }
            back_out(&mut app, command.name);
        }
    }

    #[test]
    fn a_chat_that_is_not_among_the_latest_is_looked_for_in_the_history() {
        for (command, said) in [("resume", "Not lately, try /history"), ("history", "Nothing")] {
            let mut app = pretend::app();
            commands::run(&mut app, command);
            pretend::settle(&mut app);
            press(&mut app, KeyCode::Char('q'), KeyModifiers::NONE);
            press(&mut app, KeyCode::Char('q'), KeyModifiers::NONE);
            let shown = drawn(&mut app, 100, 30);
            assert!(shown.iter().any(|row| row.contains(said)), "/{command}: {shown:#?}");
        }
    }

    /// Whatever is pressed, clicked, pasted or pushed, in whatever order, it
    /// is drawn and there is a way back. CRUCIBLE_MONKEY is how many steps to
    /// take when more than these are wanted, and CRUCIBLE_SEED which ones.
    #[test]
    fn nothing_that_is_done_to_it_breaks_it() {
        let asked = |name: &str| std::env::var(name).ok().and_then(|x| x.parse::<u64>().ok());
        let mut seed = asked("CRUCIBLE_SEED").unwrap_or(20_261_222);
        let mut dice = move |sides: usize| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            (seed % sides as u64) as usize
        };
        const KEYS: &[KeyCode] = &[
            KeyCode::Up, KeyCode::Down, KeyCode::Down, KeyCode::Down, KeyCode::Left, KeyCode::Right, KeyCode::Enter, KeyCode::Enter, KeyCode::Enter, KeyCode::Esc,
            KeyCode::Tab, KeyCode::Tab, KeyCode::BackTab, KeyCode::Home, KeyCode::End, KeyCode::PageUp, KeyCode::PageDown, KeyCode::Backspace, KeyCode::Delete,
        ];
        const TYPED: &str = "abcdefghijklmnopqrstuvwxyzNRGYS/:?@!#. 0159潮🌊é";
        let mut app = pretend::app();
        let (mut cols, mut rows) = (110, 32);
        let mut lately = std::collections::VecDeque::new();
        for step in 0..asked("CRUCIBLE_MONKEY").unwrap_or(1500) {
            let did = match dice(100) {
                0..=44 => {
                    let key = KEYS[dice(KEYS.len())];
                    press(&mut app, key, KeyModifiers::NONE);
                    format!("{key:?}")
                }
                45..=66 => {
                    let key = TYPED.chars().nth(dice(TYPED.chars().count())).unwrap();
                    press(&mut app, KeyCode::Char(key), KeyModifiers::NONE);
                    format!("{key:?}")
                }
                67..=74 => {
                    // Not C or D, which are how it is left.
                    let key = "abefghjklnoprstuvwxyz".chars().nth(dice(21)).unwrap();
                    press(&mut app, KeyCode::Char(key), KeyModifiers::CONTROL);
                    format!("ctrl+{key}")
                }
                75..=84 => {
                    let (x, y) = (dice(cols as usize) as u16, dice(rows as usize) as u16);
                    let kind = [MouseEventKind::ScrollDown, MouseEventKind::ScrollUp, MouseEventKind::Down(MouseButton::Left), MouseEventKind::Drag(MouseButton::Left)][dice(4)];
                    let mouse = |kind| Msg::Term(Event::Mouse(MouseEvent { kind, column: x, row: y, modifiers: KeyModifiers::NONE }));
                    app.handle(mouse(kind));
                    if matches!(kind, MouseEventKind::Down(_)) {
                        app.handle(mouse(MouseEventKind::Up(MouseButton::Left)));
                    }
                    pretend::settle(&mut app);
                    format!("{kind:?} at {x}, {y}")
                }
                85..=88 => {
                    let words = ["潮汐\n\tand\u{1b}[31m more", "/nowhere/x.png", ""][dice(3)];
                    app.handle(Msg::Term(Event::Paste(words.into())));
                    pretend::settle(&mut app);
                    format!("paste {words:?}")
                }
                89..=91 => {
                    (cols, rows) = ([1, 20, 41, 60, 83, 84, 110, 200][dice(8)], [1, 8, 9, 15, 24, 32, 60][dice(7)]);
                    format!("{cols}x{rows}")
                }
                92..=94 => {
                    let at = dice(9);
                    let mut said = pretend::state(at);
                    // One in three with something missing or odd in it.
                    let odd = if dice(3) == 0 { said.as_object().unwrap().keys().nth(dice(28)).cloned() } else { None };
                    if let Some(key) = &odd {
                        said[key] = [serde_json::Value::Null, serde_json::json!("words"), serde_json::json!([{}, 7]), serde_json::json!(-1), serde_json::json!({})][dice(5)].clone();
                    }
                    app.handle(Msg::Push(0, said));
                    pretend::settle(&mut app);
                    format!("push {at} {odd:?}")
                }
                95 => {
                    app.handle(Msg::Tick);
                    "tick".into()
                }
                // A command is typed in the chat, and nowhere else.
                _ => {
                    if !matches!(app.screen, Screen::Chat) || app.overlay.is_some() {
                        app.overlay = None;
                        app.back_to_chat();
                    }
                    let name = commands::COMMANDS[dice(commands::COMMANDS.len())].name;
                    commands::run(&mut app, name);
                    pretend::settle(&mut app);
                    format!("/{name}")
                }
            };
            lately.push_back(did);
            if lately.len() > 30 {
                lately.pop_front();
            }
            // Leaving, and what needs the terminal to itself, are the main
            // loop's to do.
            app.quitting = false;
            app.external = None;
            let ok = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                // An engine that fails, or is of another version than this.
                if step % 9 == 0 {
                    app.engine.asked.clear();
                    let name = commands::COMMANDS[dice(commands::COMMANDS.len())].name;
                    if matches!(app.screen, Screen::Chat) && app.overlay.is_none() {
                        commands::run(&mut app, name);
                    }
                    pretend::settle_with(&mut app, |method, params| match dice(8) {
                        0 => Err("潮汐 is not there".into()),
                        1 => Ok(serde_json::Value::Null),
                        2 => Ok(serde_json::json!([1, "潮汐", {}])),
                        3 => Ok(serde_json::json!("words")),
                        _ => pretend::answer(method, params),
                    });
                    (app.quitting, app.external) = (false, None);
                }
                drawn(&mut app, cols, rows);
                if step % 60 == 59 {
                    back_out(&mut app, "here");
                }
            }));
            assert!(ok.is_ok(), "step {step}, {cols}x{rows}, after {lately:?}");
        }
    }
}
