// SPDX-License-Identifier: MIT
//! Create: making an expert of your own. A list of what has been made and
//! how far each has got; one of them in full; the recipe for another, filled
//! in on one page; and a model condensed to fewer bits. See ui/create.js.

use crate::app::{App, Screen};
use crate::bench::{self, Bench};
use crate::chrome;
use crate::form::{self, stepped, Did, Form, Kind, Row};
use crate::models;
use crate::overlay::{Item, Wanted};
use crate::screens::{self, Page};
use crate::settings::Settings;
use crate::state::{b, list as items_of, n, s, slug, words};
use crate::text::{self, ago, bytes, clock, count, pad};
use crate::theme;
use ratatui::crossterm::event::{KeyCode, KeyEvent, KeyModifiers};
use ratatui::layout::Rect;
use ratatui::text::{Line, Span};
use ratatui::Frame;
use serde_json::{json, Value};
use std::collections::HashSet;
use std::time::{Duration, Instant};

const STAGES: [(&str, &str); 4] = [("finished", "FINISHED"), ("testing", "READY TO TEST"), ("training", "TRAINING"), ("draft", "DRAFTS")];
const QUANTIZATIONS: [&str; 5] = ["Q4_K_M", "Q5_K_M", "Q6_K", "Q8_0", "F16"];
const MODELS: &[&str] = &[".gguf", ".safetensors", ".bin"];
const DATASETS: &[&str] = &[".jsonl", ".json", ".csv", ".parquet", ".txt"];
const TOOLS: &[&str] = &[".jsonl", ".json"];

/// A recipe being filled in. Nothing of it is kept until it is saved.
struct Draft {
    recipe: Value,
    /// As it was when it was opened: whether there is anything to lose.
    was: Value,
    form: Form,
    /// What it would need, for the size it was last asked about.
    fit: Option<Value>,
    asked: f64,
}

/// A model being condensed: which, what it weighs at every size, and what
/// the copy is to be.
#[derive(Default)]
struct Condense {
    /// The recipe this changes, or nothing for a new one.
    id: String,
    path: String,
    sizes: Option<Value>,
    measuring: bool,
    error: String,
    pick: String,
    name: String,
    /// Named by the person, so it stays as it is when the size changes.
    named: bool,
    purpose: String,
    form: Form,
}

#[derive(Default)]
pub struct Create {
    recipes: Option<Vec<Value>>,
    run: Option<Value>,
    form: Form,
    open: Option<String>,
    detail: Form,
    draft: Option<Box<Draft>>,
    condense: Option<Box<Condense>>,
    polling: bool,
    polled: Option<Instant>,
}

fn page(app: &mut App) -> Option<&mut Create> {
    match &mut app.screen {
        Screen::Page(Page::Create(x)) => Some(x),
        _ => None,
    }
}

impl Create {
    fn running(&self) -> bool {
        self.run.as_ref().is_some_and(|r| s(r, "phase") == "running")
    }

    fn recipe(&self, id: &str) -> Option<&Value> {
        self.recipes.iter().flatten().find(|r| s(r, "id") == id)
    }
}

// --- what is fetched --------------------------------------------------------------

pub fn entering(app: &mut App) {
    app.fetch("models");
    app.fetch("trainer");
    reload(app);
    app.call("lab.run", json!({}), |app, result| {
        if let (Some(x), Ok(run)) = (page(app), result) {
            x.run = Some(run);
        }
    });
}

fn reload(app: &mut App) {
    app.call("lab.recipes", json!({}), |app, result| match result {
        Ok(reply) => {
            if let Some(x) = page(app) {
                x.recipes = Some(items_of(&reply, "recipes").to_vec());
            }
        }
        Err(error) => app.fail(&error),
    });
}

/// Follow a run while one is going. The trainer wakes the engine on every
/// step, and a long one is asked about between them.
pub fn follow(app: &mut App) {
    let Some(x) = page(app) else { return };
    if !x.running() || x.polling || x.polled.is_some_and(|t| t.elapsed() < Duration::from_millis(400)) {
        return;
    }
    x.polling = true;
    x.polled = Some(Instant::now());
    app.call("lab.run", json!({}), |app, result| {
        let Some(x) = page(app) else { return };
        x.polling = false;
        if let Ok(run) = result {
            x.run = Some(run);
            if !x.running() {
                reload(app);
                app.fetch("models");
            }
        }
    });
}

pub fn waiting(x: &Create) -> bool {
    x.running() || x.condense.as_ref().is_some_and(|c| c.measuring)
}

// --- a recipe in words ------------------------------------------------------------

fn leaf(path: &str) -> &str {
    path.rsplit(['/', '\\']).next().unwrap_or(path)
}

fn label_of(asset: &Value) -> String {
    let label = s(asset, "label");
    text::one_line(if label.is_empty() { leaf(&s(asset, "id")).to_string() } else { label }.as_str())
}

fn base_of(r: &Value) -> &Value {
    r.get("base").unwrap_or(&Value::Null)
}

fn is_condensed(r: &Value) -> bool {
    s(r, "method") == "condense"
}

fn method_of(r: &Value) -> &'static str {
    if s(r, "method") == "lora" { "LoRA" } else { "QLoRA" }
}

fn format_of(r: &Value) -> String {
    format!("{} at {}", if s(r, "format") == "mlx" { "MLX" } else { "GGUF" }, s(r, "quantization"))
}

fn rate(value: f64) -> String {
    format!("{value:.1e}")
}

fn run_of(r: &Value) -> String {
    let passes = n(r, "epochs") as usize;
    let passes = if passes == 1 { "1 pass".to_string() } else { format!("{passes} passes") };
    format!("{passes}, {} tokens of context, learning rate {}", n(r, "context"), rate(n(r, "learning_rate")))
}

/// One line of what a recipe is: its base, its method, what comes out.
fn spec_line(r: &Value) -> String {
    let mut parts = Vec::new();
    if !s(base_of(r), "id").is_empty() {
        parts.push(label_of(base_of(r)));
    }
    if is_condensed(r) {
        let from = s(r, "source_quantization");
        parts.push(format!("{} to {}", if from.is_empty() { "original".into() } else { from }, s(r, "quantization")));
        let size = if n(r, "trained_bytes") > 0.0 { n(r, "trained_bytes") } else { n(r, "export_bytes") };
        if size > 0.0 {
            parts.push(bytes(size));
        }
        return parts.join(", ");
    }
    if n(r, "parameters_b") > 0.0 {
        parts.push(models::params_label(n(r, "parameters_b")));
    }
    parts.push(method_of(r).into());
    parts.push(format!("{} {}", if s(r, "format") == "mlx" { "MLX" } else { "GGUF" }, s(r, "quantization")));
    parts.join(", ")
}

fn stage_style(stage: &str) -> ratatui::style::Style {
    match stage {
        "finished" => theme::good(),
        "training" => theme::lit(),
        "testing" => theme::flame(),
        _ => theme::dim(),
    }
}

/// The score on the records held out of training: the base's loss and then
/// the fine-tune's. During a run the second is still to come.
fn held_out(held: &Value) -> String {
    let loss = |which: &str| held.get(which).map_or(0.0, |x| n(x, "loss"));
    let (before, after) = (loss("base"), loss("tuned"));
    if before > 0.0 && after > 0.0 {
        format!("{before:.2} to {after:.2}")
    } else if !s(held, "skipped").is_empty() {
        s(held, "skipped")
    } else if before > 0.0 {
        format!("{before:.2}")
    } else {
        String::new()
    }
}

/// The loss, as a shape: it should fall and then flatten, and a glance says
/// whether it is doing either.
fn loss_curve(curve: &[f64], cols: usize) -> Vec<Line<'static>> {
    const TALL: usize = 4;
    const PARTS: [&str; 9] = [" ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"];
    if curve.len() < 2 {
        return Vec::new();
    }
    let cols = cols.clamp(8, 64).min(curve.len().max(24));
    // Each column is the mean of the steps it stands for.
    let means: Vec<f64> = (0..cols)
        .map(|x| {
            let from = x * curve.len() / cols;
            let to = ((x + 1) * curve.len() / cols).max(from + 1).min(curve.len());
            curve[from..to].iter().sum::<f64>() / (to - from) as f64
        })
        .collect();
    let high = means.iter().copied().fold(f64::MIN, f64::max);
    let low = means.iter().copied().fold(f64::MAX, f64::min);
    let range = if high > low { high - low } else { 1.0 };
    let level: Vec<usize> = means.iter().map(|mean| 1 + ((mean - low) / range * (TALL * 8 - 1) as f64).round() as usize).collect();
    let mut rows: Vec<Line<'static>> = (0..TALL)
        .rev()
        .map(|row| Line::from(Span::styled(level.iter().map(|v| PARTS[v.saturating_sub(row * 8).min(8)]).collect::<String>(), theme::flame())))
        .collect();
    let (first, last) = (curve[0], curve[curve.len() - 1]);
    rows.push(Line::from(Span::styled(format!("loss {last:.3}, started at {first:.3}"), theme::dim())));
    rows
}

// --- the list ---------------------------------------------------------------------

fn list_rows(x: &Create, cols: usize) -> Vec<Row> {
    let Some(all) = &x.recipes else { return vec![Row::note("Reading...")] };
    if all.is_empty() {
        return vec![Row::note("Nothing made yet"), Row::head(""), Row::button("@new", "New expert", ""), Row::button("@condense", "Condense a model", "Fewer bits: smaller, a little less sharp")];
    }
    let names = all.iter().map(|r| text::width(&s(r, "name"))).max().unwrap_or(0).clamp(12, (cols / 3).max(12));
    let mut rows = Vec::new();
    for (stage, title) in STAGES {
        let of: Vec<&Value> = all.iter().filter(|r| s(r, "stage") == stage).collect();
        if of.is_empty() {
            continue;
        }
        rows.push(Row::head(title));
        for r in of {
            let name = s(r, "name");
            let name = if name.is_empty() { "(unnamed)".to_string() } else { text::one_line(&name) };
            let purpose = s(r, "purpose");
            let hint = if !purpose.is_empty() { purpose } else if is_condensed(r) { "condensed copy".into() } else { "no description".into() };
            let gone = !s(r, "trained_path").is_empty() && !b(r, "trained_there");
            let mut spans = vec![Span::styled(pad(&name, names), theme::text()), Span::styled(format!("  {}", spec_line(r)), theme::dim())];
            if gone {
                spans.push(Span::styled("  file missing", theme::bad()));
            }
            let mut row = Row::line(&format!("r:{}", s(r, "id")), spans, &hint).enter("open");
            if b(r, "trained_there") {
                row = row.also('t', "test", &format!("test:{}", s(r, "id")));
            }
            rows.push(row.also('x', "delete", &format!("delete:{}", s(r, "id"))));
        }
    }
    rows
}

// --- one recipe -------------------------------------------------------------------

fn fact(rows: &mut Vec<Row>, label: &str, value: &str) {
    if !value.is_empty() {
        rows.push(Row::fact(label, value));
    }
}

fn detail_rows(x: &Create, r: &Value, app: &App, cols: usize) -> Vec<Row> {
    let condensed = is_condensed(r);
    let stage = s(r, "stage");
    let there = b(r, "trained_there");
    let purpose = s(r, "purpose");
    let mut rows = Vec::new();
    if !purpose.is_empty() {
        rows.push(Row::note(&purpose));
    }
    rows.push(Row::head("SPECS"));
    let base = base_of(r);
    if condensed {
        let from = s(r, "source_quantization");
        fact(&mut rows, "Model", &label_of(base));
        fact(&mut rows, "From", if from.is_empty() { "original" } else { &from });
        fact(&mut rows, "To", &s(r, "quantization"));
        let made = n(r, "trained_bytes");
        let size = if made > 0.0 { made } else { n(r, "export_bytes") };
        if size > 0.0 {
            fact(&mut rows, "Size", &format!("{}{}", if made > 0.0 { "" } else { "about " }, bytes(size)));
        }
        if !s(r, "runs").is_empty() {
            let (word, style) = models::fit_word(&s(r, "runs"));
            rows.push(Row::told("Runs", word, style));
        }
    } else {
        if s(base, "id").is_empty() { rows.push(Row::told("Base model", "not chosen", theme::lit())) } else { fact(&mut rows, "Base model", &label_of(base)) }
        if n(r, "parameters_b") > 0.0 {
            fact(&mut rows, "Size", &format!("{} parameters", models::params_label(n(r, "parameters_b"))));
        }
        fact(&mut rows, "Method", if method_of(r) == "LoRA" { "LoRA. Full base, more memory" } else { "QLoRA. 4-bit base, least memory" });
        let names = |key: &str| items_of(r, key).iter().map(label_of).collect::<Vec<_>>().join(", ");
        if names("data").is_empty() { rows.push(Row::told("Data", "none", theme::lit())) } else { fact(&mut rows, "Data", &names("data")) }
        fact(&mut rows, "Tools", &names("tools"));
        fact(&mut rows, "Run", &run_of(r));
        let size = n(r, "export_bytes");
        fact(&mut rows, "Export", &format!("{}{}", format_of(r), if size > 0.0 { format!(", about {}", bytes(size)) } else { String::new() }));
        let fit = r.get("fit").unwrap_or(&Value::Null);
        if n(r, "parameters_b") > 0.0 {
            rows.push(if b(fit, "known") {
                Row::told("Fits", &format!("needs {} of {}", bytes(n(fit, "needed")), bytes(n(fit, "have"))), if b(fit, "possible") { theme::text() } else { theme::bad() })
            } else {
                Row::told("Fits", "unknown", theme::dim())
            });
        }
    }
    if !s(r, "trained_path").is_empty() {
        let shown = s(r, "trained_display");
        let file = if shown.is_empty() { s(r, "trained_path") } else { shown };
        rows.push(if there { Row::fact("File", &format!("{file}, {}", bytes(n(r, "trained_bytes")))) } else { Row::told("File", &format!("{file}, not there"), theme::bad()) });
    }
    let held = r.get("held_out").unwrap_or(&Value::Null);
    let measured = b(held, "measured");
    if !condensed && (measured || !s(held, "skipped").is_empty()) {
        let worse = measured && held.get("tuned").map_or(0.0, |x| n(x, "loss")) > held.get("base").map_or(0.0, |x| n(x, "loss"));
        let more = if measured { format!(", over {} never trained on", count(n(held, "records") as usize, "record")) } else { String::new() };
        rows.push(Row::told("Held out", &format!("{}{more}", held_out(held)), if worse { theme::bad() } else if measured { theme::text() } else { theme::dim() }));
    }
    fact(&mut rows, "Started", &ago(n(r, "started_at")));
    fact(&mut rows, "Finished", &ago(n(r, "finished_at")));

    let verb = if condensed { "Condense" } else { "Start training" };
    match stage.as_str() {
        "draft" => {
            rows.push(Row::head("BEFORE IT CAN RUN"));
            let missing = words(r, "missing");
            let ready = app.data.get("trainer").is_none_or(|t| b(t, "ready"));
            rows.push(if missing.is_empty() { Row::note("Nothing missing") } else { Row::bad(&format!("Still needs {}", missing.join(", "))) });
            if !condensed && !ready {
                rows.push(Row::bad("Training is not set up"));
                rows.push(Row::button("@setup", "Set up training", ""));
            } else {
                rows.push(Row::button("@train", verb, "").disabled(!missing.is_empty()));
            }
            rows.push(Row::button("@edit", if condensed { "Change" } else { "Continue setup" }, ""));
        }
        "training" => {
            rows.push(Row::head(if condensed { "CONDENSING" } else { "TRAINING" }));
            running_rows(x, r, cols, &mut rows);
        }
        _ => {
            rows.push(Row::head(if stage == "finished" { "ON THE ROSTER" } else { "BEFORE YOU KEEP IT" }));
            rows.push(Row::button("@test", if stage == "finished" { "Test again" } else { "Test" }, if there { "" } else { "Its file is missing" }).disabled(!there));
            if there && s(r, "trained_path").to_lowercase().ends_with(".gguf") {
                let base = base_gguf(app, x, r);
                rows.push(if base.is_empty() {
                    Row::button("@base", "Get its base", &base_name(r))
                } else {
                    Row::button("@versus", "Bench against its base", "")
                });
            }
            rows.push(Row::button("@edit", "Edit", ""));
        }
    }
    rows.push(Row::button("@delete", "Delete", "").disabled(x.running() && x.run.as_ref().is_some_and(|run| s(run, "recipe") == s(r, "id"))));
    rows
}

/// What a run is doing, or how it ended.
fn running_rows(x: &Create, r: &Value, cols: usize, rows: &mut Vec<Row>) {
    let mine = x.run.as_ref().filter(|run| s(run, "recipe") == s(r, "id"));
    let phase = mine.map(|run| s(run, "phase")).unwrap_or_default();
    match (phase.as_str(), mine) {
        ("running", Some(run)) => {
            let share = n(run, "percent");
            rows.push(Row::note(&text::capitalized(&s(run, "label"))));
            let left = n(run, "seconds_left");
            let time = if left > 0.0 { format!("about {} left", clock(left as u64)) } else { format!("running for {}", clock(n(run, "seconds") as u64)) };
            rows.push(Row::bar(share, &format!("{}{time}", chrome::percent(share))));
            fact(rows, "On", &s(run, "device"));
            if n(run, "records") > 0.0 {
                fact(rows, "Data", &count(n(run, "records") as usize, "record"));
            }
            if n(run, "trainable") > 0.0 {
                fact(rows, "Adapter", &format!("{:.1}M parameters", n(run, "trainable") / 1e6));
            }
            fact(rows, "Held out", &run.get("held_out").map(held_out).unwrap_or_default());
            let curve: Vec<f64> = items_of(run, "curve").iter().filter_map(Value::as_f64).collect();
            let shape = loss_curve(&curve, cols.saturating_sub(chrome::EDGE + 2));
            if !shape.is_empty() {
                rows.push(Row::head(""));
                rows.push(Row::lines(shape));
            }
            for note in words(run, "notes") {
                rows.push(Row::note(&note));
            }
            rows.push(Row::button("@stop", "Stop the run", "It cannot be resumed"));
        }
        ("failed", Some(run)) => {
            rows.push(Row::bad(&text::capitalized(&s(run, "error"))));
            if !s(run, "hint").is_empty() {
                rows.push(Row::note(&s(run, "hint")));
            }
            let log = words(run, "log");
            if !log.is_empty() {
                let tail = &log[log.len().saturating_sub(12)..];
                rows.push(Row::lines(tail.iter().map(|l| Line::from(Span::styled(text::clean(l), theme::faint()))).collect()));
                fact(rows, "The log", &s(run, "log_file"));
            }
            rows.push(Row::button("@train", "Try again", ""));
            rows.push(Row::button("@edit", "Edit the recipe", ""));
        }
        ("canceled", _) => {
            rows.push(Row::note("Stopped. Nothing was kept."));
            rows.push(Row::button("@train", "Start again", ""));
        }
        _ => {
            // A run belongs to the program that started it, so this is what
            // one looks like after that has closed.
            let since = ago(n(r, "started_at"));
            rows.push(Row::note(&if since.is_empty() { "Not running".to_string() } else { format!("Not running. Started {since}") }));
            rows.push(Row::button("@train", "Start again", ""));
            rows.push(Row::button("@draft", "Put it back to a draft", ""));
            if !is_condensed(r) {
                rows.push(Row::button("@attach", "Trained elsewhere", "Choose the file"));
            }
        }
    }
}

fn train(app: &mut App, id: String) {
    app.call("lab.train", json!({"id": id}), |app, result| {
        if let Err(error) = result {
            app.fail(&error);
        }
        app.call("lab.run", json!({}), |app, result| {
            if let (Some(x), Ok(run)) = (page(app), result) {
                x.run = Some(run);
            }
            reload(app);
        });
    });
}

fn delete(app: &mut App, id: String) {
    let Some(r) = page(app).and_then(|x| x.recipe(&id).cloned()) else { return };
    let title = format!("Delete {}?", s(&r, "name"));
    // A condensed copy is a model among the others, and is not the recipe's
    // to take with it.
    let what = if is_condensed(&r) { "The recipe. Its file stays in the models folder." } else { "The recipe, and what it trained." };
    app.ask(&title, &[what], "Delete", "Keep", move |app, yes| {
        if !yes {
            return;
        }
        // Its checkpoints are gigabytes, which take a moment to go.
        app.say_until_done("Deleting");
        if let Some(x) = page(app) {
            x.open = None;
        }
        app.call("lab.delete", json!({"id": id}), |app, result| {
            app.unsay("Deleting");
            if let Err(error) = result {
                app.fail(&error);
            }
            reload(app);
        });
    });
}

fn test(app: &mut App, id: String) {
    let Some(r) = page(app).and_then(|x| x.recipe(&id).cloned()) else { return };
    let name = s(&r, "name");
    app.call("lab.test", json!({"id": id}), move |app, result| match result {
        Ok(_) => {
            app.testing = Some((id, name));
            app.back_to_chat();
            app.say("Testing. /keep keeps it, /endtest stops");
        }
        Err(error) => app.fail(&error),
    });
}

fn detail_action(app: &mut App, id: &str) {
    let Some(r) = page(app).and_then(|x| x.open.clone().and_then(|open| x.recipe(&open).cloned())) else { return };
    let recipe = s(&r, "id");
    match id {
        "@edit" if is_condensed(&r) => open_condense(app, Some(&r)),
        "@edit" => open_draft(app, r),
        "@setup" => {
            app.go(Screen::Settings(Box::new(Settings::open("training"))));
            crate::settings::entering(app);
        }
        "@train" => train(app, recipe),
        "@stop" => app.call("lab.run", json!({"cancel": true}), |app, result| {
            if let (Some(x), Ok(run)) = (page(app), result) {
                x.run = Some(run);
            }
            reload(app);
        }),
        "@draft" => {
            let mut back = r.clone();
            back["stage"] = json!("draft");
            app.call("lab.save", back, |app, result| {
                if let Err(error) = result {
                    app.fail(&error);
                }
                reload(app);
            });
        }
        "@attach" => app.browse("Choose the trained model", "", Wanted { endings: &[".gguf"], ..Default::default() }, move |app, path| {
            app.call("lab.attach", json!({"id": recipe, "path": path}), |app, result| {
                if let Err(error) = result {
                    app.fail(&error);
                }
                reload(app);
            });
        }),
        "@test" => test(app, recipe),
        "@versus" => {
            let made = s(&r, "trained_path");
            let Some(base) = (match &app.screen {
                Screen::Page(Page::Create(x)) => Some(base_gguf(app, x, &r)),
                _ => None,
            }) else {
                return;
            };
            let files = [(made.clone(), made.clone()), (base.clone(), base.clone())];
            bench::start(app, &files, "quick", "", &HashSet::new(), move |app| {
                screens::open(app, Page::Bench(Box::new(Bench::versus(vec![made, base]))));
            });
        }
        "@base" => models::show(app, &base_name(&r), "", ""),
        "@delete" => delete(app, recipe),
        _ => {}
    }
}

// --- its base, to be measured against -----------------------------------------------
//
// The base has to be a GGUF on this machine, and it is found from what the
// recipe records. A condensed copy records the file it was made from. A
// fine-tune records the repository of weights it started from, so the one
// run is a GGUF downloaded from that repository or from one made of it, at
// the fine-tune's own quantization when there is one. Failing those, a file
// named for the model. See baseGguf in ui/create.js.

/// A GGUF's name in its parts: without its extension or a split set's part
/// number, that again without its quantization, and the quantization.
fn gguf_parts(file: &str) -> (String, String, String) {
    let name = leaf(file);
    let cut = name.len().saturating_sub(5);
    let mut stem = if name.is_char_boundary(cut) && name[cut..].eq_ignore_ascii_case(".gguf") { &name[..cut] } else { name };
    // "-00001-of-00003"
    let digits = |part: Option<&str>| part.is_some_and(|x| x.len() == 5 && x.bytes().all(|b| b.is_ascii_digit()));
    let mut back = stem.rsplitn(4, '-');
    if digits(back.next()) && back.next() == Some("of") && digits(back.next()) {
        stem = back.next().unwrap_or(stem);
    }
    for (i, _) in stem.match_indices(['-', '.', '_']) {
        if is_quantization(&stem[i + 1..]) {
            return (stem.into(), stem[..i].into(), stem[i + 1..].into());
        }
    }
    (stem.into(), stem.into(), String::new())
}

fn is_quantization(name: &str) -> bool {
    let name = name.to_uppercase();
    let name = name.strip_prefix("UD-").unwrap_or(&name);
    if ["F16", "BF16", "F32", "MXFP4", "MXFP4_MOE"].contains(&name) {
        return true;
    }
    let Some(rest) = name.strip_prefix('I').unwrap_or(name).strip_prefix('Q') else { return false };
    let Some(rest) = rest.strip_prefix(|c: char| c.is_ascii_digit()) else { return false };
    rest.is_empty() || rest.strip_prefix('_').is_some_and(|r| r.split('_').all(|x| !x.is_empty() && x.bytes().all(|b| b.is_ascii_alphanumeric())))
}

/// Whether `repo`, in lower case, holds GGUFs of the repository `base`: it is
/// that one, or one named for it the way GGUF repositories are.
fn is_gguf_of(repo: &str, base: &str) -> bool {
    let base = base.to_lowercase();
    let (Some((author, name)), Some((_, theirs))) = (base.split_once('/'), repo.split_once('/')) else { return false };
    if author.is_empty() || name.is_empty() || theirs.is_empty() {
        return false;
    }
    let bare = theirs.strip_suffix("-gguf").unwrap_or(theirs);
    let bare = bare.strip_suffix("-i1").unwrap_or(bare);
    repo == base || bare == name || bare == format!("{author}_{name}")
}

/// Where this recipe's base is on this machine as a GGUF, or nothing.
fn base_gguf(app: &App, x: &Create, r: &Value) -> String {
    let models = app.data.get("models").map_or(&[][..], |m| items_of(m, "models"));
    let made: Vec<String> = x.recipes.iter().flatten().map(|r| s(r, "trained_path")).filter(|p| !p.is_empty()).collect();
    find_base(models, &made, r)
}

fn find_base(models: &[Value], made: &[String], r: &Value) -> String {
    let base = base_of(r);
    let source = [s(base, "path"), s(base, "id")].into_iter().find(|x| !x.is_empty()).unwrap_or_default();
    let ggufs: Vec<&Value> = models.iter().filter(|m| crate::pages::is_gguf(m) && !s(m, "name").to_lowercase().contains("mmproj")).collect();
    if source.to_lowercase().ends_with(".gguf") {
        if ggufs.iter().any(|m| s(m, "path") == source) {
            return source;
        }
        // Moved elsewhere in the folder: the same by its name and its size.
        let file = leaf(&source).to_lowercase();
        let size = n(base, "bytes");
        return ggufs.iter().find(|m| leaf(&s(m, "path")).to_lowercase() == file && (size <= 0.0 || n(m, "bytes") == size)).map(|m| s(m, "path")).unwrap_or_default();
    }
    let theirs: Vec<&Value> = ggufs.into_iter().filter(|m| !made.contains(&s(m, "path"))).collect();
    let wanted = s(r, "quantization");
    let at_its_size = |found: &[&Value]| {
        let same = found.iter().find(|m| gguf_parts(&s(m, "name")).2.eq_ignore_ascii_case(&wanted));
        same.or(found.first()).map(|m| s(m, "path")).unwrap_or_default()
    };
    let repo = if s(base, "source") == "hub" && s(base, "id").contains('/') { s(base, "id") } else { String::new() };
    let from = |m: &Value| {
        let name = s(m, "name");
        let parts: Vec<&str> = name.split('/').collect();
        if parts.len() == 3 { format!("{}/{}", parts[0], parts[1]).to_lowercase() } else { String::new() }
    };
    if !repo.is_empty() {
        let downloaded: Vec<&Value> = theirs.iter().copied().filter(|m| is_gguf_of(&from(m), &repo)).collect();
        if !downloaded.is_empty() {
            return at_its_size(&downloaded);
        }
    }
    let name = leaf(if repo.is_empty() { &source } else { &repo }).to_lowercase();
    if name.is_empty() {
        return String::new();
    }
    let with_author = repo.split_once('/').map(|(author, _)| format!("{}_{name}", author.to_lowercase()));
    let named: Vec<&Value> = theirs
        .into_iter()
        .filter(|m| {
            let model = gguf_parts(&s(m, "name")).1.to_lowercase();
            model == name || with_author.as_ref() == Some(&model)
        })
        .collect();
    at_its_size(&named)
}

/// What a made model's base is called, to look for on Hugging Face.
fn base_name(r: &Value) -> String {
    let base = base_of(r);
    let source = [s(base, "path"), s(base, "id")].into_iter().find(|x| !x.is_empty()).unwrap_or_default();
    if source.to_lowercase().ends_with(".gguf") { gguf_parts(&source).1 } else { leaf(&source).to_string() }
}

// --- the recipe being filled in -----------------------------------------------------

fn blank() -> Value {
    json!({"id": "", "name": "", "purpose": "", "base": {"source": "hub", "id": ""}, "data": [], "tools": [],
           "method": "qlora", "format": "gguf", "quantization": "Q4_K_M", "parameters_b": 0,
           "epochs": 2, "context": 512, "learning_rate": 0.0001, "stage": "draft"})
}

fn open_draft(app: &mut App, recipe: Value) {
    let Some(x) = page(app) else { return };
    x.draft = Some(Box::new(Draft { was: recipe.clone(), recipe, form: Form::default(), fit: None, asked: -1.0 }));
    refit(app);
}

/// Ask what the recipe being filled in would need, when its size changes.
fn refit(app: &mut App) {
    let Some(d) = page(app).and_then(|x| x.draft.as_mut()) else { return };
    let size = n(&d.recipe, "parameters_b");
    if d.asked == size {
        return;
    }
    d.asked = size;
    app.call("lab.fit", json!({"parameters_b": size}), move |app, result| {
        if let (Some(d), Ok(fit)) = (page(app).and_then(|x| x.draft.as_mut()).filter(|d| d.asked == size), result) {
            d.fit = Some(fit);
        }
    });
}

fn missing(r: &Value) -> Vec<&'static str> {
    let mut out = Vec::new();
    if s(r, "name").trim().is_empty() {
        out.push("a name");
    }
    if s(base_of(r), "id").is_empty() {
        out.push("a base model");
    }
    if items_of(r, "data").is_empty() {
        out.push("data");
    }
    out
}

fn draft_rows(d: &Draft) -> Vec<Row> {
    let r = &d.recipe;
    let base = base_of(r);
    let place = |a: &Value| if s(a, "source") == "local" { "this machine" } else { "Hugging Face" };
    let name = s(r, "name");
    let id = s(r, "id");
    let saved_as = if name.is_empty() { String::new() } else { format!("Saved as {}", if id.is_empty() { slug(&name) } else { id }) };
    let mut rows = vec![
        Row::text("name", "Name", &name, "Kitchen Physicist", &saved_as),
        Row::long("purpose", "Description", &s(r, "purpose"), "Used for routing."),
        Row::head("BASE MODEL"),
    ];
    if s(base, "id").is_empty() {
        rows.push(Row::note("None"));
    } else {
        rows.push(Row::fact("Chosen", &format!("{}, {}", label_of(base), place(base))));
        let size = (n(r, "parameters_b") * 1000.0).round() / 1000.0;
        let needs = |id: &str| d.fit.as_ref().and_then(|f| f.get("methods")).and_then(|m| m.get(id)).filter(|m| b(m, "known")).map(|m| (format!("{} of {}", bytes(n(m, "needed")), bytes(n(m, "have"))), b(m, "possible")));
        rows.push(Row::num("parameters_b", "Parameters, in billions", size, (0.0, f64::INFINITY, 0.1), if size > 0.0 { "" } else { "Unknown. What it needs is worked out from this." }));
        if let Some((said, possible)) = needs(&s(r, "method")).filter(|_| size > 0.0) {
            rows.push(Row::told("Needs", &said, if possible { theme::text() } else { theme::bad() }));
        }
    }
    rows.push(Row::button("@hub:base", "Search Hugging Face", ""));
    rows.push(Row::button("@file:base", "A file on this machine", ""));
    for (slot, title, optional) in [("data", "DATA", "Questions and answers"), ("tools", "TOOLS", "Optional")] {
        rows.push(Row::head(title));
        let list = items_of(r, slot);
        if list.is_empty() {
            rows.push(Row::note(optional));
        }
        for (i, one) in list.iter().enumerate() {
            let id = format!("rm:{slot}:{i}");
            rows.push(Row::line(&id, vec![Span::styled(label_of(one), theme::text()), Span::styled(format!("  {}", place(one)), theme::faint())], "").enter("remove").also('x', "remove", &id));
        }
        rows.push(Row::button(&format!("@hub:{slot}"), "Add from Hugging Face", ""));
        rows.push(Row::button(&format!("@file:{slot}"), "Add a file", if slot == "data" { ".jsonl, .json, .csv or .parquet" } else { ".jsonl or .json" }));
    }
    rows.push(Row::head("TARGET"));
    rows.push(Row::choice("method", "Method", &s(r, "method"), &[("qlora", "QLoRA, 4-bit base"), ("lora", "LoRA, full base")], "QLoRA takes the least memory."));
    let sizes = d.fit.as_ref().and_then(|f| f.get("sizes"));
    let quants = QUANTIZATIONS
        .iter()
        .map(|q| {
            let size = sizes.map_or(0.0, |x| n(x, q));
            ((*q).to_string(), if size > 0.0 { format!("{q}, about {}", bytes(size)) } else { (*q).to_string() })
        })
        .collect();
    rows.push(Row::picks("quantization", "Quantization", &s(r, "quantization"), quants, ""));
    rows.push(Row::choice("format", "Format", &s(r, "format"), &[("gguf", "GGUF"), ("mlx", "MLX, Apple silicon")], ""));
    rows.push(Row::head("THE RUN"));
    rows.push(Row::num("epochs", "Epochs", n(r, "epochs"), (1.0, 10.0, 1.0), ""));
    rows.push(Row::num("context", "Context, in tokens", n(r, "context"), (256.0, 4096.0, 128.0), ""));
    let learning = n(r, "learning_rate").max(1e-9);
    rows.push(Row::num("learning_rate", "Learning rate", learning.log10(), (-6.0, -3.0, 0.05), "Usually 1e-5 to 2e-4.").said(&rate(learning)));
    let gaps = missing(r);
    rows.push(Row::head(""));
    let hint = if gaps.is_empty() { String::new() } else { format!("Still needs {}", gaps.join(", ")) };
    rows.push(Row::button("@start", "Start training", &hint).disabled(!gaps.is_empty()));
    rows.push(Row::button("@save", "Save and close", ""));
    rows
}

/// Where a slot puts what was chosen: the base is one thing, the others are
/// lists.
fn take(app: &mut App, slot: &str, asset: Value, parameters: f64) {
    let Some(d) = page(app).and_then(|x| x.draft.as_mut()) else { return };
    if slot == "base" {
        d.recipe["base"] = asset;
        d.recipe["parameters_b"] = json!(parameters);
        return refit(app);
    }
    if let Some(list) = d.recipe[slot].as_array_mut() {
        if !list.iter().any(|a| s(a, "id") == s(&asset, "id")) {
            list.push(asset);
        }
    }
}

fn from_hub(app: &mut App, slot: String) {
    let kind = if slot == "base" { "model" } else { "dataset" };
    let (title, eg) = if slot == "base" { ("Search models", "qwen, llama-3.2, smollm") } else { ("Search datasets", "subject or name") };
    app.type_in(title, eg, "", false, false, move |app, query| {
        let query = query.trim().to_string();
        if query.is_empty() {
            return;
        }
        app.say("Searching");
        app.call("hub.search", json!({"query": query, "kind": kind}), move |app, result| {
            app.note = None;
            let reply = match result {
                Ok(reply) => reply,
                Err(error) => return app.fail(&error),
            };
            let found = items_of(&reply, "items").to_vec();
            if found.is_empty() {
                return app.say("No matches");
            }
            let items = found
                .iter()
                .map(|i| {
                    let size = n(i, "parameters_b");
                    let known = [format!("{} downloads", text::compact(n(i, "downloads"))), models::params_label(size), if b(i, "gated") { "gated".into() } else { String::new() }];
                    Item::new(&s(i, "id"), &s(i, "id")).hint(&known.iter().filter(|x| !x.is_empty()).cloned().collect::<Vec<_>>().join(", "))
                })
                .collect();
            app.pick(if slot == "base" { "Use" } else { "Add" }, items, move |app, item| {
                let size = found.iter().find(|i| s(i, "id") == item.value).map_or(0.0, |i| n(i, "parameters_b"));
                take(app, &slot, json!({"source": "hub", "id": item.value, "label": item.value}), size);
            });
        });
    });
    app.verb("search");
}

fn from_file(app: &mut App, slot: String) {
    let endings = match slot.as_str() {
        "base" => MODELS,
        "data" => DATASETS,
        _ => TOOLS,
    };
    app.browse("Choose a file", "", Wanted { endings, ..Default::default() }, move |app, path| {
        let asset = json!({"source": "local", "id": path, "path": path, "label": leaf(&path)});
        take(app, &slot, asset, 0.0);
    });
}

fn save_draft(app: &mut App, then_train: bool) {
    let Some(d) = page(app).and_then(|x| x.draft.as_ref()) else { return };
    let recipe = d.recipe.clone();
    if s(&recipe, "name").trim().is_empty() {
        return app.fail("It needs a name before it can be saved");
    }
    save(app, recipe, then_train);
}

fn save(app: &mut App, recipe: Value, then_train: bool) {
    app.call("lab.save", recipe, move |app, result| {
        let saved = match result {
            Ok(saved) => saved,
            Err(error) => return app.fail(&error),
        };
        let id = s(&saved, "id");
        if let Some(x) = page(app) {
            x.draft = None;
            x.condense = None;
            x.detail = Form::default();
            x.open = Some(id.clone());
        }
        if then_train {
            train(app, id);
        } else {
            reload(app);
        }
    });
}

/// Put a recipe that is being filled in away, asking first when there is
/// something in it to lose.
fn leave_draft(app: &mut App) {
    let Some(x) = page(app) else { return };
    let Some(d) = &x.draft else { return };
    if d.recipe == d.was {
        x.draft = None;
        return;
    }
    app.pick("It is not saved", vec![Item::new("Save and close", "save"), Item::new("Discard", "discard")], |app, item| {
        if item.value == "save" {
            save_draft(app, false);
        } else if let Some(x) = page(app) {
            x.draft = None;
        }
    });
}

fn draft_set(app: &mut App, field: &str, value: Value) {
    let Some(d) = page(app).and_then(|x| x.draft.as_mut()) else { return };
    d.recipe[field] = value;
    if field == "parameters_b" {
        refit(app);
    }
}

fn draft_change(app: &mut App, row: &Row) {
    let id = row.id.clone();
    if let Some(rest) = id.strip_prefix("@hub:") {
        return from_hub(app, rest.to_string());
    }
    if let Some(rest) = id.strip_prefix("@file:") {
        return from_file(app, rest.to_string());
    }
    if let Some((slot, i)) = id.strip_prefix("rm:").and_then(|x| x.split_once(':')) {
        let Some(d) = page(app).and_then(|x| x.draft.as_mut()) else { return };
        if let (Some(list), Ok(i)) = (d.recipe[slot].as_array_mut(), i.parse::<usize>()) {
            if i < list.len() {
                list.remove(i);
            }
        }
        return;
    }
    match &row.kind {
        Kind::Button if id == "@save" => save_draft(app, false),
        Kind::Button if id == "@start" => save_draft(app, true),
        Kind::Text { value, multi, .. } => app.type_in(&row.label, &row.hint, value, false, *multi, move |app, typed| draft_set(app, &id, json!(typed))),
        Kind::Num { step, value, .. } => {
            let whole = step.fract() == 0.0;
            let shown = if row.said.is_empty() { value.to_string() } else { row.said.clone() };
            // The learning rate's row is its logarithm, and what is typed the
            // rate itself.
            let row = if id == "learning_rate" { Row::num(&id, &row.label, 1e-4, (1e-6, 1e-3, 1e-7), &row.hint) } else { row.clone() };
            app.type_in(&row.label.clone(), &row.hint.clone(), &shown, false, false, move |app, typed| match form::typed(&row, &typed) {
                Some(v) if whole => draft_set(app, &id, json!(v as i64)),
                Some(v) => draft_set(app, &id, json!(v)),
                None => app.fail("That is not a number"),
            });
        }
        Kind::Choice { value, options } => {
            let items = options.iter().map(|(v, l)| Item::new(l, v).on(v == value)).collect();
            app.pick(&row.label, items, move |app, item| draft_set(app, &id, json!(item.value)));
        }
        _ => {}
    }
}

fn draft_step(app: &mut App, row: &Row, by: f64) {
    let Some(value) = stepped(row, by) else { return };
    // The learning rate is stepped by what it is multiplied by.
    let value = if row.id == "learning_rate" { json!(10f64.powf(value.as_f64().unwrap_or(-4.0))) } else { value };
    draft_set(app, &row.id, value);
}

// --- condensing a model -------------------------------------------------------------

fn condensable(app: &App) -> Vec<Value> {
    let all = app.data.get("models").map_or(&[][..], |m| items_of(m, "models"));
    all.iter().filter(|m| crate::pages::is_gguf(m) && !s(m, "name").to_lowercase().contains("mmproj")).cloned().collect()
}

/// What a condensed copy is called before anybody names it.
fn condense_name(file: &str, quantization: &str) -> String {
    let (stem, model, _) = gguf_parts(file);
    format!("{} {quantization}", if model.is_empty() { stem } else { model })
}

fn open_condense(app: &mut App, recipe: Option<&Value>) {
    let made = recipe.map_or_else(Condense::default, |r| Condense {
        id: s(r, "id"),
        path: [s(base_of(r), "path"), s(base_of(r), "id")].into_iter().find(|x| !x.is_empty()).unwrap_or_default(),
        pick: s(r, "quantization"),
        name: s(r, "name"),
        named: true,
        purpose: s(r, "purpose"),
        ..Default::default()
    });
    if let Some(x) = page(app) {
        x.condense = Some(Box::new(made));
    }
    measure(app);
}

/// Ask what the chosen model weighs at every size. The suggested one is
/// picked unless one already was.
fn measure(app: &mut App) {
    let Some(c) = page(app).and_then(|x| x.condense.as_mut()).filter(|c| !c.path.is_empty()) else { return };
    let path = c.path.clone();
    c.measuring = true;
    c.sizes = None;
    c.error.clear();
    app.call("lab.condense.sizes", json!({"path": path}), move |app, result| {
        let Some(c) = page(app).and_then(|x| x.condense.as_mut()).filter(|c| c.path == path) else { return };
        c.measuring = false;
        let sizes = match result {
            Ok(sizes) => sizes,
            Err(error) => {
                c.error = text::capitalized(&error);
                return;
            }
        };
        let usable: Vec<&Value> = items_of(&sizes, "options").iter().filter(|o| b(o, "worth")).collect();
        if !usable.iter().any(|o| s(o, "name") == c.pick) {
            c.pick = usable.iter().find(|o| b(o, "recommended")).or(usable.first()).map(|o| s(o, "name")).unwrap_or_default();
        }
        if !c.named && !c.pick.is_empty() {
            c.name = condense_name(&s(&sizes, "file"), &c.pick);
        }
        c.form.land_on(&format!("q:{}", c.pick));
        c.sizes = Some(sizes);
    });
}

fn condense_rows(c: &Condense, models: &[Value], read: bool) -> Vec<Row> {
    if models.is_empty() {
        return vec![if read { Row::note("No GGUF models here yet") } else { Row::note("Reading...") }, Row::button("@models", "Get one", "").disabled(!read)];
    }
    let options = models.iter().map(|m| (s(m, "path"), format!("{}, {}", s(m, "name"), bytes(n(m, "bytes"))))).collect::<Vec<_>>();
    let gone = !c.path.is_empty() && !options.iter().any(|(path, _)| *path == c.path);
    let mut rows = vec![Row::picks("@model", "Model", &c.path, options, "")];
    if let Kind::Choice { options, .. } = &mut rows[0].kind {
        if c.path.is_empty() {
            options.insert(0, (String::new(), "Choose a model".into()));
        }
    }
    if gone {
        rows.push(Row::bad("That model is not in the models folder now"));
    }
    if !c.error.is_empty() {
        rows.push(Row::bad(&c.error));
    }
    if c.measuring {
        rows.push(Row::note("Measuring..."));
    }
    let Some(sizes) = &c.sizes else { return rows };
    let quantization = s(sizes, "quantization");
    let (word, style) = models::fit_word(&s(sizes, "fit"));
    rows.push(Row::fact("Now", &format!("{}, {}", if quantization.is_empty() { "unknown" } else { &quantization }, bytes(n(sizes, "bytes")))));
    rows.push(Row::told("Runs", word, style));
    rows.push(Row::head("TO"));
    for o in items_of(sizes, "options") {
        let name = s(o, "name");
        let worth = b(o, "worth");
        let (word, style) = models::fit_word(&s(o, "fit"));
        let on = name == c.pick;
        let text_style = if !worth { theme::faint() } else if on { theme::bold(theme::text()) } else { theme::text() };
        let note = if worth { s(o, "note") } else { "already this small".into() };
        let spans = vec![
            Span::styled(if on { "● " } else { "○ " }, if on { theme::flame() } else { theme::dim() }),
            Span::styled(pad(&name, 8), text_style),
            Span::styled(if b(o, "recommended") { "★ " } else { "  " }, theme::lit()),
            Span::styled(text::pad_left(&bytes(n(o, "bytes")), 8), if worth { theme::dim() } else { theme::faint() }),
            Span::styled(format!("  {}", pad(word, 15)), if worth { style } else { theme::faint() }),
            Span::styled(format!("  {note}{}", if b(o, "samples") { ", sampled" } else { "" }), theme::faint()),
        ];
        rows.push(Row::line(&format!("q:{name}"), spans, if b(o, "samples") { "Runs the model over sample text first." } else { "" }).enter("choose").disabled(!worth));
    }
    rows.push(Row::head("THE COPY"));
    rows.push(Row::text("@name", "Name", &c.name, "", ""));
    rows.push(Row::text("@purpose", "What it is for", &c.purpose, "Optional", ""));
    rows.push(Row::head(""));
    rows.push(Row::button("@go", "Condense", "").disabled(c.pick.is_empty() || c.name.trim().is_empty() || gone));
    rows
}

fn condense_change(app: &mut App, row: &Row) {
    let id = row.id.clone();
    if id == "@models" {
        return models::show(app, "", "", "");
    }
    if id == "@go" {
        return condense_go(app);
    }
    if let Some(name) = id.strip_prefix("q:") {
        let Some(c) = page(app).and_then(|x| x.condense.as_mut()) else { return };
        c.pick = name.to_string();
        if !c.named {
            c.name = condense_name(&c.sizes.as_ref().map(|x| s(x, "file")).unwrap_or_default(), name);
        }
        return;
    }
    match &row.kind {
        Kind::Choice { value, options } => {
            let items = options.iter().filter(|(v, _)| !v.is_empty()).map(|(v, l)| Item::new(l, v).on(v == value)).collect();
            app.pick("Model", items, |app, item| choose_model(app, item.value));
        }
        Kind::Text { value, .. } => app.type_in(&row.label, "", value, false, false, move |app, typed| {
            let Some(c) = page(app).and_then(|x| x.condense.as_mut()) else { return };
            if id == "@name" {
                c.named = !typed.trim().is_empty();
                c.name = typed;
            } else {
                c.purpose = typed;
            }
        }),
        _ => {}
    }
}

fn choose_model(app: &mut App, path: String) {
    let Some(c) = page(app).and_then(|x| x.condense.as_mut()) else { return };
    if path.is_empty() || c.path == path {
        return;
    }
    c.path = path;
    c.pick.clear();
    if !c.named {
        c.name.clear();
    }
    measure(app);
}

fn condense_go(app: &mut App) {
    let models = condensable(app);
    let Some(x) = page(app) else { return };
    let Some(c) = &x.condense else { return };
    let (Some(model), Some(sizes)) = (models.iter().find(|m| s(m, "path") == c.path), &c.sizes) else { return };
    let mut recipe = if c.id.is_empty() { blank() } else { x.recipe(&c.id).cloned().unwrap_or_else(blank) };
    recipe["name"] = json!(c.name.trim());
    recipe["purpose"] = json!(c.purpose.trim());
    recipe["method"] = json!("condense");
    recipe["format"] = json!("gguf");
    recipe["quantization"] = json!(c.pick);
    recipe["stage"] = json!("draft");
    recipe["data"] = json!([]);
    recipe["tools"] = json!([]);
    recipe["parameters_b"] = json!((n(sizes, "elements") / 1e7).round() / 100.0);
    recipe["base"] = json!({"source": "local", "id": c.path, "path": c.path, "label": leaf(&s(model, "name")), "bytes": model.get("bytes").cloned().unwrap_or(json!(0))});
    save(app, recipe, true);
}

// --- keys -------------------------------------------------------------------------

#[derive(PartialEq, Clone, Copy)]
enum Showing {
    Draft,
    Condense,
    Detail,
    List,
}

fn showing(x: &Create) -> Showing {
    if x.draft.is_some() {
        Showing::Draft
    } else if x.condense.is_some() {
        Showing::Condense
    } else if x.open.as_ref().is_some_and(|id| x.recipe(id).is_some()) {
        Showing::Detail
    } else {
        Showing::List
    }
}

fn rows_of(app: &App) -> Vec<Row> {
    let Screen::Page(Page::Create(x)) = &app.screen else { return Vec::new() };
    let cols = app.feed.area.width as usize;
    match showing(x) {
        Showing::Draft => x.draft.as_ref().map(|d| draft_rows(d)).unwrap_or_default(),
        Showing::Condense => x.condense.as_ref().map(|c| condense_rows(c, &condensable(app), app.data.contains_key("models"))).unwrap_or_default(),
        Showing::Detail => x.open.as_ref().and_then(|id| x.recipe(id)).map(|r| detail_rows(x, r, app, cols)).unwrap_or_default(),
        Showing::List => list_rows(x, cols),
    }
}

fn form_of(x: &mut Create) -> &mut Form {
    match showing(x) {
        Showing::Draft => &mut x.draft.as_mut().expect("it is showing").form,
        Showing::Condense => &mut x.condense.as_mut().expect("it is showing").form,
        Showing::Detail => &mut x.detail,
        Showing::List => &mut x.form,
    }
}

pub fn key(app: &mut App, key: KeyEvent) {
    let rows = rows_of(app);
    let ctrl = key.modifiers.contains(KeyModifiers::CONTROL);
    let Some(x) = page(app) else { return };
    let did = form_of(x).key(&rows, key);
    if !matches!(did, Did::Nothing) {
        return act(app, did, &rows);
    }
    let now = showing(x);
    match (now, key.code) {
        (Showing::Draft, KeyCode::Char('s')) if ctrl => save_draft(app, false),
        (_, _) if ctrl => {}
        (Showing::Draft, KeyCode::Esc) => leave_draft(app),
        (Showing::Condense, KeyCode::Esc | KeyCode::Char('q')) => x.condense = None,
        (Showing::Detail, KeyCode::Esc | KeyCode::Left | KeyCode::Char('q')) => {
            // On the one it was, which may not have been there before.
            if let Some(id) = x.open.take() {
                x.form.land_on(&format!("r:{id}"));
            }
            x.detail = Form::default();
        }
        (Showing::List, KeyCode::Esc | KeyCode::Char('q')) => app.back(),
        (Showing::List, KeyCode::Char('n')) => open_draft(app, blank()),
        (Showing::List, KeyCode::Char('c')) => open_condense(app, None),
        (Showing::List | Showing::Detail, KeyCode::Char('R')) => reload(app),
        _ => {}
    }
}

fn act(app: &mut App, did: Did, rows: &[Row]) {
    let Some(x) = page(app) else { return };
    let now = showing(x);
    let Some(row) = rows.get(form_of(x).at).cloned() else { return };
    let id = match &did {
        Did::Act => row.id.clone(),
        Did::Also(id) => id.clone(),
        Did::Step(by) => {
            match now {
                Showing::Draft => draft_step(app, &row, *by),
                Showing::Condense => {
                    if let Some(Value::String(path)) = stepped(&row, *by) {
                        choose_model(app, path);
                    }
                }
                _ => {}
            }
            return;
        }
        _ => return,
    };
    match now {
        Showing::Draft => draft_change(app, &row),
        Showing::Condense => condense_change(app, &row),
        Showing::Detail => detail_action(app, &id),
        Showing::List => match id.split_once(':') {
            Some(("r", id)) => {
                x.open = Some(id.to_string());
                x.detail = Form::default();
            }
            Some(("test", id)) => test(app, id.to_string()),
            Some(("delete", id)) => delete(app, id.to_string()),
            _ if id == "@new" => open_draft(app, blank()),
            _ if id == "@condense" => open_condense(app, None),
            _ => {}
        },
    }
}

pub fn wheel(x: &mut Create, by: isize) {
    form_of(x).wheel(by);
}

pub fn click(app: &mut App, x: u16, y: u16) {
    let rows = rows_of(app);
    let Some(me) = page(app) else { return };
    let did = form_of(me).click(&rows, x, y);
    act(app, did, &rows);
}

pub fn draw(frame: &mut Frame, app: &mut App, area: Rect) {
    let rows = rows_of(app);
    let ready = app.data.get("trainer").is_none_or(|t| b(t, "ready"));
    let App { screen: Screen::Page(Page::Create(x)), note, .. } = app else { return };
    let now = showing(x);
    let recipe = x.open.as_ref().and_then(|id| x.recipe(id)).cloned().unwrap_or(Value::Null);
    let (sub, right): (String, Vec<Span<'static>>) = match now {
        Showing::Draft => {
            let name = x.draft.as_ref().map(|d| s(&d.was, "name")).unwrap_or_default();
            (if name.is_empty() { "New expert".into() } else { format!("Edit {name}") }, Vec::new())
        }
        Showing::Condense => ("Condense a model".into(), vec![Span::styled("Fewer bits: smaller, a little less sharp", theme::dim())]),
        Showing::Detail => (s(&recipe, "name"), vec![Span::styled(s(&recipe, "stage_text"), stage_style(&s(&recipe, "stage")))]),
        Showing::List => (String::new(), if ready { Vec::new() } else { vec![Span::styled("training is not set up", theme::dim())] }),
    };
    let after: &[chrome::Key] = match now {
        Showing::Draft => &[("ctrl+s", "save"), ("esc", "close")],
        Showing::Condense => &[("esc", "cancel")],
        Showing::Detail => &[("esc", "back")],
        Showing::List => &[("n", "new expert"), ("c", "condense a model"), ("esc", "back")],
    };
    let form = form_of(x);
    let keys = form.keys(&rows, after);
    let hint = form.hint(&rows).to_string();
    let body = chrome::page(frame, area, chrome::Page { title: "Create", sub: &sub, right, keys: &keys, note });
    chrome::hint(frame, area, &hint, note);
    form.draw(frame.buffer_mut(), body, &rows);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_ggufs_name_comes_apart() {
        for (file, model, quant) in [
            ("LFM2.5-1.2B-Instruct-Q8_0.gguf", "LFM2.5-1.2B-Instruct", "Q8_0"),
            ("a/b/Model-UD-Q4_K_XL.GGUF", "Model", "UD-Q4_K_XL"),
            ("Big.IQ2_XXS-00001-of-00003.gguf", "Big", "IQ2_XXS"),
            ("model-f16.gguf", "model", "f16"),
            ("gpt-oss-20b-MXFP4_MOE.gguf", "gpt-oss-20b", "MXFP4_MOE"),
            ("plain.gguf", "plain", ""),
            ("Qwen3-4B.gguf", "Qwen3-4B", ""),
            ("日本語-Q4_0.gguf", "日本語", "Q4_0"),
        ] {
            let (_, found, q) = gguf_parts(file);
            assert_eq!((found.as_str(), q.as_str()), (model, quant), "{file}");
        }
        assert_eq!(condense_name("LFM2.5-1.2B-Q8_0.gguf", "Q4_K_M"), "LFM2.5-1.2B Q4_K_M");
    }

    #[test]
    fn a_base_is_found_from_what_the_recipe_records() {
        let models = vec![
            json!({"name": "unsloth/Llama-3.2-1B-GGUF/Llama-3.2-1B-Q8_0.gguf", "path": "/m/a", "bytes": 5}),
            json!({"name": "unsloth/Llama-3.2-1B-GGUF/Llama-3.2-1B-Q4_K_M.gguf", "path": "/m/b", "bytes": 6}),
            json!({"name": "Made-Q4_K_M.gguf", "path": "/m/made", "bytes": 7}),
            json!({"name": "moved/Base-Q8_0.gguf", "path": "/m/moved/Base-Q8_0.gguf", "bytes": 8}),
        ];
        let made = vec!["/m/made".to_string()];
        let tuned = json!({"base": {"source": "hub", "id": "meta-llama/Llama-3.2-1B"}, "quantization": "Q4_K_M"});
        assert_eq!(find_base(&models, &made, &tuned), "/m/b");
        let other = json!({"base": {"source": "hub", "id": "meta-llama/Llama-3.2-1B"}, "quantization": "F16"});
        assert_eq!(find_base(&models, &made, &other), "/m/a");
        let condensed = json!({"base": {"path": "/old/Base-Q8_0.gguf", "bytes": 8}});
        assert_eq!(find_base(&models, &made, &condensed), "/m/moved/Base-Q8_0.gguf");
        let wrong_size = json!({"base": {"path": "/old/Base-Q8_0.gguf", "bytes": 9}});
        assert_eq!(find_base(&models, &made, &wrong_size), "");
        // Never what was made here itself.
        let own = json!({"base": {"source": "hub", "id": "me/Made"}, "quantization": "Q4_K_M"});
        assert_eq!(find_base(&models, &made, &own), "");
    }

    #[test]
    fn a_recipe_says_what_it_still_needs() {
        let mut r = blank();
        assert_eq!(missing(&r), vec!["a name", "a base model", "data"]);
        r["name"] = json!("Tides");
        r["base"] = json!({"id": "a/b"});
        r["data"] = json!([{"id": "c/d"}]);
        assert!(missing(&r).is_empty());
        assert_eq!(spec_line(&r), "b, QLoRA, GGUF Q4_K_M");
    }

    #[test]
    fn a_loss_that_falls_is_drawn_falling() {
        let curve: Vec<f64> = (0..200).map(|i| 4.0 / (1.0 + i as f64 / 20.0)).collect();
        let rows = loss_curve(&curve, 40);
        assert_eq!(rows.len(), 5);
        let row = |i: usize| rows[i].spans[0].content.chars().collect::<Vec<_>>();
        assert_eq!((row(0)[0], *row(0).last().unwrap()), ('█', ' '));
        assert_eq!(row(0).len(), 40);
        assert!(row(3).iter().all(|c| *c != ' '));
        assert!(loss_curve(&[1.0], 40).is_empty());
        assert_eq!(loss_curve(&[2.0, 2.0], 40).len(), 5);
    }

    #[test]
    fn a_learning_rate_is_written_the_way_the_app_does() {
        assert_eq!(rate(1e-4), "1.0e-4");
        assert_eq!(rate(2.5e-5), "2.5e-5");
        assert_eq!(rate(0.001), "1.0e-3");
    }

    #[test]
    fn a_recipe_with_nothing_in_it_still_fills_a_page() {
        let d = Draft { recipe: json!({}), was: json!({}), form: Form::default(), fit: None, asked: 0.0 };
        assert!(draft_rows(&d).iter().any(|r| r.id == "@start" && r.off));
    }
}
