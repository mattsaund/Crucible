// SPDX-License-Identifier: MIT
//! What it is doing this moment: beside the expert's name above a reply still
//! arriving, and in the line over the box.
//!
//! The engine says each step as it takes it, and some are over before they can
//! be read: the wait before a word comes, a file's name while the name itself
//! is being written. So a step is shown once it has held for a moment, and
//! stays until another one has. What is measured of it, how much and for how
//! long, moves all the while.

use crate::chrome;
use crate::state::{Expert, State, Turn};
use crate::text::{self, bytes, clock, count, fit, fit_left, line_width, width};
use crate::theme;
use ratatui::text::{Line, Span};
use std::time::{Duration, Instant};

/// How long a step has to last to be shown.
const HOLD: Duration = Duration::from_millis(280);

/// All of one size. A terminal's own font seldom has them, and the plain star
/// with six points was found in a wider one than the others, and jumped.
const SPIN: [&str; 6] = ["✻", "✸", "✹", "✺", "✹", "✸"];

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Step {
    /// One word for the indicator: "Thinking", "Working".
    pub lead: String,
    /// One short sentence beside it. Never the words of the thinking: those
    /// are in the readout.
    pub said: String,
    pub kind: String,
    pub label: String,
    pub detail: String,
}

/// What `state` says is being done, in words.
pub fn step(state: &State) -> Step {
    if !state.busy {
        return Step::default();
    }
    let plain = |lead: &str, said: &str| Step { lead: lead.into(), said: said.into(), ..Default::default() };
    if state.status.trim() == "stopping" {
        return plain("Stopping", "");
    }
    let Some(doing) = &state.activity else {
        return match state.mood.as_str() {
            "routing" => plain("Routing", "Choosing an expert"),
            // The reply itself is the one step the engine has no name for.
            "talking" => Step { label: "Answering".into(), ..plain("Answering", "Writing the answer") },
            _ => plain("Thinking", "Working on your prompt"),
        };
    };
    let worked = state.turns.last().is_some_and(|t| !t.actions.is_empty());
    let label_and = if doing.detail.is_empty() { doing.label.clone() } else { format!("{} {}", doing.label, doing.detail) };
    let (lead, said) = match doing.kind.as_str() {
        "route" => ("Routing", doing.label.clone()),
        "think" if worked => ("Thinking", "Deciding the next step".to_string()),
        "think" => ("Thinking", "Working on your prompt".to_string()),
        // A prompt read, or a model somewhere else not heard from yet. A file
        // read is a step like any other, and has a name.
        "read" if doing.detail.is_empty() => ("Thinking", waiting_for(state).unwrap_or(doing.label.clone())),
        _ => ("Working", label_and),
    };
    Step { lead: lead.into(), said, kind: doing.kind.clone(), label: doing.label.clone(), detail: doing.detail.clone() }
}

fn waiting_for(state: &State) -> Option<String> {
    if state.activity.as_ref()?.label != "Waiting" {
        return None;
    }
    let provider = state.expert_now().map(|e| e.provider.clone()).unwrap_or_default();
    Some(if provider.is_empty() { "Waiting for the model".into() } else { format!("Waiting for {provider}") })
}

/// The step on screen, and the one that has not held long enough to be.
#[derive(Default)]
pub struct Shown {
    pub step: Step,
    /// When what is shown began, in milliseconds since the epoch.
    pub since: f64,
    next: Option<(Step, Instant)>,
    /// The turn it is of, and who had it.
    whose: (usize, String),
}

impl Shown {
    /// Take in what is being done `at` this moment.
    pub fn follow(&mut self, state: &State, at: Instant) {
        let now_is = step(state);
        let since = state.activity.as_ref().map_or(0.0, |a| a.since);
        // What the delegator was doing is not what the expert it chose is.
        let whose = (state.turns.len(), state.turns.last().and_then(|t| who(state, t)).map_or(String::new(), |e| e.id.clone()));
        if whose != self.whose {
            *self = Shown { step: now_is, since, next: None, whose };
            return;
        }
        if now_is == self.step {
            self.since = since;
            self.next = None;
            return;
        }
        let held = match &self.next {
            Some((next, from)) if *next == now_is => at.duration_since(*from) >= HOLD,
            _ => {
                self.next = Some((now_is.clone(), at));
                false
            }
        };
        // The first of a turn, the last, and being stopped are said at once.
        if held || self.step == Step::default() || now_is == Step::default() || now_is.lead == "Stopping" {
            self.step = now_is;
            self.since = since;
            self.next = None;
        }
    }
}

/// What is loading right now and how far along it is: an expert, or the
/// delegator. No figure for one that cannot say, which an MLX model cannot.
pub fn loading(state: &State) -> Option<(String, Option<f64>)> {
    if let Some(e) = state.experts.iter().find(|e| e.phase == "loading") {
        return Some((e.name.clone(), (e.progress >= 0.0).then_some(e.progress)));
    }
    let share = state.raw.get("delegator_progress")?.as_f64()?;
    Some(("Delegator".to_string(), (share >= 0.0).then_some(share)))
}

/// A load, as the line over the box says it: how far along it is and whose, or
/// what is going on where nothing says how far. A runtime that builds itself
/// for this card on its first start takes a minute or two, and says so.
pub fn load_line(state: &State) -> Option<(String, String)> {
    let (name, share) = loading(state)?;
    if let Some(share) = share {
        return Some((format!("Loading {}", chrome::percent(share)), name));
    }
    if state.mood == "loading" && !state.status.is_empty() {
        let (what, more) = state.status.split_once(", ").unwrap_or((&state.status, ""));
        return Some((text::capitalized(what), more.to_string()));
    }
    Some(("Loading".to_string(), name))
}

/// Who has the turn still arriving: the delegator while it chooses, then the
/// expert it chose. Read from the state rather than the turn, since an expert
/// can hand the turn to another partway through.
fn who<'a>(state: &'a State, turn: &Turn) -> Option<&'a Expert> {
    if state.mood == "routing" {
        return None;
    }
    let linked = state.raw.get("linked").and_then(|v| v.as_str()).unwrap_or("");
    let id = if linked.is_empty() { turn.route.as_ref().map_or("", |r| r.expert.as_str()) } else { linked };
    state.expert(id)
}

/// The line above where the reply will be, from the moment the prompt is
/// sent: who has it, then what it is doing, to what, how much of it and for
/// how long. As liveWho and readout in ui/chat.js draw it.
pub fn header(turn: &Turn, state: &State, shown: &Shown, cols: usize) -> Line<'static> {
    let expert = who(state, turn);
    let name = expert.map_or("Delegator".to_string(), |e| e.name.clone());
    let head = vec![Span::styled("◆ ", theme::lit()), Span::styled(name, theme::bold(theme::lit()))];

    // A load comes first: nothing else happens on that seat until it is in.
    let load = match expert {
        Some(e) if e.phase == "loading" => Some((e.progress >= 0.0).then_some(e.progress)),
        Some(_) => None,
        None => state.raw.get("delegator_progress").and_then(|v| v.as_f64()).map(|p| (p >= 0.0).then_some(p)),
    };
    let step = &shown.step;
    let live = state.activity.as_ref().filter(|a| a.kind == step.kind && a.detail == step.detail);
    let (label, detail) = if load.is_some() { ("Loading", "") } else { (step.label.as_str(), step.detail.as_str()) };

    // What is measured keeps its width, so that nothing after it moves.
    let mut tail: Vec<Span<'static>> = Vec::new();
    let mut measure = |said: String, cells: usize| tail.push(Span::styled(format!("  {}", text::pad(&said, cells.max(width(&said)))), theme::dim()));
    if let Some(share) = load.unwrap_or_else(|| live.and_then(|a| a.progress)) {
        measure(chrome::percent(share), 4);
    }
    if let (None, Some(a)) = (load, live) {
        if a.kind == "write" && a.bytes > 0.0 {
            measure(bytes(a.bytes), 7);
        }
        if ["write", "run"].contains(&a.kind.as_str()) && a.lines > 0 {
            measure(count(a.lines, "line"), 8);
        }
    }
    if !label.is_empty() && shown.since > 0.0 {
        measure(clock((text::now() - shown.since / 1000.0).max(0.0) as u64), 3);
    }

    let mut spans = head;
    if !label.is_empty() {
        spans.push(Span::styled(format!("  {label}"), theme::text()));
    }
    let used = line_width(&spans) + line_width(&tail);
    if let Some(provider) = expert.map(|e| e.provider.as_str()).filter(|p| !p.is_empty()) {
        // Said where it leaves what is being worked on enough to be read.
        let said = format!("  answered by {provider}");
        let left = cols.saturating_sub(used + width(&said) + 1);
        if left >= width(detail).min(20) {
            tail.push(Span::styled(said, theme::faint()));
        }
    }
    // A path is cut from the left, since its end is its name, and a command
    // from the right. Either gives way before what is measured does.
    let room = cols.saturating_sub(line_width(&spans) + line_width(&tail) + 1);
    if !detail.is_empty() && room > 3 {
        let cut = if step.kind == "run" { fit(detail, room) } else { fit_left(detail, room) };
        spans.push(Span::styled(format!(" {cut}"), theme::dim()));
    }
    spans.extend(tail);
    Line::from(text::fit_spans(spans, cols))
}

/// The frame of the indicator, and its color, `ms` into it.
fn beat(ms: usize) -> (&'static str, ratatui::style::Style) {
    (SPIN[(ms / 120) % SPIN.len()], if (ms / 480) & 1 == 0 { theme::flame() } else { theme::lit() })
}

/// Something going on, as the line over the box says it: a mark that moves,
/// what it is and how far, then one short sentence, then the way to stop it.
pub fn indicator(ms: usize, lead: &str, said: &str, hint: &str, cols: usize) -> Line<'static> {
    let (mark, glow) = beat(ms);
    let hint = if hint.is_empty() { String::new() } else { format!("  {hint}") };
    let room = cols.saturating_sub(width(lead) + 4 + width(&hint));
    let mut spans = vec![Span::styled(format!("{mark} "), glow), Span::styled(lead.to_string(), theme::bold(glow))];
    if !said.is_empty() && room > 3 {
        spans.push(Span::styled(format!("  {}", fit(said, room)), theme::text()));
    }
    spans.push(Span::styled(hint, theme::faint()));
    Line::from(text::fit_spans(spans, cols))
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::{json, Value};

    fn state(v: Value) -> State {
        let mut state = State::default();
        state.apply(v);
        state
    }
    fn said(line: &Line<'_>) -> String {
        line.spans.iter().map(|s| s.content.as_ref()).collect()
    }
    fn doing(kind: &str, label: &str, detail: &str) -> Value {
        json!({"busy": true, "mood": "thinking", "linked": "a",
               "experts": [{"id": "a", "name": "Programming", "phase": "active", "provider": "Brain"}],
               "turns": [{"rev": 1, "streaming": true}],
               "activity": {"kind": kind, "label": label, "detail": detail, "since": (text::now() - 12.0) * 1000.0}})
    }

    #[test]
    fn a_step_is_shown_once_it_has_held() {
        let at = Instant::now();
        let later = |ms: u64| at + Duration::from_millis(ms);
        let mut shown = Shown::default();
        shown.follow(&state(doing("think", "Thinking", "")), at);
        assert_eq!(shown.step.said, "Working on your prompt", "the first is said at once");
        // The name of a file as it is written, a letter or two at a time.
        for (ms, name) in [(10, "s"), (90, "style"), (170, "style.css")] {
            shown.follow(&state(doing("write", "Writing", name)), later(ms));
            assert_eq!(shown.step.said, "Working on your prompt", "{name}");
        }
        shown.follow(&state(doing("write", "Writing", "style.css")), later(460));
        assert_eq!(shown.step.said, "Writing style.css");
        // A wait too short to read is never shown.
        shown.follow(&state(doing("read", "Waiting", "")), later(500));
        shown.follow(&state(doing("write", "Writing", "style.css")), later(600));
        assert_eq!(shown.step.said, "Writing style.css");
        shown.follow(&state(json!({"busy": false})), later(610));
        assert_eq!(shown.step, Step::default());
    }

    #[test]
    fn a_step_goes_with_whoever_was_doing_it() {
        let at = Instant::now();
        let mut shown = Shown::default();
        let mut v = doing("route", "Choosing an expert", "");
        v["mood"] = json!("routing");
        shown.follow(&state(v), at);
        assert_eq!(shown.step.label, "Choosing an expert");
        let s = state(doing("read", "Waiting", ""));
        shown.follow(&s, at + Duration::from_millis(5));
        assert!(said(&header(&s.turns[0], &s, &shown, 100)).starts_with("◆ Programming  Waiting"));
        // The reply has no name of its own from the engine.
        let s = state(json!({"busy": true, "mood": "talking", "experts": [{"id": "a", "name": "Programming"}], "linked": "a", "turns": [{"rev": 1, "streaming": true}]}));
        shown.follow(&s, at + Duration::from_millis(400));
        shown.follow(&s, at + Duration::from_millis(700));
        assert_eq!(said(&header(&s.turns[0], &s, &shown, 100)), "◆ Programming  Answering");
    }

    #[test]
    fn the_words_of_a_step_are_one_short_sentence() {
        let of = |v: Value| step(&state(v)).said;
        assert_eq!(of(doing("run", "Running", "npm test\nand more")), "Running npm test and more");
        assert_eq!(of(doing("read", "Waiting", "")), "Waiting for Brain");
        assert_eq!(of(doing("read", "Reading the prompt", "")), "Reading the prompt");
        assert_eq!(of(doing("route", "Choosing an expert", "")), "Choosing an expert");
        assert_eq!(of(json!({"busy": true, "mood": "talking"})), "Writing the answer");
        assert_eq!(step(&state(json!({"busy": true, "status": "stopping"}))).lead, "Stopping");
        assert_eq!(step(&state(json!({"busy": false}))), Step::default());
        let mut v = doing("think", "Thinking", "");
        v["turns"][0]["actions"] = json!([{"summary": "read a"}]);
        assert_eq!(of(v), "Deciding the next step");
    }

    #[test]
    fn the_header_says_who_and_what_and_how_much() {
        let mut v = doing("write", "Writing", "src/index.html");
        v["activity"]["bytes"] = json!(3174);
        v["activity"]["lines"] = json!(84);
        let mut state = state(v);
        let mut shown = Shown::default();
        shown.follow(&state, Instant::now());
        let line = said(&header(&state.turns[0], &state, &shown, 100));
        assert_eq!(line, "◆ Programming  Writing src/index.html  3.1 KB   84 lines  12s  answered by Brain");
        // Narrow, who answers goes first, and then the start of the path.
        let line = said(&header(&state.turns[0], &state, &shown, 62));
        assert_eq!(line, "◆ Programming  Writing src/index.html  3.1 KB   84 lines  12s");
        let line = said(&header(&state.turns[0], &state, &shown, 56));
        assert!(line.contains(" …") && line.contains("html") && line.contains("84 lines"), "{line}");
        for cols in 4..90 {
            assert!(width(&said(&header(&state.turns[0], &state, &shown, cols))) <= cols);
        }
        // While it chooses, the delegator.
        state.mood = "routing".into();
        assert!(said(&header(&state.turns[0], &state, &shown, 100)).starts_with("◆ Delegator"));
    }

    #[test]
    fn a_load_says_how_far_along_it_is_beside_the_name() {
        let mut v = doing("read", "Reading the prompt", "");
        v["experts"][0]["phase"] = json!("loading");
        v["experts"][0]["progress"] = json!(0.42);
        let s = state(v.clone());
        let mut shown = Shown::default();
        shown.follow(&s, Instant::now());
        assert!(said(&header(&s.turns[0], &s, &shown, 100)).starts_with("◆ Programming  Loading  42%   12s"));
        v["experts"][0]["progress"] = json!(-1.0);
        let s = state(v);
        assert!(said(&header(&s.turns[0], &s, &shown, 100)).starts_with("◆ Programming  Loading  12s"));
    }

    #[test]
    fn what_is_loading_is_found_wherever_it_is() {
        let e = |p: f64| json!({"experts": [{"id": "a", "name": "Programming", "phase": "loading", "progress": p}]});
        assert_eq!(loading(&state(e(0.42))), Some(("Programming".to_string(), Some(0.42))));
        assert_eq!(loading(&state(e(-1.0))), Some(("Programming".to_string(), None)));
        assert_eq!(loading(&state(json!({"delegator_progress": 0.5}))), Some(("Delegator".to_string(), Some(0.5))));
        assert_eq!(loading(&state(json!({"delegator_progress": -1}))), Some(("Delegator".to_string(), None)));
        assert_eq!(loading(&state(json!({"experts": []}))), None);
    }

    #[test]
    fn a_load_nothing_measures_says_what_is_going_on() {
        let line = |mood: &str, status: &str, p: f64| {
            load_line(&state(json!({"mood": mood, "status": status,
                "experts": [{"id": "a", "name": "Programming", "phase": "loading", "progress": p}]})))
        };
        let is = |lead: &str, said: &str| Some((lead.to_string(), said.to_string()));
        assert_eq!(line("loading", "swapping in Programming", 0.42), is("Loading 42% ", "Programming"));
        assert_eq!(
            line("loading", "setting up vLLM for this card, a minute or two", -1.0),
            is("Setting up vLLM for this card", "a minute or two")
        );
        assert_eq!(line("loading", "starting Qwen3-0.6B on vLLM", -1.0), is("Starting Qwen3-0.6B on vLLM", ""));
        assert_eq!(line("loading", "", -1.0), is("Loading", "Programming"));
        assert_eq!(line("thinking", "ready", -1.0), is("Loading", "Programming"));
        assert_eq!(load_line(&state(json!({"experts": []}))), None);
    }
}
