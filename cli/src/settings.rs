// SPDX-License-Identifier: MIT
//! /settings: what the rows of its pages do. What is on each page is in
//! pages.rs.
//!
//! Every control applies the moment it is changed, as in the app. The screen
//! shows the change at once and the engine is told: a slider being held down
//! is one change once it stops, not forty.

use crate::app::{App, Screen};
use crate::chrome;
use crate::form::{self, stepped, Did, Form, Kind, Row};
use crate::models;
use crate::overlay::{Item, Wanted as Look};
use crate::pages::{self, conf, conf_on, known, leaf, seat_of, DELEGATORS, PAGES};
use crate::screens::{self, Page};
use crate::state::{at, b, list, merge, n, s, words};
use crate::text::{self, bytes};
use crate::theme;
use ratatui::crossterm::event::{KeyCode, KeyEvent, KeyModifiers};
use ratatui::layout::Rect;
use ratatui::text::{Line, Span};
use ratatui::Frame;
use serde_json::{json, Map, Value};
use std::time::{Duration, Instant};

#[derive(Default)]
pub struct Settings {
    page: usize,
    /// Each page is as it was left when it is come back to.
    forms: [Form; PAGES.len()],
    /// Where the names of the pages are, when there is room for them.
    nav: Rect,
    /// When what is going on was last asked about, and whether an answer is
    /// still to come.
    asked: Option<Instant>,
    asking: usize,
    /// When to ask how the MCP servers are doing once more: each starts on
    /// its own time.
    mcp_again: Option<Instant>,
}

/// The delegator being fetched, by its place in the list, and the one that
/// was chosen when it was asked for.
pub struct Wanted {
    which: usize,
    over: String,
}

impl Settings {
    pub fn open(name: &str) -> Settings {
        let wanted = name.to_lowercase();
        let page = PAGES.iter().position(|(id, label)| *id == wanted || label.to_lowercase() == wanted).unwrap_or(0);
        Settings { page, ..Default::default() }
    }

    fn turn(&mut self, by: isize) {
        self.page = (self.page as isize + by).rem_euclid(PAGES.len() as isize) as usize;
    }
}

fn me(app: &mut App) -> Option<&mut Settings> {
    match &mut app.screen {
        Screen::Settings(x) => Some(x),
        _ => None,
    }
}

/// All of it at once. The pages share most of it, and none waits for another.
pub fn entering(app: &mut App) {
    for method in [
        "models", "providers", "runtimes", "devices", "trainer", "trainer.flavors", "about", "llama.versions", "mlx.versions", "runners.list",
        "runtime.progress", "trainer.progress", "processes", "kit.status", "mcp.status", "self.source",
    ] {
        app.fetch(method);
    }
    app.reload_config();
}

// --- following what goes on ---------------------------------------------------------

/// What on these pages is going on, by what is asked about it.
fn going(app: &App) -> Vec<&'static str> {
    let on = |name: &str, key: &str| app.data.get(name).is_some_and(|x| b(x, key));
    let mut out = Vec::new();
    if on("runtime.progress", "running") {
        out.push("runtime.progress");
    }
    if on("trainer.progress", "running") {
        out.push("trainer.progress");
    }
    if app.data.get("llama.versions").is_some_and(|x| !s(x, "fetching").is_empty()) {
        out.push("llama.versions");
    }
    if on("mlx.versions", "updating") {
        out.push("mlx.versions");
    }
    if known(app, "runners.list", "runners").iter().any(|r| b(r, "working") || b(r, "waiting") || b(r, "removing")) {
        out.push("runners.list");
    }
    if on("self.source", "rebuilding") {
        out.push("self.source");
    }
    out
}

pub fn waiting(app: &App) -> bool {
    matches!(&app.screen, Screen::Settings(x) if x.mcp_again.is_some()) || !going(app).is_empty()
}

/// Ask how what is going on is doing, and again for what it changed once it
/// has ended.
pub fn follow(app: &mut App) {
    let wanted = going(app);
    let Some(x) = me(app) else { return };
    let again = x.mcp_again.is_some_and(|t| t <= Instant::now());
    if again {
        x.mcp_again = None;
    }
    let soon = x.asked.is_some_and(|t| t.elapsed() < Duration::from_millis(600));
    let ask = x.asking == 0 && !soon && !wanted.is_empty();
    if ask {
        x.asked = Some(Instant::now());
        x.asking = wanted.len();
    }
    if again {
        app.fetch("mcp.status");
    }
    if !ask {
        return;
    }
    for name in wanted {
        app.call(name, json!({}), move |app, result| {
            if let Some(x) = me(app) {
                x.asking = x.asking.saturating_sub(1);
            }
            let Ok(value) = result else { return };
            app.data.insert(name.to_string(), value);
            if going(app).contains(&name) {
                return;
            }
            for changed in match name {
                "runtime.progress" | "llama.versions" => &["runtimes", "devices"][..],
                "trainer.progress" => &["trainer", "mlx.versions"],
                "runners.list" => &["models"],
                _ => &[],
            } {
                app.fetch(changed);
            }
        });
    }
}

/// What was looked up under `name` has come.
pub fn fetched(app: &mut App, name: &str) {
    if name != "models" {
        return;
    }
    let Some(wanted) = &app.fetching_delegator else { return };
    // Another was chosen meanwhile, and that was a choice.
    if conf(app, "router.model") != wanted.over {
        app.fetching_delegator = None;
        return;
    }
    if let Some(name) = pages::delegator_here(app, wanted.which) {
        app.fetching_delegator = None;
        app.say(&format!("{} is the delegator now", leaf(&name)));
        app.configure(json!({"router": {"model": name}}));
    }
}

// --- changing things ----------------------------------------------------------------

/// A dotted path as the nested patch that sets it.
fn patch_of(path: &str, value: Value) -> Value {
    path.rsplit('.').fold(value, |inner, key| {
        let mut object = Map::new();
        object.insert(key.to_string(), inner);
        Value::Object(object)
    })
}

/// Tell the engine of a slider that has stopped.
pub fn flush(app: &mut App) {
    if let Some((_, patch)) = app.unsaved.take() {
        app.configure(patch);
    }
}

pub fn tick(app: &mut App) {
    if app.unsaved.as_ref().is_some_and(|(at, _)| at.elapsed() > Duration::from_millis(250)) {
        flush(app);
    }
}

/// One step of a slider: shown now, saved once it stops.
fn slide(app: &mut App, path: &str, value: Value) {
    let patch = patch_of(path, value);
    merge(&mut app.config, &patch);
    let mut all = app.unsaved.take().map_or(json!({}), |(_, all)| all);
    merge(&mut all, &patch);
    app.unsaved = Some((Instant::now(), all));
}

/// Do something, say so if it failed, and ask again for what it changed.
fn doing(app: &mut App, method: &str, params: Value, changed: &'static [&'static str]) {
    app.call(method, params, move |app, result| done(app, result, changed));
}

fn done(app: &mut App, result: Result<Value, String>, changed: &'static [&'static str]) {
    if let Err(error) = result {
        app.fail(&error);
    }
    for name in changed {
        app.fetch(name);
    }
    app.reload_config();
}

/// Look `name` up again after something was made, and go to its row.
fn show_new(app: &mut App, name: &'static str, row: String) {
    app.call(name, json!({}), move |app, result| {
        let Ok(value) = result else { return };
        if name == "config" { app.config = value } else { app.data.insert(name.into(), value); }
        if let Some(x) = me(app) {
            x.forms[x.page].land_on(&row);
        }
    });
}

/// Take the engine's word for what `name` is after doing something to it.
fn doing_then_follow(app: &mut App, method: &str, params: Value, name: &'static str) {
    if let Some(x) = me(app) {
        x.asked = None;
    }
    doing(app, method, params, match name {
        "runtime.progress" => &["runtime.progress"],
        "trainer.progress" => &["trainer.progress", "trainer"],
        "llama.versions" => &["llama.versions"],
        "mlx.versions" => &["mlx.versions"],
        "runners.list" => &["runners.list"],
        _ => &["self.source"],
    });
}

fn set_models_dir(app: &mut App, path: &str) {
    app.call("config.set", json!({"models_dir": path}), |app, result| {
        if let Err(error) = result {
            app.fail(&error);
        }
        app.fetch("models");
        app.fetch("about");
        app.reload_config();
    });
}

/// What was typed or chosen for a row.
fn change(app: &mut App, id: &str, value: Value) {
    let typed = value.as_str().unwrap_or("").to_string();
    if let Some(i) = id.strip_prefix("mcp-toggle:").and_then(|x| x.parse::<usize>().ok()) {
        let mut servers = mcp_servers(app);
        if let Some(one) = servers.get_mut(i).filter(|x| x.is_object()) {
            one["enabled"] = value;
        }
        return set_mcp(app, servers);
    }
    if let Some(format) = id.strip_prefix("runs-on:") {
        // The first there is runs them where nothing is chosen.
        let usual = pages::able(app, format).first().is_some_and(|r| r.0 == typed);
        let named = if usual { String::new() } else { typed };
        return doing(app, "runners.use", json!({"format": format, "id": named}), &["runners.list", "models"]);
    }
    match id {
        "models_dir" => set_models_dir(app, typed.trim()),
        "@theme" => {
            app.set_theme(&typed);
            app.remember("cli_theme", json!(typed));
        }
        "@main-gpu" => app.configure(json!({"gpu": {"main_gpu": typed.parse::<u64>().unwrap_or(0)}})),
        "ui.prereleases" => {
            app.configure(patch_of(id, value));
            // What the last check found was the newest of the other kind.
            if conf_on(app, "ui.check_updates") { check_updates(app) } else { app.fetch("about") }
        }
        path => app.configure(patch_of(path, value)),
    }
}

fn check_updates(app: &mut App) {
    app.data.insert("asking".into(), Value::Null);
    app.call("update.check", json!({}), |app, result| {
        app.data.remove("asking");
        if let Err(error) = result {
            app.fail(&error);
        }
        app.fetch("about");
    });
}

/// All at once, each answering for itself: MLX's takes pip a few seconds.
fn check_runtimes(app: &mut App) {
    let mlx = app.data.get("mlx.versions").is_some_and(|m| b(m, "present"));
    app.data.insert("checking".into(), json!(if mlx { 3 } else { 2 }));
    if mlx {
        ask_newest(app, "mlx.check", "mlx.versions");
    }
    ask_newest(app, "llama.check", "llama.versions");
    ask_newest(app, "runners.check", "runners.list");
}

fn ask_newest(app: &mut App, method: &str, name: &'static str) {
    app.call(method, json!({}), move |app, result| {
        let left = app.data.get("checking").and_then(Value::as_u64).unwrap_or(1).saturating_sub(1);
        if left == 0 {
            app.data.remove("checking");
        } else {
            app.data.insert("checking".into(), json!(left));
        }
        match result {
            Ok(value) => {
                app.data.insert(name.into(), value);
            }
            Err(error) => {
                if let Some(had) = app.data.get_mut(name).filter(|x| x.is_object()) {
                    had["check_error"] = json!(error);
                }
            }
        }
    });
}

// --- models, for a seat -------------------------------------------------------------

fn split_model(value: &str) -> (&str, &str) {
    value.split_once('|').unwrap_or(("", value))
}

/// One of the models folder's. Of a format nothing here runs, it is there to
/// be seen, with what is in the way.
fn file_item(app: &App, m: &Value, chosen: &str) -> Item {
    let (name, format) = (s(m, "name"), s(m, "format"));
    let size = bytes(n(m, "bytes"));
    let hint = if pages::is_gguf(m) {
        size
    } else if pages::cannot_run(app, &format).is_empty() {
        format!("{}, {size}", pages::format_name(&format))
    } else if format == "mlx" {
        "MLX, cannot run here".into()
    } else {
        format!("{}, needs a runtime", pages::format_name(&format))
    };
    let off = !pages::is_gguf(m) && !pages::cannot_run(app, &format).is_empty();
    Item::new(&name, &name).hint(&hint).on(name == chosen).off(off)
}

/// The models folder's.
fn file_items(app: &App, chosen: &str, gguf_only: bool) -> Vec<Item> {
    known(app, "models", "models").iter().filter(|m| pages::is_gguf(m) || !gguf_only || s(m, "name") == chosen).map(|m| file_item(app, m, chosen)).collect()
}

fn provider_items(app: &App, chosen: &str, said: &str) -> Vec<Item> {
    let mut out = Vec::new();
    for pv in known(app, "providers", "providers") {
        let id = s(pv, "id");
        let models = words(pv, "models");
        if models.is_empty() {
            continue;
        }
        out.push(Item::head(&format!("{}{}", s(pv, "name"), if b(pv, "on_your_network") { "" } else { said })));
        out.extend(models.iter().map(|m| Item::new(m, &format!("{id}|{m}")).on(format!("{id}|{m}") == chosen)));
    }
    out
}

/// Everything a seat can be pointed at.
fn seat_items(app: &App, chosen: &str, local: bool) -> Vec<Item> {
    let mut items = vec![Item::new("(none)", "").on(chosen.is_empty())];
    items.extend(file_items(app, chosen, false));
    if local {
        // The delegator is llama.cpp's or MLX's.
        let routes = |name: &str| known(app, "models", "models").iter().any(|m| s(m, "name") == name && (pages::is_gguf(m) || s(m, "format") == "mlx"));
        items.retain(|x| x.value.is_empty() || x.value == chosen || routes(&x.value));
    } else {
        items.extend(provider_items(app, chosen, ", leaves this machine"));
    }
    items
}

/// What an expert's model runs on: what its format's models do, or a runtime
/// of its own.
fn choose_expert_runtime(app: &mut App, id: String) {
    let own = seat_of(app, &id).map(|x| s(x, "runtime")).unwrap_or_default();
    let format = pages::format_of(app, &id).unwrap_or_else(|| "gguf".into());
    let usual = pages::usual(app, &format).map(|r| r.1).unwrap_or_default();
    let mut items = vec![Item::new("Default", "").hint(&usual).on(own.is_empty())];
    let able = pages::able(app, &format);
    items.extend(able.iter().map(|(id, name)| Item::new(name, id).on(*id == own)));
    if !own.is_empty() && !able.iter().any(|r| r.0 == own) {
        items.push(Item::new(&pages::runner_name(app, &own), &own).hint("not here").on(true));
    }
    let title = format!("Runtime for {}", app.state.expert_name(&id));
    app.pick(&title, items, move |app, item| doing(app, "expert.runtime", json!({"id": id, "runtime": item.value}), &[]));
}

/// Install a runtime, or the newer one there is of it.
fn install_runner(app: &mut App, id: &str) {
    let Some(r) = known(app, "runners.list", "runners").iter().find(|r| s(r, "id") == id) else { return };
    if s(r, "installed").is_empty() || b(r, "update") {
        doing_then_follow(app, "runners.install", json!({"id": id}), "runners.list");
    }
}

fn choose_expert_model(app: &mut App, id: String) {
    let of = |key: &str| seat_of(app, &id).map(|x| s(x, key)).unwrap_or_default();
    let (model, provider) = (of("model"), of("provider"));
    let chosen = if provider.is_empty() { model } else { format!("{provider}|{model}") };
    let title = format!("Model for {}", app.state.expert_name(&id));
    let items = seat_items(app, &chosen, false);
    app.pick(&title, items, move |app, item| {
        let (provider, model) = split_model(&item.value);
        doing(app, "expert.set", json!({"id": id, "model": model, "provider": provider}), &["providers"]);
    });
}

fn choose_server_model(app: &mut App) {
    let (provider, model) = (conf(app, "server.provider"), conf(app, "server.model"));
    let chosen = if provider.is_empty() { model } else { format!("{provider}|{model}") };
    let delegator = conf(app, "router.model");
    let mut items = vec![Item::new("Delegator", "").hint(if delegator.is_empty() { "none" } else { leaf(&delegator) }).on(chosen.is_empty())];
    let seats: Vec<Item> = list(&app.config, "experts")
        .iter()
        .filter(|x| !s(x, "model").is_empty() && s(x, "provider").is_empty())
        .map(|x| Item::new(&app.state.expert_name(&s(x, "id")), &s(x, "model")).hint(leaf(&s(x, "model"))).on(s(x, "model") == chosen))
        .collect();
    if !seats.is_empty() {
        items.push(Item::head("Experts"));
        items.extend(seats);
    }
    let files = file_items(app, &chosen, false);
    if !files.is_empty() {
        items.push(Item::head("Models folder"));
        items.extend(files);
    }
    items.extend(provider_items(app, &chosen, ", others need a key"));
    app.pick("Model to serve", items, |app, item| {
        let (provider, model) = split_model(&item.value);
        app.configure(json!({"server": {"provider": provider, "model": model}}));
    });
}

// --- experts ------------------------------------------------------------------------

fn new_expert(app: &mut App) {
    app.type_in("New expert", "Rust Async, Tax Law, Kubernetes", "", false, false, |app, name| {
        let name = name.trim().to_string();
        if name.is_empty() {
            return;
        }
        app.type_in("What it knows", "Used for routing.", "", false, false, move |app, description| {
            let items = seat_items(app, "", false);
            app.pick("Its model", items, move |app, item| {
                let (provider, model) = split_model(&item.value);
                app.call("expert.add", json!({"name": name, "description": description, "model": model, "provider": provider}), |app, result| {
                    match result {
                        Ok(reply) => show_new(app, "config", format!("expert:{}", s(&reply, "id"))),
                        Err(error) => app.fail(&error),
                    }
                    app.fetch("providers");
                });
            });
        });
        app.verb("next");
    });
    app.verb("next");
}

/// Everything about an expert but its model: each of it is changed on its
/// own, and the list of them stays until it is put away.
fn edit_expert(app: &mut App, id: String) {
    let Some(seat) = seat_of(app, &id).cloned() else { return };
    let name = s(&seat, "name");
    let name = if name.is_empty() { app.state.expert_name(&id) } else { name };
    let fields = [
        ("name", "Name", name.clone(), "", false),
        ("tag", "Tag", s(&seat, "tag"), "One to four letters.", false),
        ("description", "Description", s(&seat, "blurb"), "Used for routing.", true),
        ("keywords", "Keywords", words(&seat, "keywords").join(", "), "Comma separated. Used without a delegator.", false),
        ("examples", "Examples", words(&seat, "examples").join("\n"), "Questions it should take, one per line.", true),
    ];
    let items = fields.iter().map(|(field, label, value, _, _)| Item::new(label, field).hint(&text::one_line(value))).collect();
    app.pick(&format!("Edit {name}"), items, move |app, item| {
        let Some((field, label, value, hint, long)) = fields.into_iter().find(|f| f.0 == item.value) else { return };
        app.type_in(label, hint, &value, false, long, move |app, typed| {
            app.call("expert.edit", json!({"id": id, field: typed}), move |app, result| {
                if let Err(error) = result {
                    app.fail(&error);
                }
                app.call("config", json!({}), move |app, result| {
                    if let Ok(config) = result {
                        app.config = config;
                    }
                    if app.overlay.is_none() && matches!(app.screen, Screen::Settings(_)) {
                        edit_expert(app, id);
                        app.pick_at(field);
                    }
                });
            });
        });
    });
}

// --- providers ----------------------------------------------------------------------

fn host_of(address: &str) -> String {
    let after = address.split_once("://").map_or(address, |(_, x)| x);
    after.split(['/', ':', '?', '#']).next().filter(|x| !x.is_empty()).unwrap_or("Provider").to_string()
}

fn new_provider(app: &mut App) {
    let services = known(app, "providers", "known").to_vec();
    let mut items = vec![Item::new("Custom", "").hint("Any address")];
    items.extend(services.iter().map(|k| Item::new(&s(k, "name"), &s(k, "name")).hint(&s(k, "note"))));
    app.pick("Add a provider", items, move |app, item| {
        let preset = services.into_iter().find(|k| s(k, "name") == item.value).unwrap_or(Value::Null);
        let address = match s(&preset, "base_url") {
            url if url.is_empty() && s(&preset, "kind") == "anthropic" => "https://api.anthropic.com".to_string(),
            url => url,
        };
        app.type_in("Its address", "https://api.example.com/v1", &address, false, false, move |app, address| {
            let address = address.trim().to_string();
            if address.is_empty() {
                return app.fail("It needs an address");
            }
            let name = if item.value.is_empty() { host_of(&address) } else { item.value };
            let variable = s(&preset, "key_variable");
            let hint = if variable.is_empty() { "A key, or env:NAME. Stored in config.json.".to_string() } else { format!("A key, env:NAME, or empty for ${variable}. Stored in config.json.") };
            app.type_in("Its API key", &hint, "", true, false, move |app, key| {
                let mut request = json!({"base_url": address, "name": name});
                if !key.trim().is_empty() {
                    request["api_key"] = json!(key.trim());
                }
                choose_provider_model(app, request, String::new());
            });
            app.verb("next");
        });
        app.verb("next");
    });
}

/// A model, from what the provider lists, or typed: one it does not list can
/// still be one it answers with.
fn choose_provider_model(app: &mut App, request: Value, chosen: String) {
    app.say("Asking for its models");
    app.call("provider.models", request.clone(), move |app, result| {
        app.note = None;
        let listed = match result {
            Ok(reply) => words(&reply, "models"),
            Err(error) => {
                app.fail(&error);
                Vec::new()
            }
        };
        if listed.is_empty() {
            return app.type_in("Its model", "It did not list any", &chosen, false, false, move |app, typed| save_provider(app, request, typed.trim()));
        }
        let items = listed.iter().map(|m| Item::new(m, m).on(*m == chosen)).collect();
        app.pick("Its model", items, move |app, item| save_provider(app, request, &item.value));
        app.pick_free();
    });
}

/// `model` first, then any other that a seat is answered by: choosing one
/// here must not take one away from a seat that is using it.
fn save_provider(app: &mut App, mut request: Value, model: &str) {
    let id = s(&request, "id");
    let mut models = vec![model.to_string()];
    for seat in list(&app.config, "experts") {
        if !id.is_empty() && s(seat, "provider") == id && !models.contains(&s(seat, "model")) {
            models.push(s(seat, "model"));
        }
    }
    models.retain(|m| !m.is_empty());
    request["models"] = json!(models);
    send_provider(app, request);
}

fn send_provider(app: &mut App, request: Value) {
    app.call("provider.save", request, |app, result| {
        // What its models take may be different with another key or address.
        app.profiles.forget();
        app.reload_config();
        let reply = match result {
            Ok(reply) => reply,
            Err(error) => return app.fail(&error),
        };
        let warning = s(&reply, "warning");
        if warning.is_empty() { app.say("Saved") } else { app.fail(&warning) }
        show_new(app, "providers", format!("provider:{}", reply.get("provider").map(|x| s(x, "id")).unwrap_or_default()));
    });
}

fn edit_provider(app: &mut App, id: String) {
    let Some(pv) = known(app, "providers", "providers").iter().find(|x| s(x, "id") == id).cloned() else { return };
    let name = s(&pv, "name");
    let model = words(&pv, "models").first().cloned().unwrap_or_default();
    let key = pages::key_line(pv.get("key").unwrap_or(&Value::Null));
    let items = vec![
        Item::new("Model", "model").hint(&words(&pv, "models").join(", ")),
        Item::new("API key", "key").hint(&key),
        Item::new("Address", "address").hint(&s(&pv, "endpoint")),
        Item::new("Name", "name").hint(&name),
    ];
    app.pick(&format!("Edit {name}"), items, move |app, item| match item.value.as_str() {
        "model" => choose_provider_model(app, json!({"id": id}), model),
        "key" => app.type_in("Its API key", "A key, or env:NAME. Stored in config.json.", "", true, false, move |app, typed| {
            if typed.trim().is_empty() {
                return app.say("The key stays as it was");
            }
            send_provider(app, json!({"id": id, "api_key": typed.trim()}));
        }),
        "address" => app.type_in("Its address", "https://api.example.com/v1", &s(&pv, "endpoint"), false, false, move |app, typed| send_provider(app, json!({"id": id, "base_url": typed.trim()}))),
        _ => app.type_in("Its name", "", &name, false, false, move |app, typed| send_provider(app, json!({"id": id, "name": typed.trim()}))),
    });
}

// --- MCP servers --------------------------------------------------------------------

fn mcp_servers(app: &App) -> Vec<Value> {
    at(&app.config, "tools.mcp").and_then(Value::as_array).cloned().unwrap_or_default()
}

/// A server starts on a thread of its own after a change, and is asked about
/// once more when it has had time to.
fn set_mcp(app: &mut App, servers: Vec<Value>) {
    app.configure(json!({"tools": {"mcp": servers}}));
    app.fetch("mcp.status");
    if let Some(x) = me(app) {
        x.mcp_again = Some(Instant::now() + Duration::from_secs(4));
    }
}

/// A command line in words, quotes keeping their spaces.
fn split_command(line: &str) -> Vec<String> {
    let (mut out, mut word, mut quote, mut began) = (Vec::new(), String::new(), None, false);
    for c in line.trim().chars() {
        match quote {
            Some(q) if c == q => quote = None,
            Some(_) => word.push(c),
            None if c == '"' || c == '\'' => {
                quote = Some(c);
                began = true;
            }
            None if c.is_whitespace() => {
                if began || !word.is_empty() {
                    out.push(std::mem::take(&mut word));
                }
                began = false;
            }
            None => word.push(c),
        }
    }
    if began || !word.is_empty() {
        out.push(word);
    }
    out
}

fn new_mcp(app: &mut App) {
    app.type_in("MCP server", "Its name: github", "", false, false, |app, name| {
        let name = name.trim().to_string();
        if name.is_empty() {
            return;
        }
        app.type_in("Its command", "npx -y @modelcontextprotocol/server-github", "", false, false, move |app, command| {
            let line = split_command(&command);
            if line.is_empty() {
                return app.fail("An MCP server needs a command");
            }
            app.type_in("Its environment", "Optional: GITHUB_TOKEN=...", "", false, false, move |app, env| {
                let vars: Map<String, Value> = split_command(&env).iter().filter_map(|pair| pair.split_once('=')).filter(|(k, _)| !k.is_empty()).map(|(k, v)| (k.to_string(), json!(v))).collect();
                let mut servers = mcp_servers(app);
                servers.retain(|x| s(x, "name") != name);
                servers.push(json!({"name": name, "command": line[0], "args": line[1..], "env": vars, "enabled": true}));
                set_mcp(app, servers);
            });
            app.verb("add");
        });
        app.verb("next");
    });
    app.verb("next");
}

// --- what each row does -------------------------------------------------------------

fn random_key() -> String {
    let mut raw = [0u8; 24];
    let filled = cfg!(unix) && std::fs::File::open("/dev/urandom").and_then(|mut f| std::io::Read::read_exact(&mut f, &mut raw)).is_ok();
    if !filled {
        // Windows has no such file. The seed of a hash is what the standard
        // library takes from the system's own random numbers, one each.
        use std::hash::{BuildHasher, Hasher};
        for chunk in raw.chunks_mut(8) {
            let mut h = std::collections::hash_map::RandomState::new().build_hasher();
            h.write_u128(std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map_or(0, |d| d.as_nanos()));
            let made = h.finish().to_le_bytes();
            chunk.copy_from_slice(&made[..chunk.len()]);
        }
    }
    let hex: String = raw.iter().map(|b| format!("{b:02x}")).collect();
    format!("sk-crucible-{hex}")
}

fn new_key(app: &mut App) {
    fn make(app: &mut App) {
        app.configure(json!({"server": {"api_key": random_key()}}));
        app.say("New key");
    }
    if conf(app, "server.api_key").is_empty() {
        return make(app);
    }
    app.ask("Make a new key?", &["The old one stops working."], "New key", "Keep", |app, yes| {
        if yes {
            make(app);
        }
    });
}

fn copy(app: &mut App, said: &str) {
    crate::copy_to_clipboard(said);
    app.say("Copied");
}

fn move_card(app: &mut App, card: &str, by: isize) {
    let mut order = pages::gpu_order(app);
    let Some(from) = order.iter().position(|i| i.to_string() == card) else { return };
    let Some(to) = from.checked_add_signed(by).filter(|to| *to < order.len()) else { return };
    order.swap(from, to);
    app.configure(json!({"gpu": {"priority": order}}));
}

/// Run on another llama.cpp: chosen, and the engine started again on it,
/// which is all there is to restart here.
fn use_llama(app: &mut App, tag: String) {
    let title = format!("Restart on llama.cpp {tag}?");
    app.ask(&title, &["The models are unloaded. This chat stays."], "Restart", "Cancel", move |app, yes| {
        if !yes {
            return;
        }
        app.call("llama.use", json!({"tag": tag}), |app, result| match result {
            Ok(said) if b(&said, "next_start") || b(&said, "restarting") => app.restart_engine(),
            Ok(_) => app.fetch("llama.versions"),
            Err(error) => app.fail(&error),
        });
    });
}

fn llama(app: &mut App, tag: &str) {
    let Some(v) = known(app, "llama.versions", "versions").iter().find(|v| s(v, "tag") == tag) else { return };
    if b(v, "installed") {
        use_llama(app, tag.to_string());
    } else {
        doing_then_follow(app, "llama.install", json!({"tag": tag}), "llama.versions");
    }
}

/// Ask first, and then do it. What goes can be tens of thousands of files, so
/// that it is under way is said until it is over.
fn sure(app: &mut App, title: &str, body: &str, yes: &str, method: &'static str, params: Value, changed: &'static [&'static str]) {
    let going = match yes {
        "Eject" => "Ejecting",
        "Delete" => "Deleting",
        _ => "Removing",
    };
    app.ask(title, &[body], yes, "Keep", move |app, sure| {
        if sure {
            app.say_until_done(going);
            app.call(method, params, move |app, result| {
                app.unsay(going);
                done(app, result, changed);
            });
        }
    });
}

fn name_in(app: &App, name: &str, key: &str, id: &str) -> String {
    known(app, name, key).iter().find(|x| s(x, "id") == id).map(|x| s(x, "name")).unwrap_or_else(|| id.to_string())
}

/// What Enter or another key does to a row, by its name.
fn act(app: &mut App, id: &str) {
    let (head, arg) = id.split_once(':').unwrap_or((id, ""));
    let arg = arg.to_string();
    match head {
        "page" => {
            if let Some(x) = me(app) {
                x.page = PAGES.iter().position(|(id, _)| *id == arg).unwrap_or(0);
            }
        }
        "@new" => new_here(app),
        // General
        "@models-browse" => {
            let start = app.data.get("models").map(|m| s(m, "directory")).unwrap_or_default();
            app.browse("Models folder", &start, Look { folder: true, ..Default::default() }, |app, path| set_models_dir(app, &path));
        }
        "@rescan" => {
            app.fetch("models");
            app.say("Rescanned");
        }
        "@models-reset" => set_models_dir(app, ""),
        "@router" => {
            let chosen = conf(app, "router.model");
            let items = seat_items(app, &chosen, true);
            app.pick("Delegator", items, |app, item| app.configure(json!({"router": {"model": item.value}})));
        }
        "@delegator" => {
            let which = pages::delegator_fits(app);
            if let Some(name) = pages::delegator_here(app, which) {
                return app.configure(json!({"router": {"model": name}}));
            }
            let wanted = &DELEGATORS[which];
            app.fetching_delegator = Some(Wanted { which, over: conf(app, "router.model") });
            models::show(app, wanted.query, wanted.repo, wanted.file);
        }
        // Experts
        "expert" => choose_expert_model(app, arg),
        "expert-edit" => edit_expert(app, arg),
        "expert-runtime" => choose_expert_runtime(app, arg),
        "expert-remove" => {
            let title = format!("Eject {}?", app.state.expert_name(&arg));
            sure(app, &title, "The model file stays.", "Eject", "expert.remove", json!({"id": arg}), &["providers"]);
        }
        "@create" => screens::open(app, Page::create()),
        // Providers
        "provider" => edit_provider(app, arg),
        "provider-remove" => {
            let title = format!("Remove {}?", name_in(app, "providers", "providers", &arg));
            app.profiles.forget();
            sure(app, &title, "Its key is forgotten.", "Remove", "provider.remove", json!({"id": arg}), &["providers"]);
        }
        // Hardware
        "card-up" => move_card(app, &arg, -1),
        "card-down" => move_card(app, &arg, 1),
        // Runtimes
        "@runtimes-check" => check_runtimes(app),
        "llama" => llama(app, &arg),
        "llama-remove" => {
            let title = format!("Delete llama.cpp {arg}?");
            sure(app, &title, "Its files are deleted.", "Delete", "llama.remove", json!({"tag": arg}), &["llama.versions", "runtimes"]);
        }
        "runner" => install_runner(app, &arg),
        "runner-stop" => doing_then_follow(app, "runners.cancel", json!({"id": arg}), "runners.list"),
        "runner-remove" => {
            let title = format!("Delete {}?", pages::runner_name(app, &arg));
            sure(app, &title, "Its files are deleted. Your models stay.", "Delete", "runners.remove", json!({"id": arg}), &["runners.list", "models"]);
        }
        "@mlx-update" => doing_then_follow(app, "mlx.update", json!({}), "mlx.versions"),
        "runtime" => doing_then_follow(app, "runtime.build", json!({"backend": arg}), "runtime.progress"),
        "runtime-more" => {
            let open = app.data.get("runtime-open").and_then(Value::as_str) == Some(arg.as_str());
            app.data.insert("runtime-open".into(), if open { Value::Null } else { json!(arg) });
        }
        "runtime-remove" => {
            let title = format!("Remove {}?", name_in(app, "runtimes", "runtimes", &arg));
            sure(app, &title, "Its files are deleted.", "Remove", "runtime.remove", json!({"backend": arg}), &["runtimes", "devices"]);
        }
        "@runtime-cancel" => doing_then_follow(app, "runtime.cancel", json!({}), "runtime.progress"),
        "@runtime-dismiss" => doing_then_follow(app, "runtime.dismiss", json!({}), "runtime.progress"),
        // Training
        "trainer-install" => doing_then_follow(app, "trainer.install", json!({"flavor": arg}), "trainer.progress"),
        "@trainer-cancel" => doing_then_follow(app, "trainer.cancel", json!({}), "trainer.progress"),
        "@trainer-dismiss" => doing_then_follow(app, "trainer.dismiss", json!({}), "trainer.progress"),
        "@trainer-remove" => sure(app, "Remove the training environment?", "Downloaded base models go too. Your experts stay.", "Remove", "trainer.remove", json!({}), &["trainer"]),
        // Tools
        "process" => doing(app, "process.stop", json!({"name": arg}), &["processes"]),
        "@kit-fetch" => doing(app, "kit.fetch", json!({}), &["kit.status"]),
        "mcp-remove" => {
            let Some(name) = arg.parse::<usize>().ok().and_then(|i| mcp_servers(app).get(i).map(|x| s(x, "name"))) else { return };
            app.ask(&format!("Remove {name}?"), &["Its command and environment are forgotten."], "Remove", "Keep", move |app, yes| {
                if yes {
                    let mut servers = mcp_servers(app);
                    servers.retain(|x| s(x, "name") != name);
                    set_mcp(app, servers);
                }
            });
        }
        // Server
        "@server-model" => choose_server_model(app),
        "@server-embeddings" => {
            let chosen = conf(app, "server.embeddings");
            let mut items = vec![Item::new("The model served", "").on(chosen.is_empty())];
            items.extend(file_items(app, &chosen, true));
            app.pick("Embeddings", items, |app, item| app.configure(json!({"server": {"embeddings": item.value}})));
        }
        "@server-key" => new_key(app),
        "@server-key-copy" => {
            let key = conf(app, "server.api_key");
            copy(app, &key);
        }
        "@certificate" | "@certificate-key" => {
            let (title, path) = if head == "@certificate" { ("The certificate", "server.certificate") } else { ("Its key", "server.certificate_key") };
            let start = std::path::Path::new(&conf(app, path)).parent().map(|p| p.to_string_lossy().to_string()).unwrap_or_default();
            app.browse(title, &start, Look::default(), move |app, chosen| app.configure(patch_of(path, json!(chosen))));
        }
        "@server-certificate" => app.ask("Make a new certificate?", &["Clients given the old one stop trusting it."], "New certificate", "Keep", |app, yes| {
            if yes {
                app.act("server.certificate.new", json!({}));
            }
        }),
        "copy" => copy(app, &arg),
        // About
        "@update" => crate::commands::update(app),
        "@update-check" => check_updates(app),
        "@licenses" => crate::commands::licenses(app),
        "@self-open" => {
            let root = app.data.get("self.source").map(|x| s(x, "root")).unwrap_or_default();
            app.act("project.open", json!({"path": root}));
            app.back_to_chat();
        }
        "@self-rebuild" => doing_then_follow(app, "self.rebuild", json!({}), "self.source"),
        "@self-choose" => {
            let start = app.data.get("self.source").map(|x| s(x, "root")).unwrap_or_default();
            app.browse("Crucible's source folder", &start, Look { folder: true, ..Default::default() }, |app, path| {
                doing(app, "config.set", json!({"ui": {"source_dir": path}}), &["self.source"]);
            });
        }
        "@trust-clear" => {
            app.ask("Clear trusted folders?", &["Each is asked about again the next time it is opened."], "Clear", "Keep", |app, yes| {
                if yes {
                    doing(app, "trust.clear", json!({}), &["about"]);
                }
            });
        }
        _ => {}
    }
}

/// What "new" is on the page showing.
fn new_here(app: &mut App) {
    match me(app).map(|x| PAGES[x.page].0) {
        Some("experts") => new_expert(app),
        Some("providers") => new_provider(app),
        Some("tools") => new_mcp(app),
        _ => {}
    }
}

/// Enter on a row: turned over, typed into, chosen from, or done.
fn activate(app: &mut App, row: &Row) {
    let id = row.id.clone();
    match &row.kind {
        Kind::Toggle(on) => change(app, &id, json!(!on)),
        Kind::Num { value, step, .. } => {
            let whole = step.fract() == 0.0;
            let shown = if whole { format!("{value:.0}") } else { value.to_string() };
            let row = row.clone();
            app.type_in(&row.label.clone(), &row.hint.clone(), &shown, false, false, move |app, typed| match form::typed(&row, &typed) {
                Some(v) if whole => change(app, &id, json!(v as i64)),
                Some(v) => change(app, &id, json!(v)),
                None => app.fail("That is not a number"),
            });
        }
        Kind::Text { value, .. } if ["models_dir", "server.certificate", "server.certificate_key"].contains(&id.as_str()) => {
            app.type_path(&row.label, value, move |app, typed| change(app, &id, json!(typed.trim())));
        }
        Kind::Text { value, secret, multi, .. } => app.type_in(&row.label, &row.hint, value, *secret, *multi, move |app, typed| change(app, &id, json!(typed))),
        Kind::Choice { value, options } if !options.is_empty() => {
            let items = options.iter().map(|(v, l)| Item::new(l, v).on(v == value)).collect();
            app.pick(&row.label, items, move |app, item| change(app, &id, json!(item.value)));
        }
        _ => act(app, &id),
    }
}

fn did(app: &mut App, did: Did, shown: &[Row]) {
    let Some(x) = me(app) else { return };
    let Some(row) = shown.get(x.forms[x.page].at).cloned() else { return };
    match did {
        Did::Act => activate(app, &row),
        Did::Also(id) => act(app, &id),
        Did::Step(by) => {
            let Some(value) = stepped(&row, by) else { return };
            if matches!(row.kind, Kind::Num { .. }) { slide(app, &row.id, value) } else { change(app, &row.id, value) }
        }
        _ => {}
    }
}

fn shown(app: &App) -> Vec<Row> {
    match &app.screen {
        Screen::Settings(x) => pages::rows(app, x.page),
        _ => Vec::new(),
    }
}

pub fn key(app: &mut App, key: KeyEvent) {
    let ctrl = key.modifiers.contains(KeyModifiers::CONTROL);
    let rows = shown(app);
    let Some(x) = me(app) else { return };
    match key.code {
        KeyCode::Char('c') if ctrl => return app.back_to_chat(),
        KeyCode::Tab | KeyCode::Char(']') => return x.turn(1),
        KeyCode::BackTab | KeyCode::Char('[') => return x.turn(-1),
        _ => {}
    }
    let page = x.page;
    match x.forms[page].key(&rows, key) {
        Did::Nothing => match key.code {
            _ if ctrl => {}
            KeyCode::Esc | KeyCode::Char('q') => app.back(),
            KeyCode::Char('n') => new_here(app),
            _ => {}
        },
        what => did(app, what, &rows),
    }
}

pub fn wheel(x: &mut Settings, by: isize) {
    x.forms[x.page].wheel(by);
}

pub fn click(app: &mut App, column: u16, row: u16) {
    let rows = shown(app);
    let Some(x) = me(app) else { return };
    if x.nav.contains((column, row).into()) {
        x.page = (row - x.nav.y) as usize;
        return;
    }
    let what = x.forms[x.page].click(&rows, column, row);
    did(app, what, &rows);
}

/// How wide the names of the pages are, down the left side.
const NAV: u16 = 15;

pub fn draw(frame: &mut Frame, app: &mut App, area: Rect) {
    let rows = shown(app);
    let App { screen: Screen::Settings(x), note, .. } = app else { return };
    let page = x.page;
    let form = &mut x.forms[page];
    let next = PAGES[(page + 1) % PAGES.len()].1;
    let mut after = Vec::new();
    if ["experts", "providers", "tools"].contains(&PAGES[page].0) {
        after.push(("n", if PAGES[page].0 == "experts" { "new expert" } else if page == 2 { "add one" } else { "add a server" }));
    }
    after.extend([("tab", next), ("esc", "back")]);
    let mut keys = form.keys(&rows, &after);
    let wide = area.width >= 72;
    // With no list of the pages beside it this is how they are found, so it
    // is not the one that makes room.
    if let Some(tab) = keys.iter().position(|k| k.0 == "tab").filter(|_| !wide) {
        let tab = keys.remove(tab);
        keys.insert(keys.len().min(2) - 1, tab);
    }
    let right = if wide { Vec::new() } else { vec![Span::styled(format!("{} of {}", page + 1, PAGES.len()), theme::dim())] };
    let body = chrome::page(frame, area, chrome::Page { title: "Settings", sub: PAGES[page].1, right, keys: &keys, note });
    chrome::hint(frame, area, form.hint(&rows), note);

    let nav = if wide { NAV } else { 0 };
    x.nav = Rect { width: nav, height: body.height.min(PAGES.len() as u16), ..body };
    for (i, (_, label)) in PAGES.iter().enumerate().take(x.nav.height as usize) {
        let here = i == page;
        let line = Line::from(vec![Span::styled(if here { " ▎" } else { "  " }, theme::flame()), Span::styled(*label, if here { theme::bold(theme::text()) } else { theme::dim() })]);
        frame.buffer_mut().set_line(body.x, body.y + i as u16, &line, nav);
    }
    form.draw(frame.buffer_mut(), Rect { x: body.x + nav, width: body.width - nav, ..body }, &rows);
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::engine::Engine;

    fn app(page: &str) -> App {
        let mut app = App::new(Engine::none(), "/".into(), false);
        app.config = json!({"defaults": {"temperature": 0.7}, "router": {"model": ""}, "server": {"api_key": "k"}});
        app.screen = Screen::Settings(Box::new(Settings::open(page)));
        app
    }

    fn press(app: &mut App, code: KeyCode) {
        key(app, KeyEvent::new(code, KeyModifiers::NONE));
    }

    fn asked(app: &App) -> Vec<String> {
        app.engine.asked.iter().map(|(_, method, _)| method.clone()).collect()
    }

    #[test]
    fn a_removal_is_said_until_it_is_over() {
        use crate::engine::Msg;
        let mut app = app("training");
        let said = |app: &App| app.note.as_ref().map(|(said, _, _)| said.clone()).unwrap_or_default();
        for (reply, after) in [(Ok(json!({})), ""), (Err("it is in use".to_string()), "It is in use")] {
            act(&mut app, "@trainer-remove");
            crate::overlay::key(&mut app, KeyEvent::new(KeyCode::Enter, KeyModifiers::NONE));
            assert_eq!(app.engine.asked.last().unwrap().1, "trainer.remove");
            // Past the few seconds that anything else said stays for.
            let at = app.note.as_mut().map(|(_, _, at)| at).unwrap();
            *at -= Duration::from_secs(60);
            app.handle(Msg::Tick);
            assert_eq!(said(&app), "Removing");
            let id = app.engine.asked.iter().rfind(|(_, method, _)| method == "trainer.remove").unwrap().0;
            app.handle(Msg::Reply(app.engine.run, id, reply));
            assert_eq!(said(&app), after);
        }
    }

    #[test]
    fn a_model_nothing_here_runs_is_listed_and_cannot_be_chosen() {
        let mut app = app("experts");
        let model = |name: &str, format: &str| json!({"name": name, "format": format, "bytes": 5});
        app.data.insert("models".into(), json!({
            "models": [model("a.gguf", "gguf"), model("b", "safetensors"), model("c", "exl3"), model("d", "mlx")],
            "runtimes": [{"id": "vllm", "name": "vLLM", "formats": ["safetensors"]}],
            "cannot": {"exl3": "Needs a runtime for EXL3", "mlx": "Apple silicon only"}}));
        let items: Vec<(String, String, bool)> = file_items(&app, "", false).into_iter().map(|x| (x.label, x.hint, x.off)).collect();
        let row = |name: &str, hint: &str, off: bool| (name.to_string(), hint.to_string(), off);
        assert_eq!(items, vec![row("a.gguf", "5 B", false), row("b", "Safetensors, 5 B", false), row("c", "EXL3, needs a runtime", true), row("d", "MLX, cannot run here", true)]);
        // Embeddings are llama.cpp's alone.
        assert_eq!(file_items(&app, "", true).len(), 1);
    }

    #[test]
    fn a_slider_moves_at_once_and_is_saved_once() {
        let mut app = app("generation");
        for _ in 0..3 {
            press(&mut app, KeyCode::Right);
        }
        assert_eq!(at(&app.config, "defaults.temperature"), Some(&json!(0.73)));
        assert!(asked(&app).is_empty());
        tick(&mut app);
        assert!(asked(&app).is_empty(), "too soon");
        flush(&mut app);
        assert_eq!(asked(&app), vec!["config.set"]);
        assert_eq!(app.engine.asked[0].2, json!({"defaults": {"temperature": 0.73}}));
        assert!(app.unsaved.is_none());
    }

    #[test]
    fn a_page_is_come_back_to_as_it_was_left() {
        let mut app = app("generation");
        press(&mut app, KeyCode::Down);
        let at = |app: &App| match &app.screen { Screen::Settings(x) => (x.page, x.forms[x.page].at), _ => panic!() };
        let was = at(&app);
        press(&mut app, KeyCode::Tab);
        assert_eq!(at(&app).0, was.0 + 1);
        press(&mut app, KeyCode::BackTab);
        assert_eq!(at(&app), was);
        press(&mut app, KeyCode::Esc);
        assert!(matches!(app.screen, Screen::Chat));
    }

    #[test]
    fn a_delegator_that_was_fetched_is_seated_unless_another_was_chosen() {
        let mut app = app("general");
        let here = json!({"models": [{"name": "x/LFM2.5-1.2B-Instruct-Q8_0.gguf", "format": "gguf"}]});
        app.fetching_delegator = Some(Wanted { which: 1, over: String::new() });
        fetched(&mut app, "models");
        assert!(app.fetching_delegator.is_some(), "it is not in yet");
        app.data.insert("models".into(), here);
        fetched(&mut app, "models");
        assert_eq!(conf(&app, "router.model"), "x/LFM2.5-1.2B-Instruct-Q8_0.gguf");
        app.fetching_delegator = Some(Wanted { which: 1, over: "something else".into() });
        fetched(&mut app, "models");
        assert!(app.fetching_delegator.is_none());
        assert_eq!(asked(&app).iter().filter(|m| *m == "config.set").count(), 1);
    }

    #[test]
    fn a_command_line_comes_apart_at_its_spaces_and_not_in_its_quotes() {
        assert_eq!(split_command("npx -y 'a b' \"c d\"e"), vec!["npx", "-y", "a b", "c de"]);
        assert_eq!(split_command("run '' x"), vec!["run", "", "x"]);
        assert!(split_command("   ").is_empty());
        assert_eq!(split_command("'left open"), vec!["left open"]);
    }

    #[test]
    fn a_path_is_the_patch_that_sets_it() {
        assert_eq!(patch_of("a.b.c", json!(1)), json!({"a": {"b": {"c": 1}}}));
        assert_eq!(patch_of("a", json!(1)), json!({"a": 1}));
        assert_eq!(host_of("https://api.example.com:8080/v1"), "api.example.com");
        assert_eq!(host_of("10.0.0.2"), "10.0.0.2");
    }

    #[test]
    fn a_key_is_long_and_never_the_same() {
        let (one, two) = (random_key(), random_key());
        assert_eq!(one.len(), "sk-crucible-".len() + 48);
        assert_ne!(one, two);
    }
}
