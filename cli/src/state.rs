// SPDX-License-Identifier: MIT
//! What the engine says is going on, as it is pushed.

use crate::text::{clean, is_plain, one_line};
use serde_json::Value;
use std::collections::HashMap;
use std::rc::Rc;

pub fn s(v: &Value, key: &str) -> String {
    v.get(key).and_then(Value::as_str).unwrap_or("").to_string()
}
pub fn n(v: &Value, key: &str) -> f64 {
    v.get(key).and_then(Value::as_f64).unwrap_or(0.0)
}
pub fn b(v: &Value, key: &str) -> bool {
    v.get(key).and_then(Value::as_bool).unwrap_or(false)
}
/// A value by a dotted path.
pub fn at<'a>(v: &'a Value, path: &str) -> Option<&'a Value> {
    path.split('.').try_fold(v, |node, key| node.get(key))
}
/// The list under `key`, or none of anything.
pub fn list<'a>(v: &'a Value, key: &str) -> &'a [Value] {
    v.get(key).and_then(Value::as_array).map_or(&[], Vec::as_slice)
}
/// The words in the list under `key`.
pub fn words(v: &Value, key: &str) -> Vec<String> {
    list(v, key).iter().filter_map(|x| x.as_str().map(str::to_string)).collect()
}

/// `patch` over `into`, object by object. Anything else replaces, a list
/// too: how the engine reads a change to the settings.
pub fn merge(into: &mut Value, patch: &Value) {
    match (into, patch) {
        (Value::Object(into), Value::Object(patch)) => {
            for (key, value) in patch {
                merge(into.entry(key.clone()).or_insert(Value::Null), value);
            }
        }
        (into, patch) => *into = patch.clone(),
    }
}

/// An expert's name as it is written after a slash: "tax-law".
pub fn slug(name: &str) -> String {
    name.to_lowercase().split_whitespace().collect::<Vec<_>>().join("-")
}

#[derive(Clone, Default)]
pub struct Action {
    pub summary: String,
    pub body: String,
    pub language: String,
    pub picture: String,
    /// How much had been thought when this happened, in bytes.
    pub thought_at: Option<usize>,
}

impl Action {
    fn parse(v: &Value) -> Action {
        Action {
            summary: clean(&s(v, "summary")),
            body: clean(&s(v, "body")),
            language: s(v, "language"),
            picture: s(v, "picture"),
            thought_at: v.get("thought_at").and_then(Value::as_u64).map(|m| m as usize),
        }
    }
}

#[derive(Clone, Default)]
pub struct Route {
    pub expert: String,
    pub source: String,
}

#[derive(Clone, Default)]
pub struct Attached {
    pub name: String,
    pub label: String,
}

#[derive(Clone, Default)]
pub struct Turn {
    pub rev: u64,
    pub prompt: String,
    pub reply: String,
    pub streaming: bool,
    pub canceled: bool,
    /// Cut off by Crucible closing, and kept as far as it had got.
    pub interrupted: bool,
    pub failed: bool,
    pub tps: f64,
    pub prompt_tokens: f64,
    pub output_tokens: f64,
    pub load_ms: f64,
    pub route: Option<Route>,
    pub actions: Vec<Action>,
    pub attachments: Vec<Attached>,
    /// The thinking, in the order it happened: what came before each action,
    /// then what came after the last.
    pub thoughts: Vec<String>,
    /// The reply and the thinking as they were sent. What a push adds goes on
    /// the end of these, and they are cleaned again from here when an escape
    /// code is cut in two by the end of one.
    raw_reply: String,
    raw_reasoning: String,
    /// Whether nothing in the reply so far needed cleaning.
    plain: bool,
}

/// The reasoning, cut where each action happened. A turn saved before the
/// engine kept that has it all in front of the first action.
fn split_thoughts(raw: &str, actions: &[Action]) -> Vec<String> {
    if actions.iter().all(|a| a.thought_at.is_none()) {
        let mut out = vec![clean(raw)];
        out.resize(actions.len() + 1, String::new());
        return out;
    }
    let mut out = Vec::with_capacity(actions.len() + 1);
    let mut from = 0;
    for action in actions {
        let mut to = action.thought_at.unwrap_or(from).clamp(from, raw.len());
        while !raw.is_char_boundary(to) {
            to += 1;
        }
        out.push(clean(&raw[from..to]));
        from = to;
    }
    out.push(clean(&raw[from..]));
    out
}

impl Turn {
    fn parse(v: &Value) -> Turn {
        let mut turn = Turn {
            prompt: clean(&s(v, "prompt")),
            reply: clean(&s(v, "reply")),
            actions: list(v, "actions").iter().map(Action::parse).collect(),
            attachments: list(v, "attachments").iter().map(|a| Attached { name: one_line(&s(a, "name")), label: s(a, "label") }).collect(),
            raw_reply: s(v, "reply"),
            raw_reasoning: s(v, "reasoning"),
            ..Default::default()
        };
        turn.plain = is_plain(&turn.raw_reply);
        turn.head(v);
        turn.thoughts = split_thoughts(&turn.raw_reasoning, &turn.actions);
        turn
    }

    /// Its small parts, which come whole every time.
    fn head(&mut self, v: &Value) {
        self.rev = v.get("rev").and_then(Value::as_u64).unwrap_or(0);
        self.streaming = b(v, "streaming");
        self.canceled = b(v, "canceled");
        self.interrupted = b(v, "interrupted");
        self.failed = b(v, "failed");
        self.tps = n(v, "tokens_per_second");
        self.prompt_tokens = n(v, "prompt_tokens");
        self.output_tokens = n(v, "output_tokens");
        self.load_ms = n(v, "load_ms");
        self.route = v.get("route").map(|r| Route { expert: s(r, "expert"), source: s(r, "source") });
    }

    /// Gone as far as `v` says: the reply and the thinking with what was
    /// written since, the actions with those taken since. See PageTurns in
    /// include/crucible/api/surface.hpp.
    fn grow(&mut self, v: &Value) {
        self.head(v);
        if let Some(more) = v.get("reply_add").and_then(Value::as_str) {
            // Added as it is when there is nothing in either to clean, which
            // is nearly always, rather than the whole reply gone over again
            // for every few words.
            self.plain = self.plain && is_plain(more);
            self.raw_reply.push_str(more);
            if self.plain {
                self.reply.push_str(more);
            } else {
                self.reply = clean(&self.raw_reply);
            }
        }
        let from = v.get("actions_from").and_then(Value::as_u64);
        if let Some(from) = from {
            self.actions.truncate(from as usize);
            self.actions.extend(list(v, "actions").iter().map(Action::parse));
        }
        let more = v.get("reasoning_add").and_then(Value::as_str);
        if let Some(more) = more {
            self.raw_reasoning.push_str(more);
        }
        if more.is_some() || from.is_some() {
            self.thoughts = split_thoughts(&self.raw_reasoning, &self.actions);
        }
    }

    /// How much has been thought, for telling one drawing from another.
    pub fn thought_len(&self) -> usize {
        self.raw_reasoning.len()
    }

    pub fn has_thought(&self) -> bool {
        !self.raw_reasoning.trim().is_empty()
    }
}

/// What a turn is doing this moment: the prompt being read, a file being
/// written, a command running. See Activity in engine/state.hpp.
#[derive(Clone, Default, Debug, PartialEq)]
pub struct Activity {
    pub kind: String,
    pub label: String,
    pub detail: String,
    /// When it began, in milliseconds since the epoch.
    pub since: f64,
    /// How far along, 0 to 1, where something measures it.
    pub progress: Option<f64>,
    pub bytes: f64,
    pub lines: usize,
    pub tail: String,
    pub language: String,
}

impl Activity {
    fn parse(v: &Value) -> Option<Activity> {
        let v = v.get("activity")?;
        Some(Activity {
            kind: s(v, "kind"),
            label: one_line(&s(v, "label")),
            detail: one_line(&s(v, "detail")),
            since: n(v, "since"),
            progress: v.get("progress").and_then(Value::as_f64).filter(|p| *p >= 0.0),
            bytes: n(v, "bytes"),
            lines: n(v, "lines") as usize,
            tail: clean(&s(v, "tail")),
            language: s(v, "language"),
        })
    }
}

#[derive(Clone, Default)]
pub struct Expert {
    pub id: String,
    pub name: String,
    pub tag: String,
    pub blurb: String,
    pub phase: String,
    pub progress: f64,
    pub provider: String,
    pub model: String,
    pub default: bool,
}

impl Expert {
    /// Its model's own name, without the ending every one of them has.
    pub fn model_name(&self) -> &str {
        self.model.strip_suffix(".gguf").unwrap_or(&self.model)
    }
}

#[derive(Clone, Default, PartialEq)]
pub struct PendingEdit {
    pub path: String,
    pub before: String,
    pub after: String,
}

/// The newest push, with its turns put back whole.
#[derive(Default)]
pub struct State {
    pub raw: Value,
    pub turns: Vec<Rc<Turn>>,
    pub experts: Vec<Expert>,
    /// What every expert seen was called: a turn answered by one that has
    /// gone since still says who it was.
    names: HashMap<String, String>,
    pub activity: Option<Activity>,
    pub pending_edit: Option<PendingEdit>,
    pub bench: Option<Value>,
    pub busy: bool,
    pub mood: String,
    pub status: String,
}

impl State {
    /// Take in a push. False when it names a turn this does not have, after a
    /// push was missed say: the transcript stays as it was, and the engine is
    /// to be asked for every turn whole ("page.resend").
    pub fn apply(&mut self, mut v: Value) -> bool {
        // The large parts left out as the same as last time.
        let same = words(&v, "same");
        if !same.iter().any(|x| x == "pending_edit") {
            self.pending_edit = v.get("pending_edit").map(|e| PendingEdit {
                path: one_line(&s(e, "path")),
                before: clean(&s(e, "before")),
                after: clean(&s(e, "after")),
            });
        }
        if !same.iter().any(|x| x == "bench") {
            self.bench = v.get("bench").cloned();
        }
        let whole = match v.get_mut("turns").map(Value::take) {
            Some(Value::Array(list)) => self.put_back(list),
            _ => true,
        };
        self.experts = list(&v, "experts")
            .iter()
            .map(|e| Expert {
                id: s(e, "id"),
                name: one_line(&s(e, "name")),
                tag: s(e, "tag"),
                blurb: clean(&s(e, "blurb")),
                phase: s(e, "phase"),
                progress: n(e, "progress"),
                provider: s(e, "provider"),
                model: s(e, "model"),
                default: b(e, "default"),
            })
            .collect();
        for e in &self.experts {
            if self.names.get(&e.id) != Some(&e.name) {
                self.names.insert(e.id.clone(), e.name.clone());
            }
        }
        self.activity = Activity::parse(&v);
        self.busy = b(&v, "busy");
        self.mood = s(&v, "mood");
        self.status = clean(&s(&v, "status"));
        self.raw = v;
        whole
    }

    /// The turns of a push: each whole, or a stub naming one that is here
    /// already, or what one that is here has added since. Nothing is touched
    /// when one of them is not here.
    fn put_back(&mut self, list: Vec<Value>) -> bool {
        let known: HashMap<u64, usize> = self.turns.iter().enumerate().filter(|(_, t)| t.rev != 0).map(|(i, t)| (t.rev, i)).collect();
        let named = |one: &Value| -> Option<u64> {
            if b(one, "stub") {
                one.get("rev").and_then(Value::as_u64)
            } else {
                one.get("from").and_then(Value::as_u64)
            }
        };
        if list.iter().filter_map(named).any(|rev| !known.contains_key(&rev)) {
            return false;
        }
        // Taken out of the old list rather than shared with it, so that the
        // one still arriving is added to where it is and not copied whole.
        let mut old: Vec<Option<Rc<Turn>>> = std::mem::take(&mut self.turns).into_iter().map(Some).collect();
        for one in &list {
            let kept = named(one).and_then(|rev| known.get(&rev)).and_then(|i| old[*i].take());
            self.turns.push(match kept {
                Some(turn) if b(one, "stub") => turn,
                Some(mut turn) => {
                    Rc::make_mut(&mut turn).grow(one);
                    turn
                }
                None => Rc::new(Turn::parse(one)),
            });
        }
        true
    }

    pub fn expert(&self, id: &str) -> Option<&Expert> {
        self.experts.iter().find(|e| e.id == id)
    }

    pub fn expert_name(&self, id: &str) -> String {
        self.expert(id).map(|e| &e.name).or_else(|| self.names.get(id)).cloned().unwrap_or_else(|| id.to_string())
    }

    /// The expert that goes by `name`: its id, its name as it is written after
    /// a slash, or its tag.
    pub fn expert_named(&self, name: &str) -> Option<String> {
        let wanted = name.to_lowercase();
        let is = |e: &&Expert| e.id.to_lowercase() == wanted || slug(&e.name) == wanted || (!e.tag.is_empty() && e.tag.to_lowercase() == wanted);
        self.experts.iter().find(is).map(|e| e.id.clone())
    }

    /// The experts a prompt can be sent to straight: every seat with a model.
    pub fn seated(&self) -> impl Iterator<Item = &Expert> {
        self.experts.iter().filter(|e| e.phase != "unconfigured")
    }

    /// Who has the prompt right now, or who last did.
    pub fn expert_now(&self) -> Option<&Expert> {
        let id = self
            .raw
            .get("linked")
            .and_then(Value::as_str)
            .or_else(|| self.raw.get("resident").and_then(Value::as_str))?;
        self.expert(id)
    }

    /// The folder being worked in, or empty.
    pub fn root(&self) -> String {
        self.raw.get("project").map(|p| s(p, "root")).unwrap_or_default()
    }

    pub fn project_display(&self) -> String {
        let Some(project) = self.raw.get("project") else { return String::new() };
        if b(project, "open") {
            let shown = s(project, "display");
            if shown.is_empty() { s(project, "root") } else { shown }
        } else {
            s(project, "scratch_display")
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn parse(v: Value) -> Turn {
        Turn::parse(&v)
    }

    #[test]
    fn thinking_is_cut_where_each_action_happened() {
        let turn = parse(json!({
            "reasoning": "first.\n\nsecond.\n\nthird.",
            "actions": [{"summary": "read a", "thought_at": 6}, {"summary": "ran b", "thought_at": 15}],
        }));
        let parts: Vec<&str> = turn.thoughts.iter().map(|t| t.trim()).collect();
        assert_eq!(parts, vec!["first.", "second.", "third."]);
    }

    #[test]
    fn nothing_before_the_first_action_stays_nothing() {
        let turn = parse(json!({"reasoning": "after it", "actions": [{"summary": "read a", "thought_at": 0}]}));
        assert_eq!(turn.thoughts, vec!["".to_string(), "after it".to_string()]);
    }

    #[test]
    fn a_turn_saved_before_the_marks_has_its_thinking_first() {
        let turn = parse(json!({"reasoning": "all of it", "actions": [{"summary": "read a"}, {"summary": "b"}]}));
        assert_eq!(turn.thoughts, vec!["all of it".to_string(), String::new(), String::new()]);
    }

    #[test]
    fn a_mark_inside_a_character_does_not_panic() {
        let turn = parse(json!({"reasoning": "héllo", "actions": [{"summary": "a", "thought_at": 2}]}));
        assert_eq!(turn.thoughts.concat(), "héllo");
    }

    #[test]
    fn a_turn_is_put_back_from_what_it_adds() {
        let mut state = State::default();
        assert!(state.apply(json!({"turns": [
            {"rev": 1, "prompt": "one", "reply": "done"},
            {"rev": 2, "prompt": "two", "reply": "Here", "reasoning": "hm", "streaming": true, "route": {"expert": "a"}},
        ]})));
        assert!(state.apply(json!({"turns": [
            {"rev": 1, "stub": true},
            {"rev": 5, "from": 2, "reply_add": " it is", "reasoning_add": ", yes", "streaming": true,
             "actions_from": 0, "actions": [{"summary": "wrote a.py", "thought_at": 7}]},
        ]})));
        let turn = &state.turns[1];
        assert_eq!((turn.rev, turn.prompt.as_str(), turn.reply.as_str()), (5, "two", "Here it is"));
        assert_eq!(turn.thoughts, vec!["hm, yes".to_string(), String::new()]);
        assert_eq!(turn.actions[0].summary, "wrote a.py");
        assert!(turn.route.is_none(), "its small parts are as they are now");
        assert_eq!(state.turns[0].reply, "done");
        // What it adds next goes on the end of that, and an action it had stays.
        assert!(state.apply(json!({"turns": [
            {"rev": 1, "stub": true},
            {"rev": 6, "from": 5, "reasoning_add": " more", "actions_from": 1, "actions": [{"summary": "ran it", "thought_at": 12}]},
        ]})));
        let turn = &state.turns[1];
        assert_eq!(turn.actions.len(), 2);
        assert_eq!(turn.thoughts, vec!["hm, yes".to_string(), " more".to_string(), String::new()]);
        assert!(!turn.streaming);
    }

    #[test]
    fn an_escape_code_cut_in_two_by_a_push_is_still_taken_out() {
        let mut state = State::default();
        state.apply(json!({"turns": [{"rev": 1, "reply": "a\u{1b}[3"}]}));
        state.apply(json!({"turns": [{"rev": 2, "from": 1, "reply_add": "1mred"}]}));
        assert_eq!(state.turns[0].reply, "ared");
        state.apply(json!({"turns": [{"rev": 3, "from": 2, "reply_add": " and on"}]}));
        assert_eq!(state.turns[0].reply, "ared and on");
    }

    #[test]
    fn a_turn_it_does_not_know_leaves_the_transcript_and_says_so() {
        let mut state = State::default();
        state.apply(json!({"turns": [{"rev": 1, "prompt": "one"}], "busy": false}));
        assert!(!state.apply(json!({"turns": [{"rev": 1, "stub": true}, {"rev": 9, "stub": true}], "busy": true})));
        assert_eq!(state.turns.len(), 1);
        assert_eq!(state.turns[0].prompt, "one");
        assert!(state.busy, "everything else in the push is taken");
        assert!(!state.apply(json!({"turns": [{"rev": 10, "from": 9, "reply_add": "x"}]})));
        // Whole again, once it was asked for.
        assert!(state.apply(json!({"turns": [{"rev": 1, "prompt": "one"}, {"rev": 10, "prompt": "two"}]})));
        assert_eq!(state.turns.len(), 2);
    }

    #[test]
    fn what_was_left_out_as_the_same_is_kept() {
        let mut state = State::default();
        state.apply(json!({"pending_edit": {"path": "a", "before": "", "after": "x"}, "bench": {"running": true}}));
        state.apply(json!({"same": ["pending_edit", "bench"]}));
        assert_eq!(state.pending_edit.as_ref().unwrap().after, "x");
        assert!(state.bench.is_some());
        state.apply(json!({}));
        assert!(state.pending_edit.is_none() && state.bench.is_none());
    }

    #[test]
    fn what_a_turn_is_doing_is_read() {
        let mut state = State::default();
        state.apply(json!({"activity": {"kind": "write", "label": "Writing", "detail": "a\nb.py", "since": 5, "bytes": 2048, "lines": 3, "tail": "x\u{1b}[0m"}}));
        let doing = state.activity.clone().unwrap();
        assert_eq!((doing.detail.as_str(), doing.lines, doing.tail.as_str(), doing.progress), ("a b.py", 3, "x", None));
        state.apply(json!({"activity": {"kind": "read", "progress": 0.5}}));
        assert_eq!(state.activity.as_ref().unwrap().progress, Some(0.5));
        state.apply(json!({}));
        assert_eq!(state.activity, None);
    }
}
