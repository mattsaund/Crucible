// SPDX-License-Identifier: MIT
//! What each page of /settings has on it, from what is known now: every
//! control the app's Settings has that means something in a terminal. What
//! the rows do is in settings.rs, by their names. See ui/settings.js.

use crate::app::App;
use crate::commands::homely;
use crate::form::Row;
use crate::state::{at, b, list, n, s, words, Expert};
use crate::text::{self, ago, bytes, clock, count};
use crate::theme;
use ratatui::text::{Line, Span};
use serde_json::{json, Value};

pub const PAGES: [(&str, &str); 10] = [
    ("general", "General"),
    ("experts", "Experts"),
    ("providers", "Providers"),
    ("generation", "Generation"),
    ("hardware", "Hardware"),
    ("runtimes", "Runtimes"),
    ("training", "Training"),
    ("tools", "Tools"),
    ("server", "Server"),
    ("about", "About"),
];

pub fn rows(app: &App, page: usize) -> Vec<Row> {
    if app.config.is_null() {
        return vec![Row::note("Reading...")];
    }
    match PAGES[page].0 {
        "general" => general(app),
        "experts" => experts(app),
        "providers" => providers(app),
        "generation" => generation(app),
        "hardware" => hardware(app),
        "runtimes" => runtimes(app),
        "training" => training(app),
        "tools" => tools(app),
        "server" => server(app),
        _ => about(app),
    }
}

// --- reading the settings -----------------------------------------------------------

pub fn conf(app: &App, path: &str) -> String {
    at(&app.config, path).and_then(Value::as_str).unwrap_or("").to_string()
}
pub fn conf_on(app: &App, path: &str) -> bool {
    at(&app.config, path).and_then(Value::as_bool).unwrap_or(false)
}
fn conf_n(app: &App, path: &str) -> f64 {
    at(&app.config, path).and_then(Value::as_f64).unwrap_or(0.0)
}
/// A list in what was looked up as `name`.
pub fn known<'a>(app: &'a App, name: &str, key: &str) -> &'a [Value] {
    app.data.get(name).map_or(&[], |v| list(v, key))
}

fn toggle(app: &App, path: &str, label: &str, hint: &str) -> Row {
    Row::toggle(path, label, conf_on(app, path), hint)
}
fn slider(app: &App, path: &str, label: &str, range: (f64, f64, f64), hint: &str) -> Row {
    Row::num(path, label, conf_n(app, path), range, hint)
}
/// A number with no end to it, which left and right move by `step`.
fn number(app: &App, path: &str, label: &str, (least, step): (f64, f64), hint: &str) -> Row {
    Row::num(path, label, conf_n(app, path), (least, f64::INFINITY, step), hint)
}

/// The end of a path, which is what a model is known by.
pub fn leaf(path: &str) -> &str {
    path.rsplit(['/', '\\']).next().unwrap_or(path)
}

/// Whether the models folder has this one, or has not been read yet.
fn is_here(app: &App, name: &str) -> bool {
    name.is_empty() || !app.data.contains_key("models") || known(app, "models", "models").iter().any(|m| s(m, "name") == name)
}

/// What to say of a model that a seat has and the folder does not.
fn absent(app: &App, model: &str) -> &'static str {
    if is_here(app, model) { "" } else { "not in the folder" }
}

fn or_none(model: &str) -> &str {
    if model.is_empty() { "(none)" } else { model }
}

/// An install as it goes: what it is doing, how far along, and when it
/// failed, enough of its log to act on without opening the file.
fn install(v: Option<&Value>, title: &str, cancel: &str, clear: &str, rows: &mut Vec<Row>) {
    let Some(v) = v else { return };
    let phase = s(v, "phase");
    if phase.is_empty() || phase == "idle" {
        return;
    }
    let running = b(v, "running");
    let label = s(v, "label");
    let label = if label.is_empty() { &phase } else { &label };
    rows.push(Row::head(&title.to_uppercase()));
    rows.push(if phase == "failed" { Row::bad(&text::capitalized(label)) } else { Row::note(&text::capitalized(label)) });
    if running {
        let share = n(v, "percent");
        rows.push(Row::bar(share, &format!("{}{}", crate::chrome::percent(share), text::one_line(&s(v, "step")))));
    }
    if phase == "failed" {
        if !s(v, "error").is_empty() {
            rows.push(Row::bad(&s(v, "error")));
        }
        let log = words(v, "log");
        if !log.is_empty() {
            let tail = &log[log.len().saturating_sub(10)..];
            rows.push(Row::lines(tail.iter().map(|l| Line::from(Span::styled(text::clean(l), theme::faint()))).collect()));
            rows.push(Row::fact("The log", &s(v, "log_file")));
        }
    }
    rows.push(if running { Row::button(cancel, "Stop", "") } else { Row::button(clear, "Clear", "") });
}

// --- General ------------------------------------------------------------------------

/// Delegators to fetch, the best first, with what each file costs. See
/// DELEGATORS in ui/settings.js for how they were measured. A machine is
/// offered the best whose file is at most a quarter of its cards' memory, so
/// that the experts keep the rest; with no card, the smallest.
pub struct Delegator {
    pub name: &'static str,
    pub query: &'static str,
    pub repo: &'static str,
    pub file: &'static str,
    pub bytes: f64,
    /// What a file of it is called, in any quantization, or of one no better.
    known: &'static [&'static str],
}

pub const DELEGATORS: [Delegator; 2] = [
    Delegator {
        name: "Qwen3 4B",
        query: "Qwen3-4B-Instruct-2507",
        repo: "unsloth/Qwen3-4B-Instruct-2507-GGUF",
        file: "Qwen3-4B-Instruct-2507-Q4_K_M.gguf",
        bytes: 2_497_281_120.0,
        known: &["qwen3-4b-instruct-2507"],
    },
    Delegator {
        name: "LFM2.5 1.2B",
        query: "LFM2.5-1.2B-Instruct",
        repo: "LiquidAI/LFM2.5-1.2B-Instruct-GGUF",
        file: "LFM2.5-1.2B-Instruct-Q8_0.gguf",
        bytes: 1_246_255_456.0,
        known: &["lfm2.5-1.2b", "lfm2.5-2.6b"],
    },
];

impl Delegator {
    fn is(&self, file: &str) -> bool {
        let file = file.to_lowercase();
        self.known.iter().any(|x| file.contains(x))
    }
}

/// The best one this machine's cards hold beside the experts.
pub fn delegator_fits(app: &App) -> usize {
    let cards: f64 = known(app, "devices", "gpus").iter().map(|g| n(g, "memory_total")).sum();
    DELEGATORS.iter().position(|d| d.bytes * 4.0 <= cards).unwrap_or(DELEGATORS.len() - 1)
}

/// The model in the folder that is this one: its own file, else any that
/// reads as it. Never an MLX copy or the original, whose names can match too.
pub fn delegator_here(app: &App, at: usize) -> Option<String> {
    let wanted = &DELEGATORS[at];
    let files = || known(app, "models", "models").iter().filter(|m| is_gguf(m)).map(|m| s(m, "name"));
    files().find(|name| leaf(name) == wanted.file).or_else(|| files().find(|name| wanted.is(leaf(name))))
}

pub fn is_gguf(m: &Value) -> bool {
    matches!(s(m, "format").as_str(), "" | "gguf")
}

/// What a model's format is called.
pub fn format_name(format: &str) -> String {
    match format {
        "" | "gguf" => "GGUF".into(),
        "safetensors" => "Safetensors".into(),
        "litert" => "LiteRT".into(),
        "openvino" => "OpenVINO".into(),
        other => other.to_uppercase(),
    }
}

/// Why nothing here runs the models of a format, or nothing when something
/// does.
pub fn cannot_run(app: &App, format: &str) -> String {
    app.data.get("models").and_then(|m| m.get("cannot")).map(|c| s(c, format)).unwrap_or_default()
}

/// The same for one model: not everything that runs its format reads weights
/// rounded off as its are.
pub fn model_cannot(app: &App, m: &Value) -> String {
    let format = s(m, "format");
    let why = cannot_run(app, if format.is_empty() { "gguf" } else { &format });
    if why.is_empty() { s(m, "cannot") } else { why }
}

/// The runtimes here that run the models of a format, the usual one first.
pub fn able(app: &App, format: &str) -> Vec<(String, String)> {
    let format = if format.is_empty() { "gguf" } else { format };
    known(app, "models", "runtimes").iter().filter(|r| words(r, "formats").iter().any(|f| f == format)).map(|r| (s(r, "id"), s(r, "name"))).collect()
}

/// The ones that run the model an expert has.
pub fn able_for(app: &App, expert: &str) -> Vec<(String, String)> {
    let Some(model) = model_of(app, expert) else { return Vec::new() };
    let refused = words(model, "refused");
    able(app, &s(model, "format")).into_iter().filter(|r| !refused.contains(&r.0)).collect()
}

/// The one that runs an expert's model where it has none of its own.
pub fn usual_for(app: &App, expert: &str) -> Option<(String, String)> {
    let format = format_of(app, expert).unwrap_or_else(|| "gguf".into());
    let chosen = conf(app, &format!("runtimes.{format}"));
    let able = able_for(app, expert);
    able.iter().find(|r| r.0 == chosen).or(able.first()).cloned()
}

/// The way to one, when there is nothing here that can route, or when the
/// one chosen is lower on the list than what the cards hold. A model the
/// list does not know is not judged.
fn delegator_offer(app: &App, chosen: &str) -> Option<Row> {
    let models = app.data.get("models")?;
    let mlx = cannot_run(app, "mlx").is_empty();
    let fits = delegator_fits(app);
    let name = DELEGATORS[fits].name;
    if s(models, "problem").is_empty() && !list(models, "models").iter().any(|m| is_gguf(m) || s(m, "format") == "mlx" && mlx) {
        return Some(Row::button("@delegator", &format!("Get {name}"), "Nothing here can route yet"));
    }
    let has = DELEGATORS.iter().position(|d| !chosen.is_empty() && d.is(leaf(chosen)))?;
    (has > fits).then(|| Row::button("@delegator", &format!("Get {name}"), "Routes better"))
}

fn general(app: &App) -> Vec<Row> {
    let models = app.data.get("models");
    let folder = models.map_or_else(|| conf(app, "models_dir"), |m| s(m, "directory"));
    let many = models.map_or("Looking...".to_string(), |m| count(list(m, "models").len(), "model"));
    let mut rows = vec![
        Row::head("MODELS"),
        Row::text("models_dir", "Models folder", &folder, "", "")
            .said(&models.map(|m| s(m, "display")).unwrap_or_default())
            .tag(&many, theme::dim())
            .also('b', "browse", "@models-browse")
            .also('r', "rescan", "@rescan")
            .also('u', "default", "@models-reset"),
    ];
    let problem = models.map(|m| s(m, "problem")).unwrap_or_default();
    if !problem.is_empty() {
        rows.push(Row::bad(&problem));
    }
    let chosen = conf(app, "router.model");
    rows.push(Row::head("DELEGATOR"));
    rows.push(Row::chosen("@router", "Delegator model", or_none(&chosen), "Picks the expert.").tag(absent(app, &chosen), theme::bad()));
    rows.extend(delegator_offer(app, &chosen));
    rows.push(toggle(app, "routing.keep_delegator_loaded", "Always keep loaded", "Uses more memory."));
    rows.push(slider(app, "routing.min_confidence", "Confidence floor", (0.0, 1.0, 0.01), "Below this, the default expert answers."));
    rows.push(Row::head("APPEARANCE"));
    rows.push(Row::choice("@theme", "Theme", &app.theme_choice, &[("auto", "Follow the terminal"), ("dark", "Dark"), ("light", "Light")], ""));
    rows
}

// --- Experts ------------------------------------------------------------------------

/// An expert's model, when that is a file in the folder.
fn model_of<'a>(app: &'a App, id: &str) -> Option<&'a Value> {
    let seat = seat_of(app, id)?;
    let model = s(seat, "model");
    if !s(seat, "provider").is_empty() || model.is_empty() {
        return None;
    }
    let files = known(app, "models", "models");
    files.iter().find(|m| s(m, "name") == model || s(m, "path") == model).or_else(|| files.iter().find(|m| leaf(&s(m, "name")) == model))
}

/// The format of an expert's model.
fn format_of(app: &App, id: &str) -> Option<String> {
    model_of(app, id).map(|m| Some(s(m, "format")).filter(|f| !f.is_empty()).unwrap_or_else(|| "gguf".into()))
}

/// What a runtime is called, by its id.
pub fn runner_name(app: &App, id: &str) -> String {
    let of = |name, key| known(app, name, key).iter().find(|r| s(r, "id") == id).map(|r| s(r, "name"));
    of("runners.list", "runners").or_else(|| of("models", "runtimes")).unwrap_or_else(|| id.to_string())
}

/// What the configuration has of an expert: its model, its words.
pub fn seat_of<'a>(app: &'a App, id: &str) -> Option<&'a Value> {
    list(&app.config, "experts").iter().find(|x| s(x, "id") == id)
}

fn expert_row(app: &App, e: &Expert) -> Row {
    let of = |key: &str| seat_of(app, &e.id).map(|x| s(x, key)).unwrap_or_default();
    let (model, provider) = (of("model"), of("provider"));
    let mut row = Row::thing(&format!("expert:{}", e.id), &e.name, or_none(&model), &e.blurb).enter("choose its model");
    if !provider.is_empty() {
        row = row.tag(&named(app, &provider), theme::lit());
    } else if !is_here(app, &model) {
        row = row.tag(absent(app, &model), theme::bad());
    } else if e.phase == "missing" {
        row = row.tag("missing", theme::bad());
    }
    if e.default {
        row = row.tag("default", theme::good());
    }
    if !e.tag.is_empty() {
        row = row.tag(&format!("[{}]", e.tag), theme::faint());
    }
    let own = of("runtime");
    if !own.is_empty() && provider.is_empty() {
        row = row.tag(&runner_name(app, &own), theme::lit());
    }
    row = row.also('e', "edit", &format!("expert-edit:{}", e.id));
    if !own.is_empty() || able_for(app, &e.id).len() > 1 {
        row = row.also('r', "runtime", &format!("expert-runtime:{}", e.id));
    }
    row.also('x', "eject", &format!("expert-remove:{}", e.id))
}

fn experts(app: &App) -> Vec<Row> {
    let mut rows = vec![Row::head("EXPERTS")];
    if app.state.experts.is_empty() {
        rows.push(Row::note("None yet"));
    }
    rows.extend(app.state.experts.iter().map(|e| expert_row(app, e)));
    rows.push(Row::head(""));
    rows.push(Row::button("@new", "New expert", ""));
    rows.push(Row::button("@create", "Fine-tune one", ""));
    rows.push(Row::button("@rescan", "Rescan models", &app.data.get("models").map(|m| s(m, "display")).unwrap_or_default()));
    rows.push(Row::head("WHEN ROUTING IS UNSURE"));
    let mut options = vec![(String::new(), "(none)".to_string())];
    options.extend(app.state.experts.iter().map(|e| (e.id.clone(), e.name.clone())));
    rows.push(Row::picks("routing.default_expert", "Default expert", &conf(app, "routing.default_expert"), options, "Answers when routing is unsure."));
    rows
}

// --- Providers ----------------------------------------------------------------------

/// What a provider is called.
fn named(app: &App, id: &str) -> String {
    known(app, "providers", "providers").iter().find(|x| s(x, "id") == id).map(|x| s(x, "name")).filter(|x| !x.is_empty()).unwrap_or_else(|| id.to_string())
}

/// Where a provider's key comes from, in words. Never the key.
pub fn key_line(key: &Value) -> String {
    match s(key, "source").as_str() {
        "typed" => "saved".into(),
        "variable" | "convention" => format!("${}{}", s(key, "variable"), if key.get("present") == Some(&json!(false)) { " (not set)" } else { "" }),
        _ => "none".into(),
    }
}

fn providers(app: &App) -> Vec<Row> {
    let Some(data) = app.data.get("providers") else { return vec![Row::note("Reading...")] };
    let mut rows = Vec::new();
    if list(data, "providers").is_empty() {
        rows.push(Row::note("None yet"));
    }
    for pv in list(data, "providers") {
        let id = s(pv, "id");
        let anthropic = s(pv, "kind") == "anthropic";
        let models = words(pv, "models").join(", ");
        let key = pv.get("key").unwrap_or(&Value::Null);
        let keyless = s(key, "source") == "none";
        rows.push(Row::head(""));
        let mut row = Row::thing(&format!("provider:{id}"), &s(pv, "name"), if models.is_empty() { "no model" } else { &models }, "").enter("edit").also('x', "remove", &format!("provider-remove:{id}"));
        if b(pv, "on_your_network") {
            row = row.tag("on your network", theme::good());
        }
        rows.push(row);
        rows.push(Row::fact("API", if anthropic { "Anthropic" } else { "OpenAI-compatible" }));
        rows.push(Row::fact("Address", &s(pv, "endpoint")));
        rows.push(Row::told("Key", &key_line(key), if keyless && anthropic { theme::bad() } else { theme::text() }));
        let seats = words(pv, "seats").join(", ");
        if !seats.is_empty() {
            rows.push(Row::fact("Answers for", &seats));
        }
    }
    rows.push(Row::head(""));
    rows.push(Row::button("@new", "Add a provider", ""));
    rows
}

// --- Generation --------------------------------------------------------------------

fn generation(app: &App) -> Vec<Row> {
    vec![
        Row::head("SAMPLING"),
        slider(app, "defaults.temperature", "Temperature", (0.0, 2.0, 0.01), "Higher is more random."),
        slider(app, "defaults.top_p", "Top P", (0.0, 1.0, 0.01), ""),
        slider(app, "defaults.top_k", "Top K", (0.0, 200.0, 1.0), "0 is no limit."),
        slider(app, "defaults.min_p", "Min P", (0.0, 1.0, 0.01), ""),
        slider(app, "defaults.repeat_penalty", "Repeat penalty", (1.0, 2.0, 0.01), "1 is off."),
        number(app, "defaults.repeat_last_n", "Repeat window", (0.0, 16.0), "Tokens."),
        number(app, "defaults.max_tokens", "Longest reply", (-1.0, 256.0), "Tokens. -1 is no limit."),
        Row::head("PROMPTING"),
        Row::long("system_prompt", "System prompt", &conf(app, "system_prompt"), ""),
        Row::head("CONTEXT"),
        Row::choice("tools.overflow", "When it is full", &conf(app, "tools.overflow"), &[("rolling", "Drop the oldest"), ("middle", "Drop the middle"), ("stop", "Stop")], ""),
        Row::head("LOADING"),
        number(app, "defaults.n_ctx", "Context", (0.0, 1024.0), "Tokens."),
        number(app, "defaults.n_gpu_layers", "GPU layers", (-1.0, 1.0), "-1 is all, 0 is none."),
        Row::choice("defaults.split_mode", "Split", &conf(app, "defaults.split_mode"), &[("layer", "By layer"), ("row", "By row"), ("none", "No split")], ""),
        number(app, "defaults.n_batch", "Batch", (0.0, 256.0), ""),
        number(app, "defaults.n_threads", "Threads", (0.0, 1.0), "0 is every core."),
        toggle(app, "defaults.flash_attn", "Flash attention", ""),
    ]
}

// --- Hardware ----------------------------------------------------------------------

/// The order the cards are filled in, with any the settings do not mention
/// at the end: a card added since the order was set is still a card.
pub fn gpu_order(app: &App) -> Vec<usize> {
    let many = known(app, "devices", "gpus").len();
    let mut order: Vec<usize> = at(&app.config, "gpu.priority").and_then(Value::as_array).into_iter().flatten().filter_map(Value::as_u64).map(|i| i as usize).filter(|i| *i < many).collect();
    for i in 0..many {
        if !order.contains(&i) {
            order.push(i);
        }
    }
    order
}

fn hardware(app: &App) -> Vec<Row> {
    let Some(devices) = app.data.get("devices") else { return vec![Row::note("Looking...")] };
    let gpus = list(devices, "gpus");
    if gpus.is_empty() {
        return vec![Row::note("No GPUs found"), Row::button("page:runtimes", "Runtimes", "")];
    }
    let why = |key: &str| devices.get("support").map(|x| s(x, key)).unwrap_or_default();
    let unsplit = why("split");
    let mode = match conf(app, "gpu.mode") {
        mode if mode.is_empty() => "auto".to_string(),
        mode => mode,
    };
    let modes = [("auto", "Automatic, llama.cpp decides"), ("even", "Even, by free memory"), ("priority", "Priority, fill in order"), ("single", "One card")];
    // One that cannot work here is not offered, and is still shown when it
    // is what the settings say.
    let offered: Vec<(&str, &str)> = modes.into_iter().filter(|(id, _)| unsplit.is_empty() || ["auto", "single"].contains(id) || *id == mode).collect();
    let mut rows = vec![Row::head("SPLIT ACROSS CARDS")];
    if !unsplit.is_empty() {
        rows.push(Row::bad(&unsplit));
    }
    rows.push(Row::choice("gpu.mode", "Split", &mode, &offered, ""));
    if mode == "single" {
        let options = gpus.iter().enumerate().map(|(i, g)| (i.to_string(), s(g, "name"))).collect();
        rows.push(Row::picks("@main-gpu", "The card", &(conf_n(app, "gpu.main_gpu") as usize).to_string(), options, ""));
    }
    let known = |g: &Value| format!("{}, {} free of {}", s(g, "backend"), bytes(n(g, "memory_free")), bytes(n(g, "memory_total")));
    if mode == "priority" {
        rows.push(Row::head("ORDER"));
        let order = gpu_order(app);
        for (place, index) in order.iter().enumerate() {
            let g = &gpus[*index];
            let mut row = Row::thing(&format!("card:{index}"), &format!("{}. {}", place + 1, s(g, "name")), &known(g), "Filled in this order.").enter("");
            if place > 0 {
                row = row.also('K', "up", &format!("card-up:{index}"));
            }
            if place + 1 < order.len() {
                row = row.also('J', "down", &format!("card-down:{index}"));
            }
            rows.push(row);
        }
    } else {
        rows.push(Row::head("CARDS"));
        rows.extend(gpus.iter().map(|g| Row::fact(&s(g, "name"), &known(g))));
    }
    rows.push(Row::head("MEMORY"));
    for (path, label, key, hint) in [
        ("gpu.gpu_only", "Keep every layer on the GPU", "gpu_only", "Refuse a partial load."),
        ("gpu.vram_only", "Use dedicated VRAM only", "vram_only", "No spilling into system RAM."),
    ] {
        let why = why(key);
        rows.push(toggle(app, path, label, hint).disabled(!why.is_empty()));
        if !why.is_empty() {
            rows.push(Row::bad(&why));
        }
    }
    rows
}

// --- Runtimes ----------------------------------------------------------------------

/// How far a fetch says it is: "downloading 4.2 MB of 17.1 MB".
fn share_of(said: &str) -> Option<f64> {
    let (done, all) = said.strip_prefix("downloading ")?.split_once(" of ")?;
    let size = |said: &str| -> Option<f64> {
        let mut parts = said.split_whitespace();
        let many: f64 = parts.next()?.parse().ok()?;
        let unit = parts.next()?.trim_end_matches(|c: char| !c.is_ascii_alphabetic());
        let power = ["B", "KB", "MB", "GB", "TB"].iter().position(|u| *u == unit)?;
        Some(many * 1024f64.powi(power as i32))
    };
    let all = size(all)?;
    (all > 0.0).then_some(size(done)? / all)
}

/// The versions of llama.cpp worth showing: those here, the one running, the
/// one chosen, and the newest there is.
fn llama_rows(l: &Value, rows: &mut Vec<Row>) {
    let (fetching, newest) = (s(l, "fetching"), s(l, "newer"));
    rows.push(Row::head("LLAMA.CPP"));
    if !s(l, "passed_over").is_empty() {
        rows.push(Row::bad(&s(l, "passed_over")));
    }
    for v in list(l, "versions") {
        let tag = s(v, "tag");
        let (running, chosen, installed) = (b(v, "running"), b(v, "chosen"), b(v, "installed"));
        let disk = n(v, "disk");
        if !(running || chosen || installed || disk > 0.0 || tag == newest) {
            continue;
        }
        let going = tag == fetching;
        let size = if installed || disk > 0.0 { disk } else { n(v, "bytes") };
        let enter = if going || running && chosen {
            ""
        } else if chosen {
            "restart on it"
        } else if installed {
            "use"
        } else if b(v, "published") && fetching.is_empty() {
            "install"
        } else {
            ""
        };
        let mut row = Row::thing(&format!("llama:{tag}"), &tag, &if size > 0.0 { bytes(size) } else { String::new() }, "").enter(enter);
        if running {
            row = row.tag("running", theme::good());
        }
        if chosen && !running {
            row = row.tag("next start", theme::lit());
        }
        if !installed && !going {
            row = row.tag("not installed", theme::dim());
        }
        let lacking = words(v, "lacking").join(", ");
        if !lacking.is_empty() {
            row = row.tag(&format!("no {lacking}"), theme::bad());
        }
        let stopped = s(v, "stopped");
        if !stopped.is_empty() {
            row = row.tag("crashed", theme::bad());
        }
        if !running && !chosen && !b(v, "bundled") && disk > 0.0 && !going {
            row = row.also('x', "delete", &format!("llama-remove:{tag}"));
        }
        rows.push(row);
        if !stopped.is_empty() {
            rows.push(Row::note(&format!("Crashed {stopped}")));
        }
        if going {
            let said = s(l, "said");
            rows.push(match share_of(&said) {
                Some(share) => Row::bar(share, &format!("{}{}", crate::chrome::percent(share), text::capitalized(&said))),
                None => Row::note(&if said.is_empty() { "Installing".to_string() } else { text::capitalized(&said) }),
            });
        }
    }
    if !s(l, "error").is_empty() {
        rows.push(Row::bad(&s(l, "error")));
    }
}

/// MLX's packages, where MLX runs.
fn mlx_rows(m: &Value, rows: &mut Vec<Row>) {
    if !b(m, "present") && !b(m, "here") {
        return;
    }
    rows.push(Row::head("MLX"));
    if !b(m, "present") {
        rows.push(Row::button("trainer-install:mlx", "Install", ""));
        return;
    }
    let newest = |key: &str, has: &str| Some(s(m, key)).filter(|x| !x.is_empty() && *x != s(m, has));
    let newer = newest("newest_mlx_lm", "mlx_lm").or_else(|| newest("newest_mlx", "mlx"));
    let has = s(m, "mlx_lm");
    rows.push(Row::fact(&format!("mlx-lm {}", if has.is_empty() { "?" } else { &has }), &format!("mlx {}", s(m, "mlx"))));
    if b(m, "updating") {
        let said = s(m, "said");
        rows.push(Row::note(&if said.is_empty() { "Updating".to_string() } else { text::capitalized(&said) }));
    } else if let Some(newer) = newer {
        rows.push(Row::button("@mlx-update", &format!("Update to {newer}"), ""));
    }
    if !s(m, "error").is_empty() {
        rows.push(Row::bad(&s(m, "error")));
    }
}

fn backend_rows(r: &Value, building: bool, open: bool, rows: &mut Vec<Row>) {
    let id = s(r, "id");
    let (installed, active) = (b(r, "installed"), b(r, "active"));
    let mut facts = Vec::new();
    let tool = s(r, "needs_tool");
    if installed {
        facts.push(if active { count(n(r, "devices") as usize, "device") } else { "no devices".into() });
        facts.push(bytes(n(r, "bytes")));
        facts.push(s(r, "source"));
        facts.push(if s(r, "built_at").is_empty() { String::new() } else { format!("built {}", s(r, "built_at")) });
    } else {
        facts.push("not installed".into());
        facts.push(if tool.is_empty() { String::new() } else { format!("needs {tool}") });
    }
    facts.retain(|x| !x.is_empty());
    let enter = if building { "" } else if installed { "reinstall" } else { "install" };
    let mut row = Row::thing(&format!("runtime:{id}"), &s(r, "name"), &facts.join(", "), &s(r, "blurb"))
        .enter(enter)
        .tag(if active { "active" } else if installed { "idle" } else { "" }, if active { theme::good() } else { theme::dim() })
        .also('m', if open { "less" } else { "more" }, &format!("runtime-more:{id}"));
    if installed && !building {
        row = row.also('x', "remove", &format!("runtime-remove:{id}"));
    }
    rows.push(row);
    // Why it cannot be built here, unless the row has said so.
    let blocker = s(r, "blocker");
    if !installed && !b(r, "buildable") && !blocker.is_empty() && blocker != format!("{tool} is not installed") {
        rows.push(Row::note(&text::capitalized(&blocker)));
    }
    if b(r, "stale") {
        rows.push(Row::bad("Built for another llama.cpp"));
    }
    if !s(r, "missing").is_empty() {
        rows.push(Row::bad(&format!("Missing {}. Reinstall.", s(r, "missing"))));
    }
    if open {
        let built_for = s(r, "llama_tag");
        let modules = list(r, "modules");
        let names: Vec<String> = modules.iter().map(|m| format!("{}{}", s(m, "name"), if b(m, "preferred") && modules.len() > 1 { " (in use)" } else { "" })).collect();
        rows.push(Row::fact("Built for llama.cpp", if built_for.is_empty() { "unknown" } else { &built_for }));
        rows.push(Row::fact("Needs llama.cpp", &s(r, "needs_tag")));
        rows.push(Row::fact(&text::capitalized(&count(modules.len(), "module")), &if names.is_empty() { "none".into() } else { names.join(", ") }));
    }
}

/// The other runtimes, each with a version and a download of its own, and by
/// name the ones that do not run here, under what they need.
fn runner_rows(data: &Value, rows: &mut Vec<Row>) {
    let others = || list(data, "runners").iter().filter(|r| !b(r, "built_in"));
    let here = |r: &&Value| s(r, "needs").is_empty() || !s(r, "installed").is_empty();
    rows.push(Row::head("MORE RUNTIMES"));
    for r in others().filter(here) {
        let id = s(r, "id");
        let (installed, busy) = (s(r, "installed"), b(r, "working") || b(r, "waiting"));
        let formats: Vec<String> = words(r, "formats").iter().map(|f| format_name(f)).collect();
        let mut facts = vec![installed.clone(), formats.join(", ")];
        if !installed.is_empty() {
            facts.push(bytes(n(r, "bytes")));
        } else if n(r, "download") > 0.0 {
            facts.push(format!("{} to download", bytes(n(r, "download"))));
        }
        facts.retain(|x| !x.is_empty());
        let enter = if busy || b(r, "removing") {
            ""
        } else if installed.is_empty() {
            "install"
        } else if b(r, "update") {
            "update"
        } else {
            ""
        };
        let mut row = Row::thing(&format!("runner:{id}"), &s(r, "name"), &facts.join(", "), &s(r, "about")).enter(enter);
        for f in words(r, "runs") {
            row = row.tag(&format!("runs {}", format_name(&f)), theme::good());
        }
        if b(r, "update") && !busy {
            row = row.tag(&format!("{} is out", s(r, "latest")), theme::lit());
        }
        if busy {
            row = row.also('s', "stop", &format!("runner-stop:{id}"));
        } else if !installed.is_empty() && !b(r, "removing") {
            row = row.also('x', "delete", &format!("runner-remove:{id}"));
        }
        rows.push(row);
        if b(r, "removing") {
            rows.push(Row::note("Deleting"));
        } else if busy {
            let said = if b(r, "waiting") { "Waiting".to_string() } else { Some(s(r, "said")).filter(|x| !x.is_empty()).unwrap_or_else(|| "Starting".into()) };
            let part = n(r, "part");
            rows.push(if part >= 0.0 && !b(r, "waiting") { Row::bar(part, &format!("{}{}", crate::chrome::percent(part), said)) } else { Row::note(&said) });
        }
        for why in [s(r, "needs"), s(r, "error")].iter().filter(|x| !x.is_empty()) {
            rows.push(Row::bad(why));
        }
    }
    let mut missing: Vec<(String, Vec<String>)> = Vec::new();
    for r in others().filter(|r| !here(r)) {
        let (needs, name) = (s(r, "needs"), s(r, "name"));
        match missing.iter_mut().find(|m| m.0 == needs) {
            Some(m) => m.1.push(name),
            None => missing.push((needs, vec![name])),
        }
    }
    for (needs, names) in missing {
        rows.push(Row::note(&format!("{needs}: {}", names.join(", "))));
    }
}

/// Which runtime runs the models of a format, for each that more than one
/// here can run.
fn default_rows(data: &Value, rows: &mut Vec<Row>) {
    let mut out = Vec::new();
    for f in list(data, "formats") {
        let id = s(f, "id");
        let able: Vec<(String, String)> = list(data, "runners")
            .iter()
            .filter(|r| words(r, "formats").contains(&id) && !s(r, "installed").is_empty() && s(r, "needs").is_empty() && !b(r, "removing"))
            .map(|r| (s(r, "id"), s(r, "name")))
            .collect();
        if able.len() > 1 {
            let chosen = able.iter().find(|r| r.0 == s(f, "runtime")).unwrap_or(&able[0]).0.clone();
            out.push(Row::picks(&format!("runs-on:{id}"), &s(f, "name"), &chosen, able, ""));
        }
    }
    if !out.is_empty() {
        rows.push(Row::head("MODELS RUN ON"));
        rows.extend(out);
    }
}

fn runtimes(app: &App) -> Vec<Row> {
    let Some(data) = app.data.get("runtimes") else { return vec![Row::note("Looking...")] };
    let runners = app.data.get("runners.list");
    if !b(data, "loadable") {
        let mut rows = vec![Row::note("llama.cpp is built into this build")];
        if let Some(r) = runners {
            runner_rows(r, &mut rows);
            default_rows(r, &mut rows);
        }
        return rows;
    }
    let (llama, mlx) = (app.data.get("llama.versions"), app.data.get("mlx.versions"));
    let said = |v: Option<&Value>, key: &str| v.map(|x| s(x, key)).unwrap_or_default();
    let problem = [said(llama, "check_error"), said(mlx.filter(|m| b(m, "present")), "check_error")].into_iter().find(|x| !x.is_empty());
    let checked = llama.map_or(0.0, |l| n(l, "checked_at"));
    let checking = app.data.contains_key("checking");
    let when = if checking { "Checking".to_string() } else if checked > 0.0 && problem.is_none() { format!("Checked {}", ago(checked)) } else { String::new() };
    let mut rows = vec![toggle(app, "ui.runtime_updates", "Auto-update", "Every runtime here, once a day."), Row::button("@runtimes-check", "Check now", &when).disabled(checking)];
    if let Some(problem) = problem.filter(|_| !checking) {
        rows.push(Row::bad(&problem));
    }
    if let Some(l) = llama {
        llama_rows(l, &mut rows);
    }
    if let Some(m) = mlx {
        mlx_rows(m, &mut rows);
    }
    if let Some(r) = runners {
        runner_rows(r, &mut rows);
        default_rows(r, &mut rows);
    }
    let build = app.data.get("runtime.progress");
    let building = build.is_some_and(|x| b(x, "running"));
    install(build, &format!("Installing {}", said(build, "backend")), "@runtime-cancel", "@runtime-dismiss", &mut rows);
    rows.push(Row::head("LLAMA.CPP BACKENDS"));
    let open = app.data.get("runtime-open").and_then(Value::as_str).unwrap_or_default();
    for r in list(data, "runtimes") {
        backend_rows(r, building, open == s(r, "id"), &mut rows);
    }
    rows.push(Row::head(""));
    rows.push(Row::note(&format!("{}, {}", s(data, "directory"), bytes(n(data, "bytes")))));
    rows
}

// --- Training ----------------------------------------------------------------------

fn training(app: &App) -> Vec<Row> {
    let Some(t) = app.data.get("trainer") else { return vec![Row::note("Looking...")] };
    let going = app.data.get("trainer.progress");
    let installing = going.is_some_and(|x| b(x, "running"));
    let (present, ready) = (b(t, "present"), b(t, "ready"));
    let mut rows = Vec::new();
    install(going, "Installing the trainer", "@trainer-cancel", "@trainer-dismiss", &mut rows);
    rows.push(Row::head("TRAINER"));
    rows.push(if ready {
        Row::told("State", "Ready", theme::good())
    } else if present {
        Row::told("State", "Installed, but not working", theme::bad())
    } else {
        Row::told("State", "Not installed", theme::dim())
    });
    if present {
        let or = |key: &str, none: &str| Some(s(t, key)).filter(|x| !x.is_empty()).unwrap_or_else(|| none.to_string());
        if !s(t, "note").is_empty() {
            rows.push(if ready { Row::note(&s(t, "note")) } else { Row::bad(&s(t, "note")) });
        }
        rows.push(Row::fact("Built for", &s(t, "flavor")));
        rows.push(Row::fact("Python", &or("python", "unknown")));
        rows.push(Row::fact("PyTorch", &or("torch", "not importable")));
        rows.push(Row::fact("Size", &bytes(n(t, "bytes"))));
        if !s(t, "installed_at").is_empty() {
            rows.push(Row::fact("Installed", &s(t, "installed_at")));
        }
        let cards = |key: &str| words(t, key).join(", ");
        if !cards("usable_gpus").is_empty() {
            rows.push(Row::fact("Cards it can train on", &cards("usable_gpus")));
        }
        if !cards("unusable_gpus").is_empty() {
            rows.push(Row::told("Cards it cannot", &cards("unusable_gpus"), theme::bad()));
        }
    }
    rows.push(Row::head("INSTALL"));
    for f in app.data.get("trainer.flavors").and_then(Value::as_array).into_iter().flatten() {
        let id = s(f, "id");
        let does = if present && s(t, "flavor") == id { if ready { "reinstall" } else { "repair" } } else { "install" };
        let mut row = Row::thing(&format!("trainer-install:{id}"), &id, &format!("{} to download, {} on disk", bytes(n(f, "download")), bytes(n(f, "installed"))), &s(f, "note")).enter(if installing { "" } else { does });
        if b(f, "suggested") {
            row = row.tag("recommended", theme::lit());
        }
        rows.push(row);
        rows.push(Row::told("", &words(f, "steps").join(", "), theme::faint()));
    }
    if present {
        rows.push(Row::button("@trainer-remove", "Remove", "").disabled(installing));
    }
    rows.push(Row::head(""));
    rows.push(Row::note(&format!("All in {}. cuda includes NVIDIA's proprietary libraries.", s(t, "directory"))));
    rows
}

// --- Tools -------------------------------------------------------------------------

fn mcp_rows(app: &App, rows: &mut Vec<Row>) {
    rows.push(Row::head("MCP SERVERS"));
    rows.push(Row::note("Programs that give every expert tools. Each runs as you."));
    for (i, one) in at(&app.config, "tools.mcp").and_then(Value::as_array).into_iter().flatten().enumerate() {
        let name = s(one, "name");
        let on = b(one, "enabled");
        let live = known(app, "mcp.status", "servers").iter().find(|x| s(x, "name") == name);
        let error = live.map(|x| s(x, "error")).unwrap_or_default();
        let line = std::iter::once(s(one, "command")).chain(words(one, "args")).collect::<Vec<_>>().join(" ");
        let (said, style) = if !error.is_empty() {
            ("failed".to_string(), theme::bad())
        } else if live.is_some_and(|x| b(x, "running")) {
            (format!("running, {}", count(live.map_or(0.0, |x| n(x, "tools")) as usize, "tool")), theme::good())
        } else {
            (if on { "starts when wanted" } else { "" }.to_string(), theme::dim())
        };
        rows.push(Row::toggle(&format!("mcp-toggle:{i}"), &name, on, "").tag(&said, style).also('x', "remove", &format!("mcp-remove:{i}")));
        rows.push(Row::told("", &line, theme::faint()));
        if !error.is_empty() {
            rows.push(Row::bad(&error));
        }
    }
    rows.push(Row::button("@new", "Add a server", ""));
}

fn tools(app: &App) -> Vec<Row> {
    let open = app.state.project_display();
    let provider = conf(app, "tools.search_provider");
    let mut rows = vec![
        Row::head("PROJECT"),
        Row::fact("Open", if open.is_empty() { "None" } else { &open }),
        slider(app, "tools.actions", "Actions per prompt", (10.0, 200.0, 10.0), ""),
        slider(app, "tools.workshop_timeout", "Command timeout", (5.0, 900.0, 5.0), "Seconds."),
    ];
    let processes = known(app, "processes", "processes");
    if !processes.is_empty() {
        rows.push(Row::head("RUNNING NOW"));
        for one in processes {
            let said = if b(one, "running") { clock(n(one, "seconds") as u64) } else { format!("exited {}", n(one, "status") as i64) };
            rows.push(Row::thing(&format!("process:{}", s(one, "name")), &s(one, "name"), &s(one, "command"), "").tag(&said, theme::dim()).enter("stop"));
        }
    }
    rows.push(Row::head("THE WEB"));
    rows.push(toggle(app, "tools.web_search", "Web search and pages", "Searches leave this machine."));
    if conf_on(app, "tools.web_search") {
        let services = [("duckduckgo", "DuckDuckGo"), ("wikipedia", "Wikipedia"), ("searxng", "searxng"), ("brave", "Brave")];
        rows.push(Row::choice("tools.search_provider", "Search with", &provider, &services, if provider == "duckduckgo" { "No key needed." } else { "" }));
        rows.push(Row::text("tools.search_endpoint", "Endpoint", &conf(app, "tools.search_endpoint"), "http://localhost:8888", if provider == "searxng" { "" } else { "searxng only." }));
        if provider == "brave" {
            rows.push(Row::secret("tools.search_api_key", "API key", &conf(app, "tools.search_api_key"), "None", "Stored in config.json."));
        }
        rows.push(slider(app, "tools.search_results", "Results", (1.0, 20.0, 1.0), ""));
        rows.push(slider(app, "tools.search_timeout", "Search timeout", (2.0, 60.0, 1.0), "Seconds."));
        rows.push(slider(app, "tools.search_rounds", "Searches per prompt", (1.0, 10.0, 1.0), ""));
    }
    rows.push(Row::head("THIS COMPUTER"));
    rows.push(toggle(app, "tools.computer_control", "Let experts use it", "Screenshots, mouse and keyboard, as you."));
    if let Some(kit) = app.data.get("kit.status") {
        rows.push(Row::head("WHAT EXPERTS USE"));
        for piece in list(kit, "pieces") {
            let (said, style) = if b(piece, "missing") {
                ("missing", theme::bad())
            } else if b(piece, "fetched") {
                ("fetched", theme::faint())
            } else {
                ("this machine's", theme::faint())
            };
            rows.push(Row::told(&s(piece, "label"), &text::capitalized(&s(piece, "why")), theme::dim()).tag(said, style));
        }
        let missing: Vec<String> = list(kit, "pieces").iter().filter(|p| b(p, "missing")).map(|p| s(p, "label")).collect();
        if !missing.is_empty() {
            let going = app.state.raw.get("setup").is_some_and(|x| b(x, "running"));
            rows.push(Row::button("@kit-fetch", "Fetch what is missing", &if going { "Fetching".to_string() } else { missing.join(", ") }).disabled(going));
        }
    }
    mcp_rows(app, &mut rows);
    rows
}

// --- Server ------------------------------------------------------------------------

/// Whether it is running, in a word or two, and what a request waits for.
fn server_line(live: &Value, on: bool) -> (String, bool) {
    if !on {
        return (String::new(), false);
    }
    if !s(live, "error").is_empty() {
        return (s(live, "error"), true);
    }
    if !b(live, "listening") {
        return ("Starting".into(), false);
    }
    if !b(live, "answering") {
        return ("Running".into(), false);
    }
    let queued = n(live, "queued") as usize;
    let tail = if queued > 0 { format!(", {queued} queued") } else { String::new() };
    let head = match s(live, "waiting").as_str() {
        "" => "Answering".to_string(),
        "loading" => "Loading".to_string(),
        who => format!("Waiting for {who}"),
    };
    (head + &tail, false)
}

fn addresses(live: &Value, rows: &mut Vec<Row>) {
    let of = |key: &str| live.get("addresses").map(|x| s(x, key)).unwrap_or_default();
    let mut out = Vec::new();
    for (label, key) in [("This machine", "local"), ("This machine, IPv6", "local6"), ("Network", "network"), ("Network, IPv6", "network6")] {
        let url = of(key);
        if !url.is_empty() {
            out.push(Row::item(&format!("copy:{url}"), label, &url, "").enter("copy"));
        }
    }
    if out.is_empty() {
        return;
    }
    // What another computer is given, plainly, as an app's host and port
    // fields ask for them. Shown with the network off too, marked so.
    let port = n(live, "port") as u64;
    let (lan, lan6) = (s(live, "lan"), s(live, "lan6"));
    let hosts = [if lan.is_empty() { lan } else { format!("{lan}:{port}") }, if lan6.is_empty() { lan6 } else { format!("[{lan6}]:{port}") }];
    for host in hosts.iter().filter(|x| !x.is_empty()) {
        out.push(if b(live, "network") { Row::item(&format!("copy:{host}"), "IP and port", host, "").enter("copy") } else { Row::told("IP and port", &format!("{host}, off"), theme::dim()) });
    }
    rows.push(Row::head("ADDRESSES"));
    rows.extend(out);
}

fn server(app: &App) -> Vec<Row> {
    let live = app.state.raw.get("server").unwrap_or(&Value::Null);
    let on = conf_on(app, "server.enabled");
    let (line, wrong) = server_line(live, on);
    let (provider, model) = (conf(app, "server.provider"), conf(app, "server.model"));
    let delegator = conf(app, "router.model");
    let shown = if model.is_empty() {
        format!("Delegator ({})", if delegator.is_empty() { "none" } else { leaf(&delegator) })
    } else {
        leaf(&model).to_string()
    };
    let embeddings = conf(app, "server.embeddings");
    let key = conf(app, "server.api_key");
    // A provider's model is the person's credit: other computers are let at
    // it only with a key.
    let held = !provider.is_empty() && conf_on(app, "server.network") && key.is_empty();
    let mut rows = vec![toggle(app, "server.enabled", "Server", "")];
    if wrong {
        rows.push(Row::bad(&line));
    } else {
        rows[0] = rows[0].clone().tag(&line, theme::lit());
    }
    let chosen = Row::chosen("@server-model", "Model", &shown, "");
    rows.push(if provider.is_empty() { chosen.tag(absent(app, &model), theme::bad()) } else { chosen.tag(&named(app, &provider), theme::lit()) });
    rows.push(Row::chosen("@server-embeddings", "Embeddings", if embeddings.is_empty() { "The model served" } else { leaf(&embeddings) }, "").tag(absent(app, &embeddings), theme::bad()));
    rows.push(slider(app, "server.port", "Port", (1.0, 65535.0, 1.0), ""));
    rows.push(toggle(app, "server.network", "Serve on the local network", "").tag(if held { "needs a key" } else { "" }, theme::bad()));
    let mut secret = Row::secret("server.api_key", "API key", &key, "None", "Empty is open.").also('n', "new", "@server-key");
    if !key.is_empty() {
        secret = secret.also('c', "copy", "@server-key-copy");
    }
    rows.push(secret);
    rows.push(toggle(app, "server.https", "HTTPS", ""));
    if conf_on(app, "server.https") {
        let own = conf(app, "server.certificate");
        rows.push(Row::text("server.certificate", "Certificate", &own, "Self-signed", "").also('b', "browse", "@certificate"));
        if !own.is_empty() {
            rows.push(Row::text("server.certificate_key", "Its key", &conf(app, "server.certificate_key"), "Same file", "").also('b', "browse", "@certificate-key"));
        }
        let print = s(live, "fingerprint");
        if b(live, "https") && !print.is_empty() {
            let mut row = Row::item(&format!("copy:{print}"), "SHA-256", &print, &print).enter("copy");
            if b(live, "own_certificate") {
                row = row.also('n', "new", "@server-certificate");
            }
            rows.push(row);
            let file = s(live, "certificate");
            if b(live, "own_certificate") && !file.is_empty() {
                let shown = s(live, "certificate_shown");
                rows.push(Row::item(&format!("copy:{file}"), "File", if shown.is_empty() { &file } else { &shown }, "").enter("copy"));
            }
        }
    }
    if on {
        addresses(live, &mut rows);
    }
    let recent = list(live, "recent");
    if !recent.is_empty() {
        rows.push(Row::head("RECENT"));
    }
    for r in recent {
        let model = s(r, "model");
        let model = if model.is_empty() { "refused" } else { &model };
        let ms = n(r, "ms");
        let took = if ms < 1000.0 { format!("{ms:.0} ms") } else { format!("{:.1} s", ms / 1000.0) };
        rows.push(if n(r, "status") == 200.0 {
            Row::fact(&ago(n(r, "at")), &format!("{model}, {} in, {} out, {took}", n(r, "prompt"), n(r, "completion")))
        } else {
            Row::told(&ago(n(r, "at")), &format!("{model}, {}", n(r, "status")), theme::bad())
        });
    }
    rows
}

// --- About -------------------------------------------------------------------------

fn source_rows(app: &App, rows: &mut Vec<Row>) {
    let Some(me) = app.data.get("self.source") else { return };
    rows.push(Row::head("CRUCIBLE'S OWN SOURCE"));
    if !b(me, "found") {
        let why = s(me, "why");
        rows.push(Row::note(if why.is_empty() { "Not found" } else { &why }));
        rows.push(Row::button("@self-choose", "Choose its folder", ""));
        return;
    }
    rows.push(Row::item("@self-open", "Folder", &s(me, "root"), "").enter("work in it").also('b', "choose another", "@self-choose"));
    if me.get("rebuilding").is_none() {
        return;
    }
    let going = b(me, "rebuilding");
    let status = me.get("status").and_then(Value::as_i64).unwrap_or(-1);
    let (said, style) = if going { ("Rebuilding", theme::lit()) } else if status == 0 { ("Built", theme::good()) } else if status > 0 { ("The build failed", theme::bad()) } else { ("", theme::dim()) };
    rows.push(Row::button("@self-rebuild", "Rebuild", "").disabled(going).tag(said, style));
    let log = s(me, "log");
    if !log.is_empty() {
        let all: Vec<&str> = log.lines().collect();
        rows.push(Row::lines(all[all.len().saturating_sub(12)..].iter().map(|l| Line::from(Span::styled(text::clean(l), theme::faint()))).collect()));
    }
}

fn about(app: &App) -> Vec<Row> {
    let Some(a) = app.data.get("about") else { return vec![Row::note("Reading...")] };
    let newer = a.get("update").unwrap_or(&Value::Null);
    let available = b(newer, "available");
    let checked = n(newer, "checked_at");
    let mut rows = vec![Row::head(&format!("CRUCIBLE {}", s(a, "version")))];
    if available {
        rows.push(Row::button("@update", &format!("Update to {}", s(newer, "latest")), ""));
    } else if s(newer, "latest").is_empty() && checked > 0.0 {
        rows.push(Row::bad("GitHub did not answer"));
    } else {
        rows.push(Row::note(if s(newer, "latest").is_empty() { "Not checked yet" } else { "Up to date" }));
    }
    let checking = app.data.contains_key("asking");
    rows.push(Row::button("@update-check", "Check now", &if checking { "Asking".to_string() } else if checked > 0.0 { format!("Checked {}", ago(checked)) } else { String::new() }).disabled(checking));
    rows.push(toggle(app, "ui.check_updates", "Check for new versions", "Daily, from GitHub."));
    rows.push(toggle(app, "ui.prereleases", "Pre-releases", ""));
    rows.push(Row::button("@licenses", "Licenses", "What it is built with"));
    source_rows(app, &mut rows);
    rows.push(Row::head("WHAT LEAVES THIS MACHINE"));
    rows.push(Row::note("The version check, web searches, model searches and downloads, first-start downloads, base models for training, and prompts to providers."));
    rows.push(Row::head("FILES"));
    let files = a.get("files").unwrap_or(&Value::Null);
    for (label, key) in [("Configuration", "config"), ("Models", "models"), ("Runtimes", "runtimes"), ("Python", "python"), ("Projects and history", "projects"), ("Everything else", "data"), ("Log", "log"), ("Crash reports", "crashes")] {
        if !s(files, key).is_empty() {
            rows.push(Row::fact(label, &s(files, key)));
        }
    }
    rows.push(Row::head("TRUSTED FOLDERS"));
    let trusted = words(a, "trusted");
    if trusted.is_empty() {
        rows.push(Row::note("None"));
    } else {
        rows.extend(trusted.iter().map(|folder| Row::note(&homely(folder))));
        rows.push(Row::button("@trust-clear", "Clear trusted folders", ""));
    }
    rows
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::engine::Engine;

    fn app() -> App {
        let mut app = App::new(Engine::none(), "/".into(), false);
        app.config = json!({"gpu": {"mode": "priority", "priority": [2, 0, 9]}, "router": {"model": "a/LFM2.5-1.2B-Instruct-Q4_K_M.gguf"}});
        app
    }

    fn ids(rows: &[Row]) -> Vec<&str> {
        rows.iter().filter(|r| r.can_land()).map(|r| r.id.as_str()).collect()
    }

    #[test]
    fn every_page_is_made_from_nothing_and_from_what_is_odd() {
        let mut app = app();
        for page in 0..PAGES.len() {
            rows(&app, page);
        }
        for name in ["models", "devices", "runtimes", "llama.versions", "mlx.versions", "runtime.progress", "trainer", "trainer.flavors", "trainer.progress", "processes", "kit.status", "mcp.status", "self.source", "about", "providers", "runners.list"] {
            app.data.insert(name.into(), json!({"runtimes": 4, "loadable": true, "gpus": [{}], "versions": [null, {"running": true}], "phase": "failed", "log": "not a list", "present": true, "found": true, "runners": [null, {"formats": 3}, {"id": "x", "working": true}], "formats": [{}, 4], "models": [{}, 5], "cannot": []}));
        }
        app.config = json!({"tools": {"mcp": [{}, 4]}, "experts": "none"});
        for page in 0..PAGES.len() {
            rows(&app, page);
        }
    }

    #[test]
    fn a_card_the_order_does_not_mention_is_last_and_one_that_is_gone_is_not_there() {
        let mut app = app();
        app.data.insert("devices".into(), json!({"gpus": [{"name": "a"}, {"name": "b"}, {"name": "c"}]}));
        assert_eq!(gpu_order(&app), vec![2, 0, 1]);
        let rows = hardware(&app);
        let cards: Vec<&Row> = rows.iter().filter(|r| r.id.starts_with("card:")).collect();
        assert_eq!(cards.iter().map(|r| r.more.len()).collect::<Vec<_>>(), vec![1, 2, 1]);
        assert_eq!(cards[0].label, "1. c");
    }

    #[test]
    fn a_split_that_cannot_work_is_not_offered() {
        let mut app = app();
        app.config = json!({"gpu": {"mode": "auto"}});
        app.data.insert("devices".into(), json!({"gpus": [{"name": "a"}], "support": {"split": "one card"}}));
        let rows = hardware(&app);
        let crate::form::Kind::Choice { options, .. } = &rows.iter().find(|r| r.id == "gpu.mode").unwrap().kind else { panic!() };
        assert_eq!(options.iter().map(|o| o.0.as_str()).collect::<Vec<_>>(), vec!["auto", "single"]);
    }

    #[test]
    fn a_better_delegator_is_offered_only_where_the_cards_hold_it() {
        let mut app = app();
        app.data.insert("models".into(), json!({"models": [{"name": "a/LFM2.5-1.2B-Instruct-Q4_K_M.gguf", "format": "gguf"}]}));
        assert!(!ids(&general(&app)).contains(&"@delegator"));
        app.data.insert("devices".into(), json!({"gpus": [{"memory_total": 12_000_000_000u64}]}));
        assert!(ids(&general(&app)).contains(&"@delegator"));
        assert_eq!(delegator_here(&app, 1).as_deref(), Some("a/LFM2.5-1.2B-Instruct-Q4_K_M.gguf"));
        assert_eq!(delegator_here(&app, 0), None);
        // One nobody measured is left alone.
        app.config["router"]["model"] = json!("Something-Else.gguf");
        assert!(!ids(&general(&app)).contains(&"@delegator"));
        // With nothing here at all there is always something to get.
        app.data.insert("models".into(), json!({"models": []}));
        assert!(ids(&general(&app)).contains(&"@delegator"));
    }

    #[test]
    fn a_fetch_says_how_far_it_is() {
        assert_eq!(share_of("downloading 5 MB of 10 MB"), Some(0.5));
        assert_eq!(share_of("downloading 512.0 KB of 1.0 MB, backends"), Some(0.5));
        for odd in ["unpacking", "downloading", "downloading x of y", "downloading 1 MB of 0 MB", "downloading 4 MB"] {
            assert_eq!(share_of(odd), None, "{odd}");
        }
    }

    #[test]
    fn a_version_of_llama_does_what_there_is_left_to_do_with_it() {
        let l = json!({"newer": "b3", "versions": [
            {"tag": "b1", "running": true, "chosen": true, "installed": true, "bundled": true, "disk": 5},
            {"tag": "b2", "installed": true, "disk": 5},
            {"tag": "b3", "published": true, "bytes": 9},
            {"tag": "b0", "published": true, "bytes": 9}]});
        let mut rows = Vec::new();
        llama_rows(&l, &mut rows);
        let does: Vec<(&str, &str, usize)> = rows.iter().filter(|r| r.can_land()).map(|r| (r.label.as_str(), r.enter, r.more.len())).collect();
        assert_eq!(does, vec![("b1", "", 0), ("b2", "use", 1), ("b3", "install", 0)]);
    }

    #[test]
    fn a_runtime_does_what_there_is_left_to_do_with_it() {
        let row = |id: &str, more: Value| {
            let mut out = json!({"id": id, "name": id.to_uppercase(), "formats": ["gguf"], "runs": [], "needs": "", "installed": "", "part": -1.0});
            crate::state::merge(&mut out, &more);
            out
        };
        let data = json!({"runners": [
            row("llama.cpp", json!({"built_in": true, "installed": "b1"})),
            row("a", json!({"installed": "1", "latest": "2", "update": true, "bytes": 5, "runs": ["gguf"]})),
            row("b", json!({"installed": "1", "latest": "1", "formats": ["gguf", "safetensors"]})),
            row("c", json!({"download": 9})),
            row("d", json!({"working": true, "said": "Downloading", "part": 0.5})),
            row("e", json!({"needs": "Linux only", "formats": ["safetensors"]})),
            row("f", json!({"needs": "Needs a card"})),
            row("g", json!({"needs": "Linux only"}))],
            "formats": [{"id": "gguf", "name": "GGUF", "runtime": "a"}, {"id": "safetensors", "name": "Safetensors", "runtime": ""}]});
        let mut rows = Vec::new();
        runner_rows(&data, &mut rows);
        let does: Vec<(&str, &str, Vec<&str>)> = rows.iter().filter(|r| r.can_land()).map(|r| (r.label.as_str(), r.enter, r.more.iter().map(|m| m.1).collect())).collect();
        assert_eq!(does, vec![("A", "update", vec!["delete"]), ("B", "", vec!["delete"]), ("C", "install", vec![]), ("D", "", vec!["stop"])]);
        // The ones that do not run here, by name under what they need.
        let notes: Vec<&str> = rows.iter().map(|r| r.label.as_str()).filter(|l| l.contains(": ")).collect();
        assert_eq!(notes, vec!["Linux only: E, G", "Needs a card: F"]);
        // A choice only where there are two to choose from, llama.cpp among them.
        let mut rows = Vec::new();
        default_rows(&data, &mut rows);
        assert_eq!(ids(&rows).iter().filter(|x| !x.is_empty()).collect::<Vec<_>>(), vec![&"runs-on:gguf"]);
        let crate::form::Kind::Choice { options, .. } = &rows[1].kind else { panic!() };
        assert_eq!(options.iter().map(|o| o.0.as_str()).collect::<Vec<_>>(), vec!["llama.cpp", "a", "b"]);
    }

    #[test]
    fn an_expert_can_have_a_runtime_of_its_own_where_there_are_two() {
        let mut app = app();
        let seat = Expert { id: "writing".into(), ..Default::default() };
        let offered = |app: &App| expert_row(app, &seat).more.iter().any(|m| m.1 == "runtime");
        let (llama, small) = (json!({"id": "llama.cpp", "name": "llama.cpp", "formats": ["gguf"]}), json!({"id": "smallm", "name": "SmaLLM", "formats": ["gguf"]}));
        app.config = json!({"experts": [{"id": "writing", "model": "a.gguf"}]});
        let models = json!([{"name": "someone/a.gguf", "format": "gguf"}]);
        app.data.insert("models".into(), json!({"models": models, "runtimes": [llama]}));
        assert!(!offered(&app));
        app.data.insert("models".into(), json!({"models": models, "runtimes": [llama, small]}));
        assert!(offered(&app));
        assert_eq!(usual_for(&app, "writing").unwrap().1, "llama.cpp");
        app.config["runtimes"] = json!({"gguf": "smallm"});
        assert_eq!(usual_for(&app, "writing").unwrap().1, "SmaLLM");
        // One that does not read the model is not among them, chosen or not.
        app.data.insert("models".into(), json!({"models": [{"name": "someone/a.gguf", "format": "gguf", "refused": ["smallm"]}], "runtimes": [llama, small]}));
        assert!(!offered(&app));
        assert_eq!(usual_for(&app, "writing").unwrap().1, "llama.cpp");
    }

    #[test]
    fn a_model_can_need_more_than_a_runtime_for_its_format() {
        let mut app = app();
        app.data.insert("models".into(), json!({"cannot": {"exl3": "Needs a runtime for EXL3"}}));
        assert_eq!(model_cannot(&app, &json!({"name": "a", "format": "safetensors"})), "");
        assert_eq!(model_cannot(&app, &json!({"name": "a", "format": "safetensors", "cannot": "Needs vLLM"})), "Needs vLLM");
        assert_eq!(model_cannot(&app, &json!({"name": "a", "format": "exl3", "cannot": "Needs vLLM"})), "Needs a runtime for EXL3");
        assert_eq!(model_cannot(&app, &json!({"name": "a.gguf"})), "");
    }

    #[test]
    fn the_server_says_what_it_is_waiting_for() {
        let live = json!({"listening": true, "answering": true, "waiting": "a reply", "queued": 2});
        assert_eq!(server_line(&live, true), ("Waiting for a reply, 2 queued".into(), false));
        assert_eq!(server_line(&json!({"error": "the port is taken"}), true), ("the port is taken".into(), true));
        assert_eq!(server_line(&live, false), (String::new(), false));
        let mut rows = Vec::new();
        addresses(&json!({"addresses": {"local": "http://localhost:1/v1"}, "lan": "10.0.0.2", "lan6": "fe80::1", "port": 1}), &mut rows);
        assert_eq!(rows.len(), 4);
        assert!(!rows[2].can_land());
    }
}
