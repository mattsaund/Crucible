// SPDX-License-Identifier: MIT
//! How hard a model thinks, and whether it thinks at all: what can be asked
//! of the one prompts go to, decided as the app's box decides it
//! (effortPicker and thinkingSwitch in ui/chat.js).
//!
//! With an expert chosen, exactly what its model takes is offered: GPT OSS's
//! three levels, Claude's five, none for a model with no effort to set, and a
//! switch only where thinking can be switched. What is chosen is that
//! expert's own. With the delegator, it is the box's, which every expert
//! without one of its own is given as the nearest level it takes.

use crate::app::App;
use crate::state::{b, list, s, words};
use serde_json::{json, Value};
use std::collections::HashMap;
use std::time::{Duration, Instant};

/// The effort scale from least to most, and what each is called.
pub const SCALE: [(&str, &str); 6] =
    [("minimal", "Minimal"), ("low", "Low"), ("medium", "Medium"), ("high", "High"), ("xhigh", "Extra high"), ("max", "Max")];

/// An answer that was not settled, a provider that did not answer or has no
/// key yet, is asked for again after this long.
const AGAIN: Duration = Duration::from_secs(30);

/// The experts prompts do not go to are asked about this long after the
/// start, when what is on screen first has been seen to.
const AHEAD: Duration = Duration::from_millis(1200);

pub fn effort_name(level: &str) -> &str {
    SCALE.iter().find(|(id, _)| *id == level).map_or(level, |(_, name)| *name)
}

fn rank(level: &str) -> Option<usize> {
    SCALE.iter().position(|(id, _)| *id == level)
}

/// What one model takes: a reasoning.profile answer.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Profile {
    pub levels: Vec<String>,
    /// "none", "always" or "optional".
    pub thinking: String,
    pub thinks_unasked: bool,
    /// The level it uses when none is asked for, where that is known.
    pub standard: String,
    pub settled: bool,
}

impl Profile {
    fn parse(v: &Value) -> Profile {
        Profile {
            levels: words(v, "levels"),
            thinking: s(v, "thinking"),
            thinks_unasked: v.get("thinks_unasked").and_then(Value::as_bool) != Some(false),
            standard: s(v, "standard"),
            settled: v.get("settled").and_then(Value::as_bool) != Some(false),
        }
    }

    /// The box's own, for the delegator: the whole scale, and a switch.
    fn of_box() -> Profile {
        Profile {
            levels: SCALE.iter().map(|(id, _)| (*id).to_string()).collect(),
            thinking: "optional".into(),
            thinks_unasked: true,
            standard: String::new(),
            settled: true,
        }
    }
}

/// The level `wanted` comes to on a model that takes `levels`: itself when it
/// is one of them, else the nearest on the scale, the higher of two as near.
/// What the engine does with it (reasoning::nearest), so that what is shown
/// is what will be sent.
pub fn nearest(levels: &[String], wanted: &str) -> String {
    if levels.iter().any(|l| l == wanted) {
        return wanted.to_string();
    }
    let Some(asked) = rank(wanted) else { return String::new() };
    levels
        .iter()
        .filter_map(|l| rank(l).map(|r| (r.abs_diff(asked), std::cmp::Reverse(r), l)))
        .min_by_key(|(gap, higher, _)| (*gap, *higher))
        .map(|(_, _, l)| l.clone())
        .unwrap_or_default()
}

/// Whether the model with `profile` thinks: the expert's own switch, else the
/// box's, else what it does unasked.
pub fn thinks(profile: &Profile, own: &str, of_box: &str) -> bool {
    match profile.thinking.as_str() {
        "" | "none" => false,
        "always" => true,
        _ => {
            let set = if own.is_empty() { of_box } else { own };
            if set.is_empty() { profile.thinks_unasked } else { set == "on" }
        }
    }
}

/// What /effort shows for where prompts go now.
#[derive(Clone, Debug, PartialEq)]
pub struct Effort {
    pub levels: Vec<String>,
    /// The level chosen here, or empty for Default.
    pub own: String,
    /// What Default comes to, when that is known.
    pub fallback: String,
    /// The level that will be asked for, or empty when it is not known.
    pub effective: String,
}

pub fn effort_of(profile: &Profile, target: &str, own: &str, of_box: &str) -> Effort {
    let fallback = match nearest(&profile.levels, of_box) {
        level if !target.is_empty() && !level.is_empty() => level,
        _ => profile.standard.clone(),
    };
    let effective = if own.is_empty() {
        fallback.clone()
    } else {
        match nearest(&profile.levels, own) {
            level if level.is_empty() => own.to_string(),
            level => level,
        }
    };
    // A level its model does not take, chosen before the model changed, is
    // the nearest one it does.
    let own = if own.is_empty() || profile.levels.iter().any(|l| l == own) { own.to_string() } else { nearest(&profile.levels, own) };
    Effort { levels: profile.levels.clone(), own, fallback, effective }
}

enum Asked {
    Now,
    At(Instant),
}

/// The profiles that have been asked for, by expert, model and provider: a
/// change of any is a different question.
#[derive(Default)]
pub struct Profiles {
    known: HashMap<String, Profile>,
    asked: HashMap<String, Asked>,
    /// How many times they have all been forgotten. An answer to a question
    /// asked before that is not kept.
    round: u32,
    /// When the experts were last gone through with nothing left to ask. It
    /// is not done again after every key.
    none_due: Option<Instant>,
}

impl Profiles {
    /// Ask again what every model takes: a provider's key or address changed.
    pub fn forget(&mut self) {
        self.known.clear();
        self.asked.clear();
        self.round += 1;
    }
}

fn seat<'a>(app: &'a App, id: &str) -> Option<&'a Value> {
    list(&app.config, "experts").iter().find(|e| s(e, "id") == id)
}

fn key_of(app: &App, id: &str) -> String {
    let live = app.state.expert(id);
    let set = |key: &str| seat(app, id).map(|x| s(x, key)).unwrap_or_default();
    let provider_id = set("provider");
    let provider = list(&app.config, "providers").iter().find(|p| s(p, "id") == provider_id);
    let field = |key: &str| provider.map(|p| s(p, key)).unwrap_or_default();
    [
        id.to_string(),
        live.map(|e| e.provider.clone()).unwrap_or_default(),
        live.map(|e| e.model.clone()).unwrap_or_default(),
        field("kind"),
        field("base_url"),
        field("api_key"),
        if provider.is_some_and(|p| b(p, "has_key")) { "key".into() } else { String::new() },
        // A runtime that renders the model's template itself can switch less of it.
        set("runtime"),
        app.config["runtimes"].to_string(),
    ]
    .join("|")
}

/// What the model prompts go to now takes, or None while it is first asked.
pub fn profile(app: &App) -> Option<Profile> {
    match app.route_target() {
        None => Some(Profile::of_box()),
        Some(id) => app.profiles.known.get(&key_of(app, &id)).cloned(),
    }
}

/// Whether the profile with this key is to be asked for: when it is not known,
/// or was not settled a while ago.
fn due(app: &App, key: &str) -> bool {
    match (app.profiles.known.get(key), app.profiles.asked.get(key)) {
        (_, Some(Asked::Now)) => false,
        (None, _) => true,
        (Some(known), Some(Asked::At(when))) => !known.settled && when.elapsed() > AGAIN,
        (Some(known), None) => !known.settled,
    }
}

/// Ask for the profile of where prompts go, and a moment after the start for
/// every expert's with a model here, so that what one takes is known when it
/// is picked. Not a provider's, which is a request to somebody's server for
/// what nobody has asked to see. Called after everything that happens, and
/// asks for each once.
pub fn follow(app: &mut App) {
    if app.config.is_null() {
        return;
    }
    if let Some(id) = app.route_target() {
        let key = key_of(app, &id);
        if due(app, &key) {
            ask(app, key, id);
        }
    }
    // The others one at a time, each a file to be opened. All at once, the
    // engine would have a list of models to answer behind every one of them.
    let waiting = app.profiles.asked.values().any(|asked| matches!(asked, Asked::Now));
    if waiting || app.born.elapsed() < AHEAD || app.profiles.none_due.is_some_and(|at| at.elapsed() < AHEAD) {
        return;
    }
    let here = app.state.seated().filter(|e| e.provider.is_empty() && e.phase != "missing");
    let next = here.map(|e| (key_of(app, &e.id), e.id.clone())).find(|(key, _)| due(app, key));
    match next {
        Some((key, id)) => ask(app, key, id),
        None => app.profiles.none_due = Some(Instant::now()),
    }
}

fn ask(app: &mut App, key: String, id: String) {
    app.profiles.asked.insert(key.clone(), Asked::Now);
    let round = app.profiles.round;
    app.call("reasoning.profile", json!({"expert": id}), move |app, result| {
        if app.profiles.round != round {
            return;
        }
        let got = match result {
            Ok(v) => Profile::parse(&v),
            Err(_) => app.profiles.known.get(&key).cloned().unwrap_or(Profile { thinking: "none".into(), ..Default::default() }),
        };
        app.profiles.known.insert(key.clone(), got);
        app.profiles.asked.insert(key, Asked::At(Instant::now()));
    });
}

/// What the expert `id` has set of its own, or the box when it is empty.
fn setting(app: &App, id: &str) -> (String, String) {
    let of_box = |key: &str| s(&app.state.raw, key);
    if id.is_empty() {
        return (of_box("reasoning_effort"), of_box("thinking"));
    }
    seat(app, id).map(|x| (s(x, "effort"), s(x, "thinking"))).unwrap_or_default()
}

/// The effort where prompts go now. None for a model that takes none, and
/// while that is being found out.
pub fn effort(app: &App) -> Option<Effort> {
    let target = app.route_target().unwrap_or_default();
    let profile = profile(app)?;
    if profile.levels.is_empty() {
        return None;
    }
    let (own, _) = setting(app, &target);
    Some(effort_of(&profile, &target, &own, &s(&app.state.raw, "reasoning_effort")))
}

/// Whether it thinks, and whether that can be changed. None where there is
/// nothing to say: a model that never does.
pub fn thinking(app: &App) -> Option<(bool, bool)> {
    let target = app.route_target().unwrap_or_default();
    let profile = profile(app)?;
    if profile.thinking.is_empty() || profile.thinking == "none" {
        return None;
    }
    let (_, own) = setting(app, &target);
    let on = thinks(&profile, if target.is_empty() { "" } else { &own }, &s(&app.state.raw, "thinking"));
    Some((on, profile.thinking == "optional"))
}

/// Set what one expert has of its own: said at once on screen, and written
/// behind it.
fn set_seat(app: &mut App, id: &str, key: &str, value: &str) {
    if let Some(seats) = app.config.get_mut("experts").and_then(Value::as_array_mut) {
        if let Some(seat) = seats.iter_mut().find(|e| s(e, "id") == id) {
            seat[key] = json!(value);
        }
    }
    let mut params = json!({"id": id});
    params[key] = json!(value);
    app.call("expert.reasoning", params, |app, result| {
        if let Err(error) = result {
            app.fail(&error);
        }
        app.reload_config();
    });
}

pub fn set_effort(app: &mut App, level: &str) {
    match app.route_target() {
        Some(id) => set_seat(app, &id, "effort", level),
        None => {
            app.state.raw["reasoning_effort"] = json!(level);
            app.configure(json!({"reasoning_effort": level}));
        }
    }
}

pub fn set_thinking(app: &mut App, on: bool) {
    match app.route_target() {
        Some(id) => set_seat(app, &id, "thinking", if on { "on" } else { "off" }),
        None => {
            // The box's goes back to each model's own way rather than to
            // "on", which would switch on the ones that only think if asked.
            let value = if on { "" } else { "off" };
            app.state.raw["thinking"] = json!(value);
            app.configure(json!({"thinking": value}));
        }
    }
}

/// In the line under the box: "High effort", "No thinking".
pub fn said(app: &App) -> Vec<String> {
    let mut out = Vec::new();
    if let Some(effort) = effort(app) {
        out.push(if effort.effective.is_empty() { "Default effort".to_string() } else { format!("{} effort", effort_name(&effort.effective)) });
    }
    if let Some((on, _)) = thinking(app) {
        if !on {
            out.push("No thinking".to_string());
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn levels(of: &[&str]) -> Vec<String> {
        of.iter().map(|l| (*l).to_string()).collect()
    }

    #[test]
    fn a_level_a_model_does_not_take_is_the_nearest_it_does() {
        // As reasoning::nearest and nearestLevel in ui/chat.js have it.
        let qwen = levels(&["low", "medium", "xhigh"]);
        assert_eq!(nearest(&qwen, "medium"), "medium");
        assert_eq!(nearest(&qwen, "high"), "xhigh", "the higher of two as near");
        assert_eq!(nearest(&qwen, "minimal"), "low");
        assert_eq!(nearest(&qwen, "max"), "xhigh");
        assert_eq!(nearest(&levels(&["low", "medium", "high"]), "max"), "high");
        assert_eq!(nearest(&qwen, ""), "");
        assert_eq!(nearest(&[], "high"), "");
        assert_eq!(nearest(&qwen, "loud"), "");
    }

    #[test]
    fn thinking_is_the_experts_own_then_the_boxs_then_the_models() {
        let mut p = Profile { thinking: "optional".into(), thinks_unasked: true, ..Default::default() };
        assert!(thinks(&p, "", ""));
        assert!(!thinks(&p, "", "off"));
        assert!(thinks(&p, "on", "off"));
        assert!(!thinks(&p, "off", "on"));
        p.thinks_unasked = false;
        assert!(!thinks(&p, "", ""));
        p.thinking = "always".into();
        assert!(thinks(&p, "off", "off"));
        p.thinking = "none".into();
        assert!(!thinks(&p, "on", "on"));
    }

    #[test]
    fn default_says_what_it_comes_to() {
        let p = Profile { levels: levels(&["low", "medium", "high"]), standard: "medium".into(), ..Default::default() };
        // An expert's: the box's as near as it takes, else its model's own.
        let e = effort_of(&p, "code", "", "max");
        assert_eq!((e.fallback.as_str(), e.effective.as_str(), e.own.as_str()), ("high", "high", ""));
        assert_eq!(effort_of(&p, "code", "", "").fallback, "medium");
        assert_eq!(effort_of(&p, "code", "low", "max").effective, "low");
        // One chosen for another model is the nearest this one has.
        assert_eq!(effort_of(&p, "code", "xhigh", "").own, "high");
        // The delegator's: nothing to fall back on, so nothing is claimed.
        let e = effort_of(&Profile::of_box(), "", "", "");
        assert_eq!((e.effective.as_str(), e.levels.len()), ("", 6));
        assert_eq!(effort_of(&Profile::of_box(), "", "high", "high").effective, "high");
    }

    #[test]
    fn what_a_model_here_takes_is_known_before_it_is_picked() {
        let mut app = App::new(crate::engine::Engine::none(), "/".into(), false);
        app.state.apply(json!({"experts": [
            {"id": "a", "name": "A", "model": "a.gguf", "phase": "dormant"}, {"id": "b", "name": "B", "model": "b.gguf", "phase": "missing"},
            {"id": "c", "name": "C", "model": "gpt", "provider": "Brain", "phase": "dormant"}, {"id": "d", "name": "D", "phase": "unconfigured"},
            {"id": "e", "name": "E", "model": "e.gguf", "phase": "dormant"}]}));
        app.config = json!({"experts": [], "providers": []});
        let asked = |app: &App| app.engine.asked.iter().map(|(_, _, p)| s(p, "expert")).collect::<Vec<_>>();
        let answer = |app: &mut App| {
            let id = app.engine.asked.last().unwrap().0;
            let takes = json!({"levels": ["low"], "thinking": "none", "settled": true});
            app.handle(crate::engine::Msg::Reply(app.engine.run, id, Ok(takes)));
        };
        follow(&mut app);
        assert!(asked(&app).is_empty(), "not as it starts");
        app.born -= AHEAD * 2;
        follow(&mut app);
        follow(&mut app);
        assert_eq!(asked(&app), ["a"], "one at a time");
        answer(&mut app);
        follow(&mut app);
        answer(&mut app);
        follow(&mut app);
        follow(&mut app);
        assert_eq!(asked(&app), ["a", "e"], "each with a model that is here, once");
        // A provider's when prompts go to it, and not before.
        app.route = "c".into();
        follow(&mut app);
        assert_eq!(asked(&app), ["a", "e", "c"]);
    }

    #[test]
    fn an_answer_is_read_as_the_app_reads_it() {
        let p = Profile::parse(&json!({"levels": ["low"], "thinking": "optional", "standard": "low", "settled": false}));
        assert!(p.thinks_unasked && !p.settled);
        assert!(!Profile::parse(&json!({"thinks_unasked": false})).thinks_unasked);
    }
}
