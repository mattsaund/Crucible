// SPDX-License-Identifier: MIT
//! Bench: how good a model is, measured the same way everywhere. The public
//! board and this machine's own results in one table, any three of them
//! beside each other, and running more. See ui/bench.js, whose arithmetic
//! this is.

use crate::app::{App, Screen};
use crate::chrome;
use crate::form::{stepped, Did, Form, Row};
use crate::list::List;
use crate::models;
use crate::overlay::Item;
use crate::screens::{open_outside, Page};
use crate::state::{b, list as items_of, n, s};
use crate::text::{self, bytes, clock, count, fit, line_width, pad, pad_left};
use crate::theme;
use crate::view::{self, View};
use ratatui::crossterm::event::{KeyCode, KeyEvent, KeyModifiers};
use ratatui::layout::Rect;
use ratatui::style::{Color, Style};
use ratatui::symbols::Marker;
use ratatui::text::{Line, Span};
use ratatui::widgets::canvas::{Canvas, Line as Stroke};
use ratatui::widgets::Widget;
use ratatui::Frame;
use serde_json::{json, Value};
use std::collections::{HashMap, HashSet};

/// Each benchmark: its id, its name, the skill it is of, and how many
/// questions there are in all of it.
const SUITE: [(&str, &str, &str, usize); 9] = [
    ("mmlu_pro", "MMLU-Pro", "knowledge", 12032),
    ("arc", "ARC-Challenge", "reasoning", 1172),
    ("gsm8k", "GSM8K", "math", 1319),
    ("math500", "MATH-500", "math", 500),
    ("humaneval", "HumanEval", "code", 164),
    ("mbpp", "MBPP", "code", 257),
    ("ifeval", "IFEval", "instructions", 541),
    ("hellaswag", "HellaSwag", "commonsense", 10042),
    ("truthfulqa", "TruthfulQA", "truthfulness", 817),
];
const SKILLS: [(&str, &str); 7] = [
    ("knowledge", "Knowledge"),
    ("reasoning", "Reasoning"),
    ("math", "Math"),
    ("code", "Code"),
    ("instructions", "Instructions"),
    ("commonsense", "Commonsense"),
    ("truthfulness", "Truthfulness"),
];
/// How many of each benchmark a size asks, or 0 for all of them.
const SIZES: [(&str, &str, usize); 3] = [("quick", "Quick, 50 of each", 50), ("standard", "Standard, 200 of each", 200), ("full", "Full, every one", 0)];
const EFFORTS: [(&str, &str); 4] = [("", "Default"), ("low", "Low"), ("medium", "Medium"), ("high", "High")];

/// The app's three, told apart by eyes that do not see every color. A result
/// keeps its own for as long as it is compared.
const COLORS: [Color; 3] = [Color::Rgb(0x39, 0x87, 0xe5), Color::Rgb(0xd5, 0x51, 0x81), Color::Rgb(0x2c, 0x9c, 0x2c)];

const TABS: [&str; 4] = ["Results", "Compare", "Yours", "Run"];
const RESULTS: usize = 0;
const COMPARE: usize = 1;
const YOURS: usize = 2;
const RUN: usize = 3;

type Skills = [Option<f64>; SKILLS.len()];

/// A result, wherever it is from, as something to put beside another.
#[derive(Clone, Default, Debug)]
struct Entry {
    key: String,
    value: Value,
    mine: bool,
    label: String,
    skills: Skills,
    overall: Option<f64>,
    /// An overall of fewer than every skill is not the same measure.
    partial: bool,
}

struct Compared {
    color: usize,
    entry: Entry,
}

/// What is over the tabs: a result in full, or what posting one would send.
enum Open {
    Result(Box<Entry>, Form),
    Posting { id: String, got: Option<Value>, sending: bool, view: View, drawn: usize },
}

#[derive(Default)]
pub struct Bench {
    tab: usize,
    open: Vec<Open>,
    results: Option<Vec<Entry>>,
    board: Option<Value>,
    /// The board and this machine's own, in the board's order, and which of
    /// them the search leaves.
    all: Vec<Entry>,
    shown: Vec<usize>,
    query: String,
    typing: bool,
    lists: [List; 2],
    compare: Vec<Compared>,
    compare_form: Form,
    /// The board's best were put beside each other, once.
    seeded: bool,
    form: Form,
    picked: HashSet<String>,
    off: HashSet<String>,
    size: String,
    effort: String,
    /// A model made here and its base, being run against each other.
    versus: Vec<String>,
    was_running: bool,
    /// Told to stop, which waits for the pass that is being read.
    stopping: bool,
}

impl Bench {
    pub fn new() -> Bench {
        Bench { size: "quick".into(), ..Default::default() }
    }

    /// On the run of these files against each other, which has been started.
    pub fn versus(files: Vec<String>) -> Bench {
        Bench { tab: RUN, picked: files.iter().cloned().collect(), versus: files, was_running: true, ..Bench::new() }
    }

    /// Opened again: at the tabs, and at the run when there is one.
    pub fn reopened(&mut self, running: bool) {
        self.open.clear();
        self.typing = false;
        if running {
            self.tab = RUN;
        }
    }

    /// The table again, from what is known now.
    fn arrange(&mut self) {
        let board: Vec<Entry> = self.board.iter().flat_map(|v| items_of(v, "entries")).filter(|e| e.is_object()).map(|e| entry(e, false)).collect();
        let posted: HashSet<String> = board.iter().map(|e| run_of(&e.value)).collect();
        let mine = self.results.iter().flatten().filter(|e| has_scores(&e.value) && !posted.contains(&run_of(&e.value))).cloned();
        self.all = board.into_iter().chain(mine).collect();
        self.all.sort_by(|a, b| a.partial.cmp(&b.partial).then(b.overall.unwrap_or(-1.0).total_cmp(&a.overall.unwrap_or(-1.0))));
        self.narrow();
        if !self.seeded && self.all.iter().any(|e| !e.mine) {
            self.seeded = true;
            if self.compare.is_empty() {
                for best in best_of(&self.all).into_iter().take(COLORS.len()) {
                    self.put_beside(best);
                }
            }
        }
    }

    fn narrow(&mut self) {
        let wanted: Vec<String> = self.query.to_lowercase().split_whitespace().map(str::to_string).collect();
        self.shown = (0..self.all.len()).filter(|i| { let said = sought(&self.all[*i]); wanted.iter().all(|w| said.contains(w)) }).collect();
    }

    /// Three at most: a fourth takes the place of the oldest, and nobody
    /// else's color changes. One that is there already is taken off.
    fn put_beside(&mut self, entry: Entry) -> bool {
        if let Some(i) = self.compare.iter().position(|c| c.entry.key == entry.key) {
            self.compare.remove(i);
            return false;
        }
        if self.compare.len() == COLORS.len() {
            self.compare.remove(0);
        }
        let color = (0..COLORS.len()).find(|c| !self.compare.iter().any(|x| x.color == *c)).unwrap_or(0);
        self.compare.push(Compared { color, entry });
        true
    }

    fn color_of(&self, key: &str) -> Option<Color> {
        self.compare.iter().find(|c| c.entry.key == key).map(|c| COLORS[c.color])
    }

    /// The result the keys are on, in either table.
    fn here(&self) -> Option<&Entry> {
        match self.tab {
            RESULTS => self.shown.get(self.lists[0].at).map(|i| &self.all[*i]),
            YOURS => self.results.as_ref()?.get(self.lists[1].at),
            _ => None,
        }
    }
}

fn page(app: &mut App) -> Option<&mut Bench> {
    match &mut app.screen {
        Screen::Page(Page::Bench(x)) => Some(x),
        _ => None,
    }
}

// --- the arithmetic, the board's own ----------------------------------------------

fn has_scores(e: &Value) -> bool {
    e.get("benchmarks").and_then(Value::as_object).is_some_and(|x| !x.is_empty())
}

/// Each skill the mean of its benchmarks' scores, from the counts.
fn skills_of(e: &Value) -> Skills {
    let said = e.get("skills").and_then(Value::as_object).filter(|x| !x.is_empty());
    SKILLS.map(|(id, _)| {
        if let Some(said) = said {
            return said.get(id).and_then(Value::as_f64);
        }
        let scores: Vec<f64> = SUITE
            .iter()
            .filter(|(_, _, skill, _)| *skill == id)
            .filter_map(|(bench, ..)| e.get("benchmarks")?.get(bench))
            .filter(|c| n(c, "n") > 0.0)
            .map(|c| n(c, "correct") / n(c, "n"))
            .collect();
        (!scores.is_empty()).then(|| scores.iter().sum::<f64>() / scores.len() as f64)
    })
}

fn entry(value: &Value, mine: bool) -> Entry {
    let skills = skills_of(value);
    let known: Vec<f64> = skills.iter().flatten().copied().collect();
    let overall = value.get("overall").and_then(Value::as_f64).or_else(|| (!known.is_empty()).then(|| known.iter().sum::<f64>() / known.len() as f64));
    let model = value.get("model").unwrap_or(&Value::Null);
    let file = s(model, "file");
    let stem = file.strip_suffix(".gguf").or_else(|| file.strip_suffix(".GGUF")).unwrap_or(&file).to_string();
    let name = [stem, s(model, "name"), s(value, "name")].into_iter().find(|x| !x.is_empty()).unwrap_or_else(|| "a model".into());
    let quant = s(model, "quant");
    let label = if quant.is_empty() || name.to_lowercase().contains(&quant.to_lowercase()) { name } else { format!("{name} {quant}") };
    let id = value.get("id").map(|id| id.as_str().map_or_else(|| id.to_string(), str::to_string)).unwrap_or_default();
    Entry {
        key: if mine { id } else { format!("board-{id}") },
        value: value.clone(),
        mine,
        label: text::one_line(&label),
        skills,
        overall,
        partial: known.len() < SKILLS.len(),
    }
}

/// One run, whoever holds it: the file, the size and every count. A result
/// kept here that is on the board already is the board's row and not another.
fn run_of(e: &Value) -> String {
    let mut out = format!("{} {}", e.get("model").map(|m| s(m, "sha256")).unwrap_or_default(), s(e, "size"));
    for (id, ..) in SUITE {
        match e.get("benchmarks").and_then(|x| x.get(id)) {
            Some(c) => out.push_str(&format!(" {}/{}", n(c, "correct"), n(c, "n"))),
            None => out.push_str(" -"),
        }
    }
    out
}

/// Its repository on Hugging Face, when it is one to look for there.
fn repo_of(e: &Value) -> String {
    let repo = e.get("model").map(|m| s(m, "repo")).unwrap_or_default();
    let plain = |part: &str| part.starts_with(|c: char| c.is_ascii_alphanumeric()) && part.chars().all(|c| c.is_ascii_alphanumeric() || "._-".contains(c));
    let whole = repo.split_once('/').is_some_and(|(owner, name)| plain(owner) && plain(name));
    if whole { repo } else { String::new() }
}

/// The best models on the board, each once, best first. A model's overall is
/// that of its widest run of every skill: fifty questions say less than all.
fn best_of(all: &[Entry]) -> Vec<Entry> {
    let asked = |e: &Entry| SIZES.iter().position(|(id, ..)| *id == s(&e.value, "size"));
    let mut best: HashMap<String, Entry> = HashMap::new();
    for e in all.iter().filter(|e| !e.mine && !e.partial && e.overall.is_some()) {
        let model = e.value.get("model").unwrap_or(&Value::Null);
        let repo = repo_of(&e.value);
        if repo.is_empty() || s(model, "file").is_empty() {
            continue;
        }
        let sha = s(model, "sha256");
        let key = if sha.is_empty() { format!("{repo}/{}", s(model, "file")) } else { sha };
        let wins = best.get(&key).is_none_or(|had| asked(e) > asked(had) || (asked(e) == asked(had) && e.overall > had.overall));
        if wins {
            best.insert(key, e.clone());
        }
    }
    let mut out: Vec<Entry> = best.into_values().collect();
    out.sort_by(|a, b| b.overall.unwrap_or(0.0).total_cmp(&a.overall.unwrap_or(0.0)).then(a.label.cmp(&b.label)));
    out
}

/// What a search looks through: the model's names, who posted it, the
/// machine and the size. "you" finds this machine's own.
fn sought(e: &Entry) -> String {
    let of = |key: &str, field: &str| e.value.get(key).map(|x| s(x, field)).unwrap_or_default();
    [
        e.label.clone(),
        of("model", "repo"),
        of("model", "file"),
        of("model", "quant"),
        of("model", "arch"),
        of("posted", "user"),
        of("hardware", "backend"),
        s(&e.value, "size"),
        if e.mine { "you".into() } else { String::new() },
    ]
    .join(" ")
    .to_lowercase()
}

fn pct(v: Option<f64>) -> String {
    v.map_or(String::new(), |v| format!("{:.1}", v * 100.0))
}

fn tok_s(e: &Value) -> String {
    let speed = e.get("speed").map_or(0.0, |x| n(x, "gen_tps"));
    if speed > 0.0 { format!("{speed} tok/s") } else { String::new() }
}

/// How many questions a run of this size asks one model.
fn asked(size: &str, off: &HashSet<String>) -> usize {
    let per = SIZES.iter().find(|(id, ..)| *id == size).map_or(50, |(_, _, n)| *n);
    SUITE.iter().filter(|(id, ..)| !off.contains(*id)).map(|(.., all)| if per > 0 { per.min(*all) } else { *all }).sum()
}

// --- what is fetched --------------------------------------------------------------

pub fn entering(app: &mut App) {
    app.fetch("models");
    load_results(app);
    load_board(app, false);
}

fn load_results(app: &mut App) {
    app.call("bench.results", json!({}), |app, result| {
        let failed = result.as_ref().err().cloned();
        let ended = app.state.bench.clone();
        let Some(x) = page(app) else { return };
        x.results = Some(result.map(|r| items_of(&r, "results").iter().map(|e| entry(e, true)).collect()).unwrap_or_default());
        x.arrange();
        let running = ended.as_ref().is_some_and(|l| b(l, "running"));
        if !running && !x.versus.is_empty() {
            let versus = std::mem::take(&mut x.versus);
            // Those with a benchmark finished, the made one first. A run
            // stopped before any was leaves the comparison alone.
            let ids: Vec<String> = items_of(ended.as_ref().unwrap_or(&Value::Null), "models").iter().filter(|m| versus.contains(&s(m, "path"))).map(|m| s(m, "result")).collect();
            let made: Vec<Entry> = ids.iter().filter_map(|id| x.results.iter().flatten().find(|e| e.key == *id && has_scores(&e.value))).cloned().collect();
            if !made.is_empty() {
                x.compare.clear();
                for one in made {
                    x.put_beside(one);
                }
                x.tab = COMPARE;
            }
        }
        if let Some(error) = failed {
            app.fail(&error);
        }
    });
}

fn load_board(app: &mut App, refresh: bool) {
    app.call("bench.board", json!({"refresh": refresh}), |app, result| {
        let Some(x) = page(app) else { return };
        x.board = Some(result.unwrap_or_else(|_| json!({"entries": [], "offline": true})));
        x.arrange();
    });
}

/// A run that has just ended leaves a result: the list is read again.
pub fn on_push(app: &mut App) {
    let running = app.state.bench.as_ref().is_some_and(|l| b(l, "running"));
    let Some(x) = page(app) else { return };
    let ended = x.was_running && !running;
    x.was_running = running;
    x.stopping &= running;
    if ended {
        load_results(app);
    }
}

// --- doing things -----------------------------------------------------------------

fn models_here(app: &App) -> Vec<Value> {
    let all = app.data.get("models").map_or(&[][..], |m| items_of(m, "models"));
    all.iter().filter(|m| crate::pages::is_gguf(m) && !s(m, "name").to_lowercase().contains("mmproj")).cloned().collect()
}

fn leaf(path: &str) -> &str {
    path.rsplit(['/', '\\']).next().unwrap_or(path)
}

/// Whether the file a result is of is on this machine already.
fn is_here(app: &App, e: &Value) -> bool {
    let model = e.get("model").unwrap_or(&Value::Null);
    let file = s(model, "file");
    !file.is_empty() && app.data.get("models").map_or(&[][..], |m| items_of(m, "models")).iter().any(|m| leaf(&s(m, "name")) == file && n(m, "bytes") == n(model, "bytes"))
}

/// Start a run of these files at this size.
pub fn start(app: &mut App, files: &[(String, String)], size: &str, effort: &str, off: &HashSet<String>, then: impl FnOnce(&mut App) + 'static) {
    let models: Vec<Value> = files.iter().map(|(path, name)| json!({"path": path, "name": leaf(name)})).collect();
    let benchmarks: Vec<&str> = SUITE.iter().map(|(id, ..)| *id).filter(|id| !off.contains(*id)).collect();
    app.call("bench.start", json!({"models": models, "size": size, "effort": effort, "benchmarks": benchmarks}), |app, result| match result {
        Ok(_) => then(app),
        Err(error) => app.fail(&error),
    });
}

fn open_result(app: &mut App, entry: Entry) {
    if !entry.mine {
        if let Some(x) = page(app) {
            x.open.push(Open::Result(Box::new(entry), Form::default()));
        }
        return;
    }
    // The list has no answers in it. The one result has.
    app.call("bench.result", json!({"id": entry.key}), |app, result| match result {
        Ok(whole) => {
            if let Some(x) = page(app) {
                x.open.push(Open::Result(Box::new(self::entry(&whole, true)), Form::default()));
            }
        }
        Err(error) => app.fail(&error),
    });
}

fn compare(app: &mut App, entry: Entry) {
    let Some(x) = page(app) else { return };
    let on = x.put_beside(entry);
    let many = x.compare.len();
    app.say(&if on { format!("{many} of {} to compare", COLORS.len()) } else { "Taken off".to_string() });
}

fn get(app: &mut App, entry: &Entry) {
    let repo = repo_of(&entry.value);
    if repo.is_empty() {
        return app.fail("Not on Hugging Face");
    }
    let file = entry.value.get("model").map(|m| s(m, "file")).unwrap_or_default();
    models::show(app, &repo, &repo, &file);
}

fn delete(app: &mut App, entry: &Entry) {
    let id = entry.key.clone();
    app.ask("Delete this result?", &[&entry.label, "Posted copies stay."], "Delete", "Keep", move |app, yes| {
        if !yes {
            return;
        }
        app.call("bench.delete", json!({"id": id}), move |app, result| {
            if let Err(error) = result {
                return app.fail(&error);
            }
            if let Some(x) = page(app) {
                x.compare.retain(|c| c.entry.key != id);
                x.open.clear();
            }
            load_results(app);
        });
    });
}

/// What posting it would send, to be read before it is sent.
fn posting(app: &mut App, entry: &Entry) {
    if !s(&entry.value, "made").is_empty() {
        return app.fail("Made here, and the board takes only what is on Hugging Face");
    }
    if !has_scores(&entry.value) {
        return app.fail("Nothing finished to post");
    }
    let id = entry.key.clone();
    let Some(x) = page(app) else { return };
    x.open.push(Open::Posting { id: id.clone(), got: None, sending: false, view: View::default(), drawn: 0 });
    app.call("bench.posting", json!({"id": id}), move |app, result| {
        let reply = match result {
            Ok(reply) => reply,
            Err(error) => {
                if let Some(x) = page(app) {
                    x.open.pop();
                }
                return app.fail(&error);
            }
        };
        if let Some(Open::Posting { id: showing, got, drawn, .. }) = page(app).and_then(|x| x.open.last_mut()) {
            if *showing == id {
                *got = Some(reply);
                *drawn = 0;
            }
        }
    });
}

fn post(app: &mut App) {
    let Some(Open::Posting { id, got: Some(got), sending, .. }) = page(app).and_then(|x| x.open.last_mut()) else { return };
    if *sending || !b(got, "public") {
        return;
    }
    *sending = true;
    let id = id.clone();
    app.call("bench.post", json!({"id": id}), |app, result| {
        if let Some(Open::Posting { sending, .. }) = page(app).and_then(|x| x.open.last_mut()) {
            *sending = false;
        }
        let done = match result {
            Ok(done) => done,
            Err(error) => return app.fail(&error),
        };
        if let Some(x) = page(app) {
            x.open.pop();
        }
        if b(&done, "posted") {
            app.say(&format!("Posted: {}", s(&done, "url")));
            return load_board(app, true);
        }
        // The engine opened GitHub's page itself, unless it could not.
        app.say("Opened in your browser, to post there");
        if !b(&done, "opened") {
            if let Err(error) = open_outside(&s(&done, "url")) {
                app.fail(&error);
            }
        }
    });
}

// --- a result in full -------------------------------------------------------------

/// What the checker read from a wrong answer, said shortly.
fn read_of(id: &str, item: &Value) -> String {
    match item.get("read") {
        Some(Value::Array(read)) if id == "ifeval" => format!("{} of {} followed", read.iter().filter(|x| **x == true || n(&json!({"x": x}), "x") > 0.0).count(), read.len()),
        _ if id == "humaneval" || id == "mbpp" => "failed".into(),
        None | Some(Value::Null) => "no answer".into(),
        Some(Value::String(x)) if x.is_empty() => "no answer".into(),
        Some(Value::String(x)) => format!("read {x}"),
        Some(Value::Array(x)) => format!("read {}", x.iter().map(|v| v.as_str().map_or_else(|| v.to_string(), str::to_string)).collect::<Vec<_>>().join(", ")),
        Some(x) => format!("read {x}"),
    }
}

fn wrong(e: &Value, id: &str) -> Vec<Value> {
    e.get("items").map_or(&[][..], |x| items_of(x, id)).iter().filter(|x| !b(x, "ok")).take(20).cloned().collect()
}

/// The answers that were wrong, to read.
fn read_wrong(app: &mut App, e: &Value, id: &str, name: &str) {
    let items = wrong(e, id);
    if items.is_empty() {
        return app.say("No wrong answers kept");
    }
    let id = id.to_string();
    app.read(&format!("{name}, wrong answers"), move |cols| {
        let cols = cols.clamp(24, 110) - 6;
        let mut rows = Vec::new();
        for item in &items {
            let how = if b(item, "looped") { ", looped" } else if b(item, "limit") { ", hit the limit" } else { "" };
            rows.push(Line::from(Span::styled(format!("{}#{}  {}{how}", " ".repeat(chrome::EDGE), n(item, "i") as i64, read_of(&id, item)), theme::bold(theme::lit()))));
            if ["humaneval", "mbpp"].contains(&id.as_str()) && !s(item, "read").is_empty() {
                rows.extend(view::words(&s(item, "read"), cols));
            }
            // Only the end of a long one is kept. See item in bench.py.
            let answer = s(item, "answer");
            let cut = if answer.chars().count() >= 800 { "..." } else { "" };
            rows.extend(view::words(&format!("{cut}{answer}"), cols));
            rows.push(Line::default());
        }
        rows
    });
}

fn colored_bar(share: Option<f64>, cells: usize, color: Color) -> Vec<Span<'static>> {
    let filled = (share.unwrap_or(0.0).clamp(0.0, 1.0) * cells as f64).round() as usize;
    vec![Span::styled("━".repeat(filled), Style::default().fg(color)), Span::styled("━".repeat(cells - filled), theme::fg(theme::p().edge))]
}

/// Every skill of these results, one bar for each under the other, the best
/// number of each skill standing out once there is something to beat.
fn skill_bars(of: &[(Color, &Entry)], cols: usize) -> Vec<Line<'static>> {
    let cells = cols.saturating_sub(15 + 8).clamp(8, 48);
    let mut rows = Vec::new();
    for (i, (_, name)) in SKILLS.iter().enumerate() {
        let best = of.iter().filter_map(|(_, e)| e.skills[i]).fold(-1.0, f64::max);
        for (nth, (color, e)) in of.iter().enumerate() {
            let value = e.skills[i];
            let mut spans = vec![Span::styled(pad(if nth == 0 { name } else { "" }, 15), theme::dim())];
            spans.extend(colored_bar(value, cells, *color));
            let style = if of.len() > 1 && value == Some(best) { theme::bold(theme::text()) } else { theme::dim() };
            spans.push(Span::styled(format!("  {}", pad_left(&pct(value), 5)), style));
            rows.push(Line::from(spans));
        }
        if of.len() > 1 && i + 1 < SKILLS.len() {
            rows.push(Line::default());
        }
    }
    rows
}

/// The app's spider chart, in dots: a ring at each quarter, and an outline
/// for each result.
fn radar(frame: &mut Frame, area: Rect, of: &[(Color, &Entry)]) {
    let at = |i: usize, v: f64| {
        let angle = std::f64::consts::FRAC_PI_2 - i as f64 * std::f64::consts::TAU / SKILLS.len() as f64;
        (angle.cos() * v, angle.sin() * v)
    };
    // A cell is about twice as tall as it is wide, and the names need room
    // beside it.
    let tall = 2.5;
    let wide = tall * f64::from(area.width) / (2.0 * f64::from(area.height));
    let ring = |v: f64| (0..SKILLS.len()).map(move |i| (at(i, v), at((i + 1) % SKILLS.len(), v)));
    Canvas::default()
        .marker(Marker::Braille)
        .x_bounds([-wide / 2.0, wide / 2.0])
        .y_bounds([-tall / 2.0, tall / 2.0])
        .paint(|ctx| {
            let edge = theme::p().edge;
            for v in [0.25, 0.5, 0.75, 1.0] {
                for ((x1, y1), (x2, y2)) in ring(v) {
                    ctx.draw(&Stroke { x1, y1, x2, y2, color: edge });
                }
            }
            for i in 0..SKILLS.len() {
                let (x2, y2) = at(i, 1.0);
                ctx.draw(&Stroke { x1: 0.0, y1: 0.0, x2, y2, color: edge });
            }
            ctx.layer();
            for (color, e) in of {
                let points: Vec<(f64, f64)> = e.skills.iter().enumerate().filter_map(|(i, v)| v.map(|v| at(i, v))).collect();
                for (i, (x1, y1)) in points.iter().enumerate() {
                    let (x2, y2) = points[(i + 1) % points.len()];
                    ctx.draw(&Stroke { x1: *x1, y1: *y1, x2, y2, color: *color });
                }
            }
            ctx.layer();
            let cell = wide / f64::from(area.width);
            for (i, (_, name)) in SKILLS.iter().enumerate() {
                let (x, y) = at(i, 1.12);
                let half = name.len() as f64 * cell;
                let x = if x.abs() < 0.05 { x - half / 2.0 } else if x < 0.0 { x - half } else { x };
                ctx.print(x, y, Line::from(Span::styled(*name, theme::dim())));
            }
        })
        .render(area, frame.buffer_mut());
}

fn said_of(e: &Entry) -> String {
    let v = &e.value;
    let by = if e.mine { "you".to_string() } else { v.get("posted").map(|p| s(p, "user")).unwrap_or_default() };
    let how = if b(v, "stopped") { "stopped" } else if e.partial { "partial" } else { "" };
    [s(v, "size"), s(v, "date"), by, s(v, "made"), how.to_string()].into_iter().filter(|x| !x.is_empty()).collect::<Vec<_>>().join(", ")
}

/// The page of one result: what the app's has, in one column.
fn result_rows(e: &Entry, cols: usize) -> Vec<Row> {
    // The chart is beside it, where there is room for one.
    let cols = if has_radar(cols) { cols - RADAR as usize } else { cols };
    let v = &e.value;
    let model = v.get("model").unwrap_or(&Value::Null);
    let mut rows = vec![Row::note(&said_of(e))];
    let params = n(model, "params") / 1e9;
    let facts = [
        ("Repository", if e.mine { String::new() } else { repo_of(v) }),
        ("File", s(model, "file")),
        ("Quantization", s(model, "quant")),
        ("Architecture", s(model, "arch")),
        ("Parameters", models::params_label(params)),
    ];
    rows.extend(facts.iter().filter(|(_, x)| !x.is_empty()).map(|(label, x)| Row::fact(label, x)));
    rows.push(Row::head("SKILLS"));
    rows.push(Row::lines(skill_bars(&[(COLORS[0], e)], cols.saturating_sub(chrome::EDGE + 1))));
    rows.push(Row::head("BENCHMARKS"));
    for (id, name, ..) in SUITE {
        let counts = v.get("benchmarks").and_then(|x| x.get(id));
        let items = v.get("items").map_or(&[][..], |x| items_of(x, id));
        let failed = v.get("errors").map(|x| s(x, id)).unwrap_or_default();
        if counts.is_none() && items.is_empty() {
            if !failed.is_empty() {
                rows.push(Row::told(name, &failed, theme::bad()));
            }
            continue;
        }
        let of = counts.map_or(items.len() as f64, |c| n(c, "n"));
        let right = counts.map_or_else(|| items.iter().filter(|x| b(x, "ok")).count() as f64, |c| n(c, "correct"));
        let share = if of > 0.0 { right / of } else { 0.0 };
        // What a score from so few questions can and cannot say.
        let margin = if of > 0.0 { 1.96 * (share * (1.0 - share) / of).sqrt() } else { 0.0 };
        let cut = v.get("cut_off").map_or(0.0, |x| n(x, id));
        let mut said = format!("{right} of {of}");
        if counts.is_none() {
            said.push_str(", stopped");
        }
        if cut > 0.0 {
            said.push_str(&format!(", {cut} cut off"));
        }
        let missed = wrong(v, id).len();
        let spans = vec![
            Span::styled(pad(name, 15), theme::dim()),
            Span::styled(pad_left(&pct(Some(share)), 5), theme::text()),
            Span::styled(format!("  ±{}", pad(&pct(Some(margin)), 6)), theme::faint()),
            Span::styled(said, theme::dim()),
        ];
        rows.push(if missed > 0 { Row::line(&format!("wrong:{id}\n{name}"), spans, "").enter("read what it got wrong") } else { Row::lines(vec![Line::from(spans)]) });
    }
    rows.push(Row::head("SETUP"));
    let part = |key: &str| v.get(key).filter(|x| x.is_object()).cloned().unwrap_or(Value::Null);
    let (hardware, settings, speed) = (part("hardware"), part("settings"), part("speed"));
    let some = |x: f64, said: String| if x > 0.0 { said } else { String::new() };
    let cards = items_of(&hardware, "gpus").iter().filter_map(Value::as_str).collect::<Vec<_>>().join(", ");
    let known = |of: &Value, key: &str, unit: &str| of.get(key).and_then(Value::as_f64).map_or(String::new(), |x| format!("{x}{unit}"));
    let facts = [
        ("Backend", s(&hardware, "backend")),
        ("GPUs", if cards.is_empty() { known(&hardware, "gpu_count", "") } else { cards }),
        ("GPU memory", hardware.get("memory_gb").and_then(Value::as_f64).map_or(String::new(), |x| format!("{x:.1} GB"))),
        ("Context", some(n(&settings, "context"), format!("{} tokens", n(&settings, "context")))),
        ("Reply limit", some(n(&settings, "max_tokens"), format!("{} tokens", n(&settings, "max_tokens")))),
        ("Temperature", known(&settings, "temperature", "")),
        ("Effort", s(&settings, "effort")),
        ("Writing", known(&speed, "gen_tps", " tok/s")),
        ("Reading", known(&speed, "prompt_tps", " tok/s")),
        ("Took", some(n(v, "seconds"), clock(n(v, "seconds") as u64))),
        ("Crucible", s(v, "crucible")),
        ("llama.cpp", s(v, "llama")),
    ];
    rows.extend(facts.iter().filter(|(_, x)| !x.is_empty()).map(|(label, x)| Row::fact(label, &text::one_line(x))));
    rows
}

// --- running ----------------------------------------------------------------------

/// How many questions each model of a run is asked.
fn asked_each(live: &Value) -> usize {
    let per = SIZES.iter().find(|(id, ..)| *id == s(live, "size")).map_or(50, |(_, _, n)| *n);
    let of = |id: &str| SUITE.iter().find(|(x, ..)| *x == id).map_or(per, |(.., all)| if per > 0 { per.min(*all) } else { *all });
    items_of(live, "benchmarks").iter().filter_map(Value::as_str).map(of).sum()
}

/// How many of them one model of it has answered.
fn answered(m: &Value) -> f64 {
    m.get("benchmarks").and_then(Value::as_object).map_or(0.0, |x| x.values().map(|one| n(one, "done")).sum())
}

/// The run that is going, for the line above the box: how far along it is,
/// and which model it is on.
pub fn going(live: &Value) -> Option<(f64, String)> {
    let models = items_of(live, "models");
    if !b(live, "running") || models.is_empty() {
        return None;
    }
    let all = (models.len() * asked_each(live)).max(1) as f64;
    let on = models.iter().find(|m| ["loading", "running"].contains(&s(m, "state").as_str())).unwrap_or(&models[0]);
    Some((models.iter().map(answered).sum::<f64>() / all, leaf(&s(on, "name")).to_string()))
}

/// How a run is going: a row for each model, a bar for each benchmark.
fn live_rows(live: &Value, cols: usize) -> Vec<Row> {
    let models = items_of(live, "models");
    if models.is_empty() {
        return Vec::new();
    }
    let benches: Vec<&str> = items_of(live, "benchmarks").iter().filter_map(Value::as_str).collect();
    let running = b(live, "running");
    let each = asked_each(live);
    let done: f64 = models.iter().map(answered).sum();
    let ended = if running || n(live, "ended") <= 0.0 { text::now() } else { n(live, "ended") };
    let seconds = (ended - n(live, "started")).max(1.0) as u64;

    // At the pace of the model answering now, and the same for those after
    // it: a quick one before a slow one said minutes for what took hours.
    let on = models.iter().position(|m| s(m, "state") == "running" && n(m, "started") > 0.0);
    let left = on.filter(|_| running).map_or(0.0, |i| {
        let so_far = answered(&models[i]);
        if so_far <= 4.0 {
            return 0.0;
        }
        let pace = (text::now() - n(&models[i], "started")) / so_far;
        let after = models[i + 1..].iter().filter(|m| s(m, "state") == "waiting").count();
        pace * ((each as f64 - so_far).max(0.0) + (after * each) as f64)
    });
    let progress = match live.get("fetching").filter(|x| x.is_object()) {
        Some(f) => format!("Fetching {} of {}", n(f, "done"), n(f, "of")),
        None => format!("{done} of {} questions", models.len() * each),
    };
    let mut line = format!("{progress}, {}", clock(seconds));
    if left > 0.0 {
        line.push_str(&format!(", about {} left", clock(left as u64)));
    }
    let mut rows = vec![Row::head(if running { "RUNNING" } else if b(live, "stopped") { "STOPPED" } else { "LAST RUN" }), Row::note(&line)];
    if !s(live, "error").is_empty() {
        rows.push(Row::bad(&s(live, "error")));
    }
    let cells = cols.saturating_sub(40).clamp(8, 32);
    for m in models {
        let mut said = s(m, "state");
        if let Some(v) = m.get("overall").and_then(Value::as_f64) {
            said.push_str(&format!(", overall {}", pct(Some(v))));
        }
        let mut lines = vec![
            Line::default(),
            Line::from(vec![Span::styled(text::one_line(leaf(&s(m, "name"))), theme::bold(theme::text())), Span::styled(format!("  {said}"), theme::dim())]),
        ];
        if !s(m, "error").is_empty() {
            lines.push(Line::from(Span::styled(text::one_line(&s(m, "error")), theme::bad())));
        }
        for id in &benches {
            let name = SUITE.iter().find(|(x, ..)| x == id).map_or(*id, |(_, name, ..)| name);
            let here = s(m, "current") == *id;
            let one = m.get("benchmarks").and_then(|x| x.get(id));
            let (done, all) = one.map_or((0.0, 0.0), |x| (n(x, "done"), n(x, "n")));
            let mut spans = vec![Span::styled(pad(name, 15), if here { theme::lit() } else { theme::dim() })];
            spans.extend(chrome::bar(if all > 0.0 { done / all } else { 0.0 }, cells));
            let error = one.map(|x| s(x, "error")).unwrap_or_default();
            if !error.is_empty() {
                spans.push(Span::styled(format!("  {}", text::one_line(&error)), theme::bad()));
            } else if done > 0.0 {
                let score = one.map_or(0.0, |x| n(x, "correct")) / done;
                spans.push(Span::styled(format!("  {}", pad_left(&pct(Some(score)), 5)), theme::text()));
                spans.push(Span::styled(format!("  {done} of {all}"), theme::faint()));
            }
            lines.push(Line::from(spans));
        }
        rows.push(Row::lines(lines));
    }
    rows
}

fn run_rows(x: &Bench, live: Option<&Value>, files: &[Value], read: bool, cols: usize) -> Vec<Row> {
    let running = live.is_some_and(|l| b(l, "running"));
    let mut rows = live.map(|l| live_rows(l, cols)).unwrap_or_default();
    if running {
        rows.push(Row::head(""));
        rows.push(Row::button("@stop", "Stop", if x.stopping { "Stopping" } else { "What is finished is kept" }).disabled(x.stopping));
        return rows;
    }
    rows.push(Row::head("MODELS"));
    if files.is_empty() {
        rows.push(if read { Row::note("No GGUF models here yet") } else { Row::note("Reading...") });
        if read {
            rows.push(Row::button("@models", "Get one", ""));
        }
    }
    for m in files {
        let path = s(m, "path");
        rows.push(Row::check(&format!("m:{path}"), leaf(&s(m, "name")), x.picked.contains(&path), &bytes(n(m, "bytes"))));
    }
    rows.push(Row::head("HOW MUCH"));
    let sizes: Vec<(&str, &str)> = SIZES.iter().map(|(id, name, _)| (*id, *name)).collect();
    rows.push(Row::choice("@size", "Size", &x.size, &sizes, "The board has all three."));
    rows.push(Row::choice("@effort", "Effort", &x.effort, &EFFORTS, "How hard a thinking model thinks."));
    rows.push(Row::head("BENCHMARKS"));
    for (id, name, skill, _) in SUITE {
        rows.push(Row::check(&format!("b:{id}"), &pad(name, 15), !x.off.contains(id), skill));
    }
    rows.push(Row::head(""));
    let picked = files.iter().filter(|m| x.picked.contains(&s(m, "path"))).count();
    let code = ["humaneval", "mbpp"].iter().any(|id| !x.off.contains(*id));
    let hint = if picked == 0 { "Pick a model".to_string() } else { format!("{} questions{}", asked(&x.size, &x.off) * picked, if code { ". Code tests run here" } else { "" }) };
    rows.push(Row::button("@run", "Run", &hint).disabled(picked == 0));
    rows
}

fn run_change(app: &mut App, row: &Row) {
    let id = row.id.clone();
    match id.as_str() {
        "@run" => {
            let files = models_here(app);
            let Some(x) = page(app) else { return };
            let picked: Vec<(String, String)> = files.iter().map(|m| (s(m, "path"), s(m, "name"))).filter(|(path, _)| x.picked.contains(path)).collect();
            let (size, effort, off) = (x.size.clone(), x.effort.clone(), x.off.clone());
            return start(app, &picked, &size, &effort, &off, |app| {
                if let Some(x) = page(app) {
                    x.form = Form::default();
                    x.was_running = true;
                }
            });
        }
        "@stop" => {
            if let Some(x) = page(app) {
                x.stopping = true;
            }
            return app.act("bench.stop", json!({}));
        }
        "@models" => return models::show(app, "", "", ""),
        _ => {}
    }
    let Some(x) = page(app) else { return };
    if let Some(path) = id.strip_prefix("m:") {
        if !x.picked.remove(path) {
            x.picked.insert(path.to_string());
        }
    } else if let Some(bench) = id.strip_prefix("b:") {
        // Not every one left out: a run of nothing is no run.
        if !x.off.remove(bench) && x.off.len() + 1 < SUITE.len() {
            x.off.insert(bench.to_string());
        }
    } else if let crate::form::Kind::Choice { value, options } = &row.kind {
        let items = options.iter().map(|(v, l)| Item::new(l, v).on(v == value)).collect();
        app.pick(&row.label, items, move |app, item| set_choice(app, &id, item.value));
    }
}

fn set_choice(app: &mut App, id: &str, value: String) {
    if let Some(x) = page(app) {
        if id == "@size" { x.size = value } else { x.effort = value }
    }
}

// --- keys -------------------------------------------------------------------------

/// The rows of whichever form is showing, as it is drawn and as it is keyed.
fn form_rows(app: &App) -> Vec<Row> {
    let Screen::Page(Page::Bench(x)) = &app.screen else { return Vec::new() };
    let cols = app.feed.area.width as usize;
    match (x.open.last(), x.tab) {
        (Some(Open::Result(e, _)), _) => result_rows(e, cols),
        (Some(Open::Posting { .. }), _) => Vec::new(),
        (None, COMPARE) => compare_rows(x, cols),
        (None, RUN) => run_rows(x, app.state.bench.as_ref(), &models_here(app), app.data.contains_key("models"), cols),
        _ => Vec::new(),
    }
}

fn compare_rows(x: &Bench, cols: usize) -> Vec<Row> {
    if x.compare.is_empty() {
        return vec![Row::note("Pick up to three with c, from Results or Yours")];
    }
    let names = x.compare.iter().map(|c| text::width(&c.entry.label)).max().unwrap_or(0).min(cols.saturating_sub(34).max(12));
    let mut rows: Vec<Row> = x
        .compare
        .iter()
        .map(|c| {
            let e = &c.entry;
            let more = [said_of(e), tok_s(&e.value)].into_iter().filter(|x| !x.is_empty()).collect::<Vec<_>>().join(", ");
            let spans = vec![
                Span::styled("━━ ", Style::default().fg(COLORS[c.color])),
                Span::styled(pad(&e.label, names), theme::text()),
                Span::styled(format!("  {}", pad_left(&pct(e.overall), 5)), theme::bold(theme::lit())),
                Span::styled(format!("  {more}"), theme::faint()),
            ];
            Row::line(&format!("c:{}", e.key), spans, "").enter("open").also('x', "take off", &format!("off:{}", e.key))
        })
        .collect();
    rows.push(Row::head("SKILLS"));
    let of: Vec<(Color, &Entry)> = x.compare.iter().map(|c| (COLORS[c.color], &c.entry)).collect();
    let room = if has_radar(cols) { cols - RADAR as usize } else { cols };
    rows.push(Row::lines(skill_bars(&of, room.saturating_sub(chrome::EDGE + 1))));
    rows
}

const RADAR: u16 = 56;

fn has_radar(cols: usize) -> bool {
    cols >= 112
}

pub fn key(app: &mut App, key: KeyEvent) {
    let ctrl = key.modifiers.contains(KeyModifiers::CONTROL);
    let rows = form_rows(app);
    let Some(x) = page(app) else { return };

    match x.open.last_mut() {
        Some(Open::Posting { view, .. }) => {
            if view.key(key) {
                return;
            }
            match key.code {
                KeyCode::Esc | KeyCode::Char('q') | KeyCode::Left => {
                    x.open.pop();
                }
                KeyCode::Enter => post(app),
                _ => {}
            }
            return;
        }
        Some(Open::Result(e, form)) => {
            let e = (**e).clone();
            match form.key(&rows, key) {
                Did::Act => {
                    let id = rows[form.at].id.clone();
                    if let Some((id, name)) = id.strip_prefix("wrong:").and_then(|x| x.split_once('\n')) {
                        read_wrong(app, &e.value, id, name);
                    }
                }
                Did::Nothing => match key.code {
                    KeyCode::Esc | KeyCode::Char('q') | KeyCode::Left => {
                        x.open.pop();
                    }
                    _ => result_key(app, key, &e),
                },
                _ => {}
            }
            return;
        }
        None => {}
    }

    if x.typing {
        match key.code {
            KeyCode::Esc => {
                x.query.clear();
                x.typing = false;
            }
            KeyCode::Enter | KeyCode::Down | KeyCode::Tab => x.typing = false,
            KeyCode::Backspace if x.query.pop().is_none() => x.typing = false,
            KeyCode::Char('u') if ctrl => x.query.clear(),
            // A / first is somebody asking to search who is searching already.
            KeyCode::Char('/') if x.query.is_empty() => {}
            KeyCode::Char(c) if !ctrl => x.query.push(c),
            _ => {}
        }
        x.lists[0].at = 0;
        return x.narrow();
    }

    match key.code {
        KeyCode::Tab => return x.tab = (x.tab + 1) % TABS.len(),
        KeyCode::BackTab => return x.tab = (x.tab + TABS.len() - 1) % TABS.len(),
        KeyCode::Esc if x.tab == RESULTS && !x.query.is_empty() => {
            x.query.clear();
            return x.narrow();
        }
        KeyCode::Esc | KeyCode::Char('q') => return app.back(),
        _ => {}
    }
    match x.tab {
        COMPARE | RUN => form_key(app, key, &rows),
        tab => {
            let (at, total) = if tab == RESULTS { (0, x.shown.len()) } else { (1, x.results.as_ref().map_or(0, Vec::len)) };
            if x.lists[at].key(key, total) {
                return;
            }
            match key.code {
                KeyCode::Char('/') if tab == RESULTS => x.typing = true,
                KeyCode::Char('R') => {
                    load_results(app);
                    load_board(app, true);
                }
                _ => {
                    let Some(e) = x.here().cloned() else { return };
                    if matches!(key.code, KeyCode::Enter | KeyCode::Right | KeyCode::Char('l')) {
                        return open_result(app, e);
                    }
                    result_key(app, key, &e);
                }
            }
        }
    }
}

/// The keys that do the same to a result wherever it is chosen.
fn result_key(app: &mut App, key: KeyEvent, e: &Entry) {
    if key.modifiers.contains(KeyModifiers::CONTROL) {
        return;
    }
    match key.code {
        KeyCode::Char('c') => compare(app, e.clone()),
        KeyCode::Char('d') if !e.mine => get(app, e),
        KeyCode::Char('p') if e.mine => posting(app, e),
        KeyCode::Char('x') | KeyCode::Delete if e.mine => delete(app, e),
        _ => {}
    }
}

fn form_key(app: &mut App, key: KeyEvent, rows: &[Row]) {
    let Some(x) = page(app) else { return };
    let form = if x.tab == RUN { &mut x.form } else { &mut x.compare_form };
    let did = form.key(rows, key);
    form_did(app, did, rows);
}

fn form_did(app: &mut App, did: Did, rows: &[Row]) {
    let Some(x) = page(app) else { return };
    let at = if x.tab == RUN { x.form.at } else { x.compare_form.at };
    let Some(row) = rows.get(at).cloned() else { return };
    match did {
        Did::Act if x.tab == RUN => run_change(app, &row),
        Did::Act => {
            let found = row.id.strip_prefix("c:").and_then(|key| x.compare.iter().find(|c| c.entry.key == key)).map(|c| c.entry.clone());
            if let Some(e) = found {
                open_result(app, e);
            }
        }
        Did::Step(by) => {
            if let Some(Value::String(value)) = stepped(&row, by) {
                set_choice(app, &row.id, value);
            }
        }
        Did::Also(id) => {
            if let Some(key) = id.strip_prefix("off:") {
                x.compare.retain(|c| c.entry.key != key);
            }
        }
        _ => {}
    }
}

/// Pasted into the search, while that is what is typed in.
pub fn paste(x: &mut Bench, words: &str) {
    if x.typing {
        x.query.push_str(&text::one_line(words));
        x.lists[0].at = 0;
        x.narrow();
    }
}

pub fn wheel(x: &mut Bench, by: isize) {
    match (x.open.last_mut(), x.tab) {
        (Some(Open::Result(_, form)), _) => form.wheel(by),
        (Some(Open::Posting { view, .. }), _) => view.wheel(by),
        (None, RESULTS) => x.lists[0].wheel(by),
        (None, YOURS) => x.lists[1].wheel(by),
        (None, COMPARE) => x.compare_form.wheel(by),
        (None, _) => x.form.wheel(by),
    }
}

pub fn click(app: &mut App, x: u16, y: u16) {
    let rows = form_rows(app);
    let cols = app.feed.area.width as usize;
    let Some(me) = page(app) else { return };
    if let Some(i) = chrome::tab_hit(&TABS, cols, x, y).filter(|_| me.open.is_empty()) {
        me.typing = false;
        me.tab = i;
        return;
    }
    match (me.open.last_mut(), me.tab) {
        (Some(Open::Result(e, form)), _) => {
            let e = e.value.clone();
            if let Did::Act = form.click(&rows, x, y) {
                let id = rows[form.at].id.clone();
                if let Some((id, name)) = id.strip_prefix("wrong:").and_then(|x| x.split_once('\n')) {
                    read_wrong(app, &e, id, name);
                }
            }
        }
        (Some(_), _) => {}
        (None, tab @ (RESULTS | YOURS)) => {
            let list = &mut me.lists[usize::from(tab == YOURS)];
            let Some(i) = list.hit(x, y) else { return };
            list.at = i;
            if let Some(e) = me.here().cloned() {
                open_result(app, e);
            }
        }
        (None, tab) => {
            let form = if tab == RUN { &mut me.form } else { &mut me.compare_form };
            let did = form.click(&rows, x, y);
            form_did(app, did, &rows);
        }
    }
}

// --- drawing ----------------------------------------------------------------------

pub fn draw(frame: &mut Frame, app: &mut App, area: Rect) {
    let rows = form_rows(app);
    let live = app.state.bench.as_ref().is_some_and(|l| b(l, "running"));
    let ms = app.born.elapsed().as_millis() as usize;
    let here = match &app.screen {
        Screen::Page(Page::Bench(x)) => match x.open.last() {
            Some(Open::Result(e, _)) => is_here(app, &e.value),
            _ => x.here().is_some_and(|e| is_here(app, &e.value)),
        },
        _ => false,
    };
    let App { screen: Screen::Page(Page::Bench(x)), note, .. } = app else { return };
    let cols = area.width as usize;

    match x.open.last_mut() {
        Some(Open::Posting { got, sending, view, drawn, .. }) => {
            let can = got.as_ref().is_some_and(|g| b(g, "public"));
            let keys: &[chrome::Key] = if can { &[("enter", "post"), ("arrows", "scroll"), ("esc", "cancel")] } else { &[("arrows", "scroll"), ("esc", "back")] };
            let body = chrome::page(frame, area, chrome::Page { title: "Bench", sub: "Post to the public board", right: Vec::new(), keys, note });
            let Some(got) = got else { return chrome::empty(frame, body, "Reading...") };
            let body = Rect { x: body.x + 1, width: body.width - 1, ..body };
            if *drawn != cols {
                *drawn = cols;
                let repo = s(got, "repo");
                let (said, style) = if !s(got, "made").is_empty() {
                    ("Not public".to_string(), theme::bad())
                } else if !can {
                    (if b(got, "offline") { "Hugging Face unreachable" } else { "Not on Hugging Face" }.to_string(), theme::bad())
                } else if b(got, "gh") {
                    (format!("A public issue on {repo}, from your GitHub account"), theme::text())
                } else {
                    (format!("Opens {repo} on GitHub"), theme::text())
                };
                let mut lines = vec![Line::from(Span::styled(format!("  {}", fit(&said, cols - 4)), style)), Line::default()];
                let sent = serde_json::to_string_pretty(got.get("posting").unwrap_or(&Value::Null)).unwrap_or_default();
                lines.extend(view::file(&sent, "json", false, body.width as usize));
                view.set(lines);
            }
            if *sending {
                let line = crate::doing::indicator(ms, "Posting", "", "", cols - 2);
                frame.buffer_mut().set_line(body.x, body.y, &line, body.width);
            } else {
                view.draw(frame.buffer_mut(), body);
            }
            return;
        }
        Some(Open::Result(e, form)) => {
            let mut keys = vec![("c", "compare")];
            if e.mine {
                keys.extend([("p", "post"), ("x", "delete")]);
            } else if !here {
                keys.push(("d", "download"));
            }
            keys.push(("esc", "back"));
            let keys = form.keys(&rows, &keys);
            let mut right = Vec::new();
            if here && !e.mine {
                right.push(Span::styled("here   ", theme::good()));
            }
            right.push(Span::styled(pct(e.overall), theme::bold(theme::lit())));
            let mut body = chrome::page(frame, area, chrome::Page { title: "Bench", sub: &e.label, right, keys: &keys, note });
            if has_radar(cols) && body.height >= 16 {
                let chart = Rect { x: body.right() - RADAR, y: body.y, width: RADAR - 2, height: body.height.min(24) };
                radar(frame, chart, &[(COLORS[0], e)]);
                body.width -= RADAR;
            }
            return form.draw(frame.buffer_mut(), body, &rows);
        }
        None => {}
    }

    // --- the tabs ---------------------------------------------------------------------
    let mut right = Vec::new();
    if live {
        right.push(Span::styled("running   ", theme::lit()));
    }
    right.extend(chrome::tabs(&TABS, x.tab));
    let offered: Vec<chrome::Key> = match x.tab {
        RESULTS | YOURS => {
            let on = x.here();
            let mut keys = Vec::new();
            if let Some(e) = on {
                keys.extend([("enter", "open"), ("c", if x.color_of(&e.key).is_some() { "take off" } else { "compare" })]);
                if e.mine {
                    keys.extend([("p", "post"), ("x", "delete")]);
                } else if !here {
                    keys.push(("d", "download"));
                }
            }
            if x.tab == RESULTS {
                keys.push(("/", "search"));
            }
            keys.extend([("R", "refresh"), ("tab", "next"), ("esc", "back")]);
            keys
        }
        COMPARE => x.compare_form.keys(&rows, &[("tab", "next"), ("esc", "back")]),
        _ => x.form.keys(&rows, &[("tab", "next"), ("esc", "back")]),
    };
    let mut body = chrome::page(frame, area, chrome::Page { title: "Bench", sub: "", right, keys: &offered, note });
    match x.tab {
        COMPARE => {
            let compared: Vec<(Color, &Entry)> = x.compare.iter().map(|c| (COLORS[c.color], &c.entry)).collect();
            if has_radar(cols) && body.height >= 16 && !compared.is_empty() {
                let top = body.y + compared.len() as u16 + 1;
                let chart = Rect { x: body.right() - RADAR, y: top, width: RADAR - 2, height: (body.bottom() - top).min(26) };
                radar(frame, chart, &compared);
            }
            x.compare_form.draw(frame.buffer_mut(), body, &rows);
        }
        RUN => {
            chrome::hint(frame, area, x.form.hint(&rows), note);
            x.form.draw(frame.buffer_mut(), body, &rows);
        }
        YOURS => match &x.results {
            None => chrome::empty(frame, body, "Reading..."),
            Some(all) if all.is_empty() => chrome::empty(frame, body, "No results yet. Run is the last tab"),
            Some(_) => yours(frame, x, body),
        },
        _ => {
            // What is searched for, and how much there is to search.
            let posted = x.all.iter().filter(|e| !e.mine).count();
            let state = match &x.board {
                None => "Reading...".to_string(),
                Some(v) if b(v, "offline") => if posted > 0 { "offline copy".to_string() } else { "offline".to_string() },
                Some(_) => count(posted, "result"),
            };
            let mut line = vec![Span::raw(" ".repeat(chrome::EDGE)), Span::styled("/ ", if x.typing { theme::flame() } else { theme::faint() })];
            line.push(if x.query.is_empty() && !x.typing { Span::styled("Search", theme::faint()) } else { Span::styled(x.query.clone(), theme::text()) });
            let caret = line_width(&line);
            let free = cols.saturating_sub(caret + state.len() + 1);
            line.push(Span::raw(" ".repeat(free)));
            line.push(Span::styled(state, theme::dim()));
            frame.buffer_mut().set_line(body.x, body.y, &Line::from(text::fit_spans(line, cols)), body.width);
            if x.typing && app.overlay.is_none() {
                frame.set_cursor_position((body.x + (caret as u16).min(body.width - 1), body.y));
            }
            body.y += 2;
            body.height = body.height.saturating_sub(2);
            if x.shown.is_empty() {
                let said = if !x.all.is_empty() { "Nothing matches" } else if x.board.is_none() { "" } else if x.board.as_ref().is_some_and(|v| b(v, "offline")) { "The board cannot be reached" } else { "Nobody has posted yet" };
                return chrome::empty(frame, body, said);
            }
            directory(frame, x, body);
        }
    }
}

/// Every result, the best first.
fn directory(frame: &mut Frame, x: &mut Bench, body: Rect) {
    let cols = body.width as usize;
    let skills = cols >= 108;
    let by = 14.min(cols / 5);
    let names = cols.saturating_sub(chrome::EDGE + 2 + 8 + if skills { SKILLS.len() * 6 } else { 0 } + 10 + by + 1);
    let mut head = vec![Span::styled(format!("{}{}{}", " ".repeat(chrome::EDGE + 2), pad("MODEL", names), pad_left("OVERALL", 8)), theme::faint())];
    if skills {
        for (_, name) in SKILLS {
            head.push(Span::styled(pad_left(&name[..4].to_uppercase(), 6), theme::faint()));
        }
    }
    head.push(Span::styled(format!("  {}{}", pad("SIZE", 8), pad("BY", by)), theme::faint()));
    frame.buffer_mut().set_line(body.x, body.y, &Line::from(text::fit_spans(head, cols)), body.width);
    let rows = Rect { y: body.y + 1, height: body.height.saturating_sub(1), ..body };
    let compared: HashMap<String, Color> = x.compare.iter().map(|c| (c.entry.key.clone(), COLORS[c.color])).collect();
    let (all, shown) = (&x.all, &x.shown);
    x.lists[0].draw(frame.buffer_mut(), rows, shown.len(), 1, !x.typing, |i, here| {
        let e = &all[shown[i]];
        let mut name = e.label.clone();
        if e.partial {
            name = format!("{}  partial", fit(&name, names.saturating_sub(10)));
        }
        let mark = compared.get(&e.key).map_or(Span::raw("  "), |c| Span::styled("■ ", Style::default().fg(*c)));
        let mut spans = vec![mark, Span::styled(pad(&name, names), chrome::name(here)), Span::styled(pad_left(&pct(e.overall), 8), theme::lit())];
        if skills {
            spans.extend(e.skills.iter().map(|v| Span::styled(pad_left(&pct(*v), 6), theme::dim())));
        }
        let who = if e.mine { "you".to_string() } else { e.value.get("posted").map(|p| s(p, "user")).unwrap_or_default() };
        spans.push(Span::styled(format!("  {}", pad(&s(&e.value, "size"), 8)), theme::dim()));
        spans.push(Span::styled(pad(&text::one_line(&who), by), if e.mine { theme::flame() } else { theme::faint() }));
        vec![spans]
    });
}

/// What was run here, newest first, two rows each.
fn yours(frame: &mut Frame, x: &mut Bench, body: Rect) {
    let compared: HashMap<String, Color> = x.compare.iter().map(|c| (c.entry.key.clone(), COLORS[c.color])).collect();
    let all = x.results.as_deref().unwrap_or_default();
    let cols = body.width as usize;
    x.lists[1].draw(frame.buffer_mut(), body, all.len(), 2, true, |i, here| {
        let e = &all[i];
        let v = &e.value;
        let mark = compared.get(&e.key).map_or(Span::raw("  "), |c| Span::styled("■ ", Style::default().fg(*c)));
        let cut: f64 = v.get("cut_off").and_then(Value::as_object).map_or(0.0, |x| x.values().filter_map(Value::as_f64).sum());
        let effort = v.get("settings").map(|x| s(x, "effort")).filter(|x| !x.is_empty() && x != "default");
        let known = [
            said_of(e).replace(", you", ""),
            if cut > 0.0 { format!("{cut} cut off") } else { String::new() },
            effort.map(|x| format!("{x} effort")).unwrap_or_default(),
            tok_s(v),
            if n(v, "seconds") > 0.0 { clock(n(v, "seconds") as u64) } else { String::new() },
            v.get("hardware").map(|x| s(x, "backend")).unwrap_or_default(),
        ];
        let known: Vec<String> = known.into_iter().filter(|x| !x.is_empty()).collect();
        vec![
            vec![mark, Span::styled(pad(&e.label, cols.saturating_sub(chrome::EDGE + 2 + 9)), chrome::name(here)), Span::styled(pad_left(&pct(e.overall), 7), theme::bold(theme::lit()))],
            vec![Span::styled(format!("  {}", known.join(", ")), theme::dim())],
        ]
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    fn result(id: &str, file: &str, size: &str, score: f64, skills: usize) -> Value {
        let mut benchmarks = serde_json::Map::new();
        for (bench, _, skill, _) in SUITE {
            if SKILLS.iter().take(skills).any(|(x, _)| *x == skill) {
                benchmarks.insert(bench.into(), json!({"n": 50, "correct": (score * 50.0).round()}));
            }
        }
        json!({"id": id, "size": size, "benchmarks": benchmarks, "posted": {"user": "somebody"},
               "model": {"file": file, "repo": "owner/name-GGUF", "sha256": format!("{file}-sha"), "quant": "Q4_K_M"}})
    }

    #[test]
    fn an_overall_is_the_mean_of_the_skills_and_not_of_the_benchmarks() {
        // Two benchmarks of math count once between them.
        let v = json!({"id": "a", "benchmarks": {"arc": {"n": 10, "correct": 10}, "gsm8k": {"n": 10, "correct": 0}, "math500": {"n": 10, "correct": 5}}});
        let e = entry(&v, true);
        assert_eq!(e.skills[1], Some(1.0));
        assert_eq!(e.skills[2], Some(0.25));
        assert_eq!(e.overall, Some(0.625));
        assert!(e.partial);
        assert_eq!(entry(&json!({"id": "a"}), true).overall, None);
    }

    #[test]
    fn a_result_is_named_by_its_file_and_once_by_its_quantization() {
        assert_eq!(entry(&result("1", "Model-Q4_K_M.gguf", "quick", 0.5, 7), false).label, "Model-Q4_K_M");
        assert_eq!(entry(&result("1", "Model.gguf", "quick", 0.5, 7), false).label, "Model Q4_K_M");
        assert_eq!(entry(&json!({"id": 4, "model": {}}), false).key, "board-4");
    }

    #[test]
    fn the_table_puts_whole_results_first_and_shows_a_posted_one_once() {
        let mut x = Bench::new();
        x.board = Some(json!({"entries": [result("1", "a.gguf", "quick", 0.4, 7), result("2", "b.gguf", "quick", 0.9, 3), "not one"]}));
        x.results = Some(vec![entry(&result("m1", "a.gguf", "quick", 0.4, 7), true), entry(&result("m2", "c.gguf", "quick", 0.6, 7), true)]);
        x.arrange();
        let keys: Vec<&str> = x.all.iter().map(|e| e.key.as_str()).collect();
        assert_eq!(keys, vec!["m2", "board-1", "board-2"]);
        x.query = "you".into();
        x.narrow();
        assert_eq!(x.shown, vec![0]);
        x.query = "somebody b.gguf".into();
        x.narrow();
        assert_eq!(x.shown, vec![2]);
    }

    #[test]
    fn a_wider_run_speaks_for_its_model() {
        let all: Vec<Entry> = [result("1", "a.gguf", "quick", 0.9, 7), result("2", "a.gguf", "full", 0.7, 7), result("3", "b.gguf", "quick", 0.8, 7), result("4", "c.gguf", "quick", 1.0, 6)].iter().map(|v| entry(v, false)).collect();
        let best: Vec<String> = best_of(&all).into_iter().map(|e| e.key).collect();
        assert_eq!(best, vec!["board-3", "board-2"]);
    }

    #[test]
    fn a_fourth_takes_the_oldest_ones_place_and_its_color() {
        let mut x = Bench::new();
        for i in 0..4 {
            x.put_beside(entry(&result(&i.to_string(), "a.gguf", "quick", 0.5, 7), false));
        }
        let now: Vec<(String, usize)> = x.compare.iter().map(|c| (c.entry.key.clone(), c.color)).collect();
        assert_eq!(now, vec![("board-1".into(), 1), ("board-2".into(), 2), ("board-3".into(), 0)]);
        // The same one again is taken off.
        assert!(!x.put_beside(entry(&result("2", "a.gguf", "quick", 0.5, 7), false)));
        assert_eq!(x.compare.len(), 2);
    }

    #[test]
    fn a_run_says_how_far_it_is_and_on_which_model() {
        let mut run = json!({"running": true, "size": "quick", "benchmarks": ["gsm8k", "arc"], "models": [
            {"name": "a/one.gguf", "state": "done", "benchmarks": {"gsm8k": {"done": 50, "n": 50}, "arc": {"done": 50, "n": 50}}},
            {"name": "a/two.gguf", "state": "running", "benchmarks": {"gsm8k": {"done": 20, "n": 50}}},
        ]});
        assert_eq!(going(&run), Some((0.6, "two.gguf".into())));
        run["running"] = json!(false);
        assert_eq!(going(&run), None);
        assert_eq!(going(&json!({"running": true, "models": []})), None);
    }

    #[test]
    fn a_result_beside_its_chart_is_as_wide_as_the_room_left() {
        let e = entry(&json!({"id": "x", "benchmarks": {"gsm8k": {"n": 50, "correct": 25}}}), true);
        for cols in [60, 111, 112, 140, 200] {
            let room = if has_radar(cols) { cols - RADAR as usize } else { cols };
            for row in result_rows(&e, cols) {
                if let crate::form::Kind::Lines(lines) = &row.kind {
                    for line in lines {
                        assert!(chrome::EDGE + text::line_width(&line.spans) < room, "{cols}: {line:?}");
                    }
                }
            }
        }
    }

    #[test]
    fn a_run_asks_what_its_size_says_and_no_more_than_there_is() {
        let mut off = HashSet::new();
        assert_eq!(asked("quick", &off), 450);
        assert_eq!(asked("standard", &off), 200 * 8 + 164);
        assert_eq!(asked("full", &off), SUITE.iter().map(|x| x.3).sum::<usize>());
        off.insert("humaneval".to_string());
        assert_eq!(asked("quick", &off), 400);
    }

    #[test]
    fn only_a_repository_with_a_plain_name_is_looked_for() {
        assert_eq!(repo_of(&json!({"model": {"repo": "owner/name-1.2_x"}})), "owner/name-1.2_x");
        for odd in ["owner", "a/b/c", "../x", "owner/na me", "/x"] {
            assert_eq!(repo_of(&json!({"model": {"repo": odd}})), "", "{odd}");
        }
    }
}
