// SPDX-License-Identifier: MIT
//! The slash commands, and the menu that opens when one is being typed.

use crate::app::{App, External, Screen};
use crate::attach;
use crate::chrome;
use crate::models;
use crate::overlay::{self, Item, Wanted};
use crate::reasoning;
use crate::screens::{self, Page};
use crate::settings::{self, Settings};
use crate::state::{b, list, n, s, slug};
use crate::text::{self, bytes, compact, count};
use crate::theme;
use crate::view;
use pulldown_cmark::{CodeBlockKind, Event, Parser, Tag, TagEnd};
use ratatui::text::{Line, Span};
use serde_json::{json, Value};
use std::io::{Read, Seek, SeekFrom};
use std::path::{Path, PathBuf};

pub struct Command {
    pub name: &'static str,
    pub also: &'static str,
    pub what: &'static str,
    run: fn(&mut App, &str),
}

fn settings_page(app: &mut App, page: &str) {
    app.go(Screen::Settings(Box::new(Settings::open(page))));
    settings::entering(app);
}

pub const COMMANDS: &[Command] = &[
    Command { name: "help", also: "?", what: "Everything you can do", run: |a, _| help(a) },
    Command { name: "settings", also: "config", what: "All settings", run: |a, x| settings_page(a, x.trim()) },
    Command { name: "models", also: "model", what: "Search Hugging Face and download", run: |a, x| models_open(a, x) },
    Command { name: "expert", also: "route", what: "Who answers", run: expert },
    Command { name: "effort", also: "", what: "How hard it thinks", run: effort },
    Command { name: "thinking", also: "think", what: "Think first, or not", run: thinking },
    Command { name: "shelf", also: "", what: "What was made in this chat", run: |a, _| screens::open(a, Page::shelf()) },
    Command { name: "new", also: "clear", what: "New chat", run: |a, _| a.new_chat() },
    Command { name: "resume", also: "chats", what: "Open an earlier chat", run: |a, _| resume(a) },
    Command { name: "history", also: "", what: "Earlier chats in this folder", run: |a, _| history(a) },
    Command { name: "projects", also: "", what: "Folders worked in lately", run: |a, _| projects(a) },
    Command { name: "open", also: "cd", what: "Work in another folder", run: open_folder },
    Command { name: "retry", also: "", what: "Ask the last prompt again", run: retry },
    Command { name: "undo", also: "", what: "Delete the last exchange", run: undo },
    Command { name: "turns", also: "", what: "Ask again, copy or delete any prompt", run: |a, _| turns(a) },
    Command { name: "copy", also: "", what: "Copy the answer, or its code", run: copy },
    Command { name: "showthinking", also: "", what: "Show or hide the thinking", run: show_thinking },
    Command { name: "stop", also: "", what: "Stop what is running", run: |a, _| a.stop() },
    Command { name: "auto", also: "", what: "Allow edits without asking", run: |a, _| toggle_auto(a) },
    Command { name: "attach", also: "", what: "Attach a file or a folder", run: attach_file },
    Command { name: "files", also: "code", what: "Browse and edit the project", run: |a, _| screens::open(a, Page::files()) },
    Command { name: "git", also: "source", what: "Status, diff, commit, push", run: |a, _| screens::open(a, Page::git()) },
    Command { name: "preview", also: "", what: "Open a page it made", run: |a, _| screens::open(a, Page::preview()) },
    Command { name: "shell", also: "terminal", what: "Your shell, in the project", run: |a, _| a.external = Some(External::Shell) },
    Command { name: "create", also: "train", what: "Fine-tune and condense models", run: |a, _| screens::open(a, Page::create()) },
    Command { name: "bench", also: "", what: "Benchmark your models", run: |a, _| screens::open_bench(a) },
    Command { name: "keep", also: "", what: "Keep the model being tested", run: keep_test },
    Command { name: "endtest", also: "", what: "Stop testing it", run: end_test },
    Command { name: "eject", also: "unload", what: "Free every model from memory", run: |a, _| eject(a) },
    Command { name: "experts", also: "", what: "Models for each expert", run: |a, _| settings_page(a, "experts") },
    Command { name: "providers", also: "", what: "Frontier models and keys", run: |a, _| settings_page(a, "providers") },
    Command { name: "generation", also: "", what: "Sampling and loading", run: |a, _| settings_page(a, "generation") },
    Command { name: "hardware", also: "gpu", what: "Graphics cards", run: |a, _| settings_page(a, "hardware") },
    Command { name: "runtimes", also: "llama", what: "llama.cpp, CUDA, Vulkan, Metal, MLX", run: |a, _| settings_page(a, "runtimes") },
    Command { name: "training", also: "", what: "The training environment", run: |a, _| settings_page(a, "training") },
    Command { name: "tools", also: "mcp", what: "Commands, web, MCP", run: |a, _| settings_page(a, "tools") },
    Command { name: "server", also: "", what: "Serve a model to other programs", run: |a, _| settings_page(a, "server") },
    Command { name: "setup", also: "", what: "Stop or resume the first downloads", run: |a, _| setup(a) },
    Command { name: "usage", also: "cost", what: "Tokens, memory and spending", run: |a, _| usage(a) },
    Command { name: "log", also: "", what: "The engine's log", run: |a, _| log(a) },
    Command { name: "about", also: "version", what: "Version and files", run: |a, _| settings_page(a, "about") },
    Command { name: "licenses", also: "", what: "What it is built with", run: |a, _| licenses(a) },
    Command { name: "update", also: "", what: "Update Crucible CLI", run: |a, _| update(a) },
    Command { name: "quit", also: "exit", what: "Leave", run: |a, _| a.quitting = true },
];

fn find(name: &str) -> Option<&'static Command> {
    let name = name.to_lowercase();
    COMMANDS.iter().find(|c| c.name == name || (!c.also.is_empty() && c.also == name))
}

/// `rest` is what followed the slash. False if it is not a command after all
/// and should be sent as a prompt.
pub fn run(app: &mut App, rest: &str) -> bool {
    let (name, args) = rest.split_once(char::is_whitespace).unwrap_or((rest, ""));
    if let Some(command) = find(name) {
        (command.run)(app, args.trim());
        return true;
    }
    if let Some(id) = app.state.expert_named(name) {
        if args.trim().is_empty() {
            app.choose_expert(&id);
            return true;
        }
        return false;
    }
    // A question can begin with a path, and is still a question.
    if name.contains('/') || name.contains('.') {
        return false;
    }
    app.fail(&format!("No command /{name}"));
    true
}

// --- the menu -------------------------------------------------------------------

/// One line of the menu: what it puts in the box, and what that is.
#[derive(Clone, Debug, PartialEq)]
pub struct Choice {
    pub name: String,
    pub what: String,
}

/// The menu that goes with what is in the box, made when that changes.
#[derive(Default)]
pub struct Menu {
    of: (String, usize, usize, usize),
    choices: Vec<Choice>,
    /// Where each was drawn, for a click.
    pub placed: Vec<(u16, usize)>,
}

/// The word being typed that a menu goes with: where it starts, and the word.
/// A command is the first in the box, a file begins with @ anywhere, and the
/// commands that take a path are offered the folders and files as it is typed.
fn token(app: &App) -> Option<(usize, &str)> {
    let head = &app.input.text[..app.input.at];
    for command in ["/open ", "/cd ", "/attach "] {
        if head.starts_with(command) && !head.contains('\n') {
            return Some((command.len(), &head[command.len()..]));
        }
    }
    let start = head.rfind(char::is_whitespace).map_or(0, |i| i + head[i..].chars().next().map_or(1, char::len_utf8));
    let word = &head[start..];
    (word.starts_with('@') || (word.starts_with('/') && start == 0)).then_some((start, word))
}

/// Whether every letter of `query` is in `path`, in order, which is how
/// "bsjs" finds "build.js", and how far apart they are: less is better, and a
/// match in the file's own name is better than one spread over its folders.
pub fn fuzzy(path: &str, query: &str) -> Option<i64> {
    let path = path.to_lowercase();
    let query: String = query.to_lowercase().split_whitespace().collect();
    let name = path.rsplit('/').next().unwrap_or(&path);
    if let Some(i) = name.find(&query) {
        return Some(if i == 0 { -2000 } else { i as i64 - 1000 });
    }
    let mut at = 0;
    let mut score = 0;
    for c in query.chars() {
        let next = path[at..].find(c)?;
        score += next as i64;
        at += next + c.len_utf8();
    }
    Some(score)
}

/// The files `query` finds, best first.
pub fn files_like<'a>(files: impl Iterator<Item = &'a String>, query: &str, most: usize) -> Vec<&'a String> {
    let mut hits: Vec<(i64, usize, &String)> = files.filter_map(|f| fuzzy(f, query).map(|score| (score, f.len(), f))).collect();
    hits.sort();
    hits.into_iter().take(most).map(|(_, _, f)| f).collect()
}

fn paths_like(app: &App, typed: &str) -> Vec<Choice> {
    let folders_only = !app.input.text.starts_with("/attach");
    let (folder, start, lead) = begun(typed, &app.folder);
    if names_a_folder(start, lead) {
        return vec![Choice { name: format!("{typed}/"), what: String::new() }];
    }
    let start = start.to_lowercase();
    let mut out: Vec<Choice> = std::fs::read_dir(folder)
        .into_iter()
        .flatten()
        .flatten()
        .filter_map(|e| {
            let name = e.file_name().to_string_lossy().to_string();
            let dir = e.path().is_dir();
            let hidden = name.starts_with('.') && !start.starts_with('.');
            (!hidden && (dir || !folders_only) && name.to_lowercase().starts_with(&start)).then(|| Choice { name: format!("{lead}{name}{}", if dir { "/" } else { "" }), what: String::new() })
        })
        .collect();
    out.sort_by_key(|c| (!c.name.ends_with('/'), c.name.to_lowercase()));
    out.truncate(200);
    // Only itself: it is written out already.
    if out.len() == 1 && out[0].name == typed.trim_end() {
        out.clear();
    }
    out
}

fn choices(app: &App) -> Vec<Choice> {
    let Some((start, word)) = token(app) else { return Vec::new() };
    if start > 0 && !word.starts_with('@') {
        return paths_like(app, word);
    }
    if let Some(wanted) = word.strip_prefix('@') {
        let hits = files_like(app.files.iter(), wanted, 50);
        // Only itself: it is written out already.
        if hits.len() == 1 && hits[0] == wanted {
            return Vec::new();
        }
        return hits.into_iter().map(|f| Choice { name: format!("@{f}"), what: String::new() }).collect();
    }
    let wanted = word.trim_start_matches('/').to_lowercase();
    let mut out: Vec<Choice> = Vec::new();
    let of = |c: &Command| Choice { name: format!("/{}", c.name), what: c.what.to_string() };
    for c in COMMANDS {
        if c.name.starts_with(&wanted) || (!c.also.is_empty() && c.also.starts_with(&wanted)) {
            out.push(of(c));
        }
    }
    for e in app.state.seated() {
        let name = format!("/{}", slug(&e.name));
        if name[1..].starts_with(&wanted) && !out.iter().any(|c| c.name == name) {
            out.push(Choice { name, what: format!("Send to {}", e.name) });
        }
    }
    if !wanted.is_empty() {
        out.extend(COMMANDS.iter().filter(|c| !c.name.starts_with(&wanted) && (c.also.is_empty() || !c.also.starts_with(&wanted)) && c.name.contains(&wanted)).map(of));
    }
    out
}

/// The menu for what is in the box now. Made once for each change of it: the
/// screen asks for it several times a draw, and looking through four
/// thousand files each time is what would make typing lag.
pub fn refresh_menu(app: &mut App) {
    let of = (app.input.text.clone(), app.input.at, app.files.len(), app.state.experts.len());
    if app.menu.of == of {
        return;
    }
    app.menu.choices = choices(app);
    app.menu.of = of;
    app.menu_at = app.menu_at.min(app.menu.choices.len().saturating_sub(1));
}

pub fn menu(app: &App) -> &[Choice] {
    &app.menu.choices
}

pub fn menu_open(app: &App) -> bool {
    !app.menu.choices.is_empty() && token(app).is_some_and(|(_, word)| app.menu_shut.as_deref() != Some(word))
}

/// Put the menu away and leave what was typed. It comes back with the next
/// letter of it.
pub fn shut_menu(app: &mut App) {
    app.menu_shut = token(app).map(|(_, word)| word.to_string());
}

/// Put the highlighted entry in the box.
pub fn complete(app: &mut App) {
    refresh_menu(app);
    let Some(choice) = app.menu.choices.get(app.menu_at).cloned() else { return };
    let Some((start, _)) = token(app) else { return };
    let end = app.input.at;
    // A folder is gone on into, and anything else is done with.
    let piece = if choice.name.ends_with('/') { choice.name } else { format!("{} ", choice.name) };
    app.input.text.replace_range(start..end, &piece);
    app.input.at = start + piece.len();
    app.menu_at = 0;
    app.menu_shut = None;
    refresh_menu(app);
}

/// Enter on the menu: a command runs, and a file is put in the box.
pub fn run_chosen(app: &mut App) {
    let Some(choice) = app.menu.choices.get(app.menu_at).cloned() else { return };
    if !choice.name.starts_with('/') || token(app).is_some_and(|(start, _)| start > 0) {
        // A path that is written out already is the answer, and is sent.
        let typed = token(app).map(|(_, word)| word.to_string()).unwrap_or_default();
        if !typed.is_empty() && !choice.name.starts_with('@') && (typed == choice.name.trim_end_matches('/') || typed.ends_with('/')) {
            return app.send();
        }
        return complete(app);
    }
    app.input.set(&choice.name);
    app.send();
}

/// A click in the menu chooses what it is on.
pub fn click(app: &mut App, y: u16) -> bool {
    if !menu_open(app) {
        return false;
    }
    let Some((_, at)) = app.menu.placed.iter().find(|(at, _)| *at == y).copied() else { return false };
    app.menu_at = at;
    run_chosen(app);
    true
}

pub fn after_typing(app: &mut App) {
    app.menu_shut = None;
    let wants_files = token(app).is_some_and(|(_, w)| w.starts_with('@'));
    let stale = app.tree_asked.is_none_or(|t| t.elapsed().as_secs() > 20);
    if wants_files && stale {
        app.refresh_files();
    }
    app.load_for_typing();
}

// --- each command ---------------------------------------------------------------

fn pair(left: &str, right: &str, tail: &str) -> Line<'static> {
    Line::from(vec![
        Span::raw("   "),
        Span::styled(text::pad(left, 16), theme::lit()),
        Span::styled(right.to_string(), theme::text()),
        Span::styled(if tail.is_empty() { String::new() } else { format!("  {tail}") }, theme::faint()),
    ])
}

fn help(app: &mut App) {
    app.read("Help", |cols| help_rows().into_iter().map(|row| Line::from(text::fit_spans(row.spans, cols - 1))).collect());
}

fn help_rows() -> Vec<Line<'static>> {
    let mut rows: Vec<Line<'static>> = vec![chrome::heading("COMMANDS")];
    for c in COMMANDS {
        rows.push(pair(&format!("/{}", c.name), c.what, &if c.also.is_empty() { String::new() } else { format!("/{}", c.also) }));
    }
    for (head, keys) in [
        (
            "IN THE BOX",
            vec![
                ("enter", "Send"),
                ("shift+enter", "New line (also alt+enter, ctrl+j, or \\ then enter)"),
                ("/name prompt", "Send to one expert"),
                ("!command", "Run a command here"),
                ("@file", "Attach a file"),
                ("ctrl+v", "Attach the picture on the clipboard"),
                ("backspace", "At the start, take off what is attached"),
                ("ctrl+g", "Write it in your editor"),
                ("up, down", "Earlier prompts"),
            ],
        ),
        (
            "KEYS",
            vec![
                ("esc", "Back, or stop"),
                ("ctrl+o", "Long output in full"),
                ("shift+tab", "Allow edits without asking"),
                ("page up, down", "Scroll (or the mouse wheel)"),
                ("click", "Open a thought or folded output"),
                ("drag", "Select and copy"),
                ("ctrl+z", "Suspend"),
                ("ctrl+c twice", "Quit"),
            ],
        ),
    ] {
        rows.push(Line::default());
        rows.push(chrome::heading(head));
        rows.extend(keys.into_iter().map(|(k, what)| pair(k, what, "")));
    }
    rows
}

fn models_open(app: &mut App, args: &str) {
    models::show(app, args, "", "");
}

/// Who /effort and /thinking are about, for the title of what they open.
fn who(app: &App) -> String {
    app.route_target().map_or("every expert".to_string(), |id| app.state.expert_name(&id))
}

/// The levels the model prompts go to takes, and whether it thinks: what the
/// two menus beside the app's box say, in one.
fn effort(app: &mut App, args: &str) {
    let Some(_) = reasoning::profile(app) else { return app.say("Asking what it takes. Try again in a moment") };
    let levels = reasoning::effort(app);
    if !args.is_empty() {
        let wanted = args.to_lowercase();
        let Some(levels) = levels else { return app.fail(&format!("{} takes no effort", who(app))) };
        let named = levels.levels.iter().find(|l| **l == wanted || reasoning::effort_name(l).to_lowercase() == wanted);
        match named {
            Some(level) => {
                let level = level.clone();
                reasoning::set_effort(app, &level);
                app.say(&format!("{} effort", reasoning::effort_name(&level)));
            }
            None if wanted == "default" => {
                reasoning::set_effort(app, "");
                app.say("Default effort");
            }
            None => {
                let all: Vec<&str> = levels.levels.iter().map(|l| reasoning::effort_name(l)).collect();
                app.fail(&format!("It takes Default, {}", all.join(", ")));
            }
        }
        return;
    }
    let mut items = Vec::new();
    if let Some(levels) = &levels {
        let comes_to = if levels.fallback.is_empty() { String::new() } else { reasoning::effort_name(&levels.fallback).to_string() };
        items.push(Item::new("Default", "").hint(&comes_to).on(levels.own.is_empty()));
        items.extend(levels.levels.iter().map(|l| Item::new(reasoning::effort_name(l), l).on(*l == levels.own)));
    }
    if let Some((on, can_change)) = reasoning::thinking(app) {
        items.push(Item::head(""));
        items.push(Item::new("Thinking", "@thinking").hint(if !can_change { "Always" } else if on { "On" } else { "Off" }).off(!can_change));
    }
    if items.is_empty() {
        return app.say(&format!("{} has no effort or thinking to set", who(app)));
    }
    let title = format!("Effort, {}", who(app));
    app.pick(&title, items, |app, item| {
        if item.value == "@thinking" {
            let on = reasoning::thinking(app).is_some_and(|(on, _)| on);
            reasoning::set_thinking(app, !on);
            // Open still, with the switch as it is now.
            effort(app, "");
            return app.pick_at("@thinking");
        }
        reasoning::set_effort(app, &item.value);
    });
}

fn thinking(app: &mut App, args: &str) {
    let Some(_) = reasoning::profile(app) else { return app.say("Asking what it takes. Try again in a moment") };
    let Some((on, can_change)) = reasoning::thinking(app) else { return app.fail(&format!("{} has no thinking to switch", who(app))) };
    if !can_change {
        return app.fail(&format!("{} always thinks", who(app)));
    }
    let on = match args.to_lowercase().as_str() {
        "on" => true,
        "off" => false,
        _ => !on,
    };
    reasoning::set_thinking(app, on);
    app.say(if on { "Thinking on" } else { "Thinking off" });
}

fn expert(app: &mut App, args: &str) {
    if !args.is_empty() {
        if ["delegator", "auto"].contains(&args.to_lowercase().as_str()) {
            app.choose_expert("");
        } else if let Some(id) = app.state.expert_named(&slug(args)) {
            app.choose_expert(&id);
        } else {
            app.fail(&format!("No expert {args}"));
        }
        return;
    }
    let now = app.route_target().unwrap_or_default();
    // A delegator that would not load is said here, on the one thing that
    // names it: prompts go out on keywords until it does.
    let problem = s(&app.state.raw, "delegator_problem");
    let hint = if problem.is_empty() { "Picks the expert".to_string() } else { format!("{problem}. Routing on keywords") };
    let mut items = vec![Item::new("Delegator", "").hint(&hint).on(now.is_empty()), Item::head("EXPERTS")];
    for e in app.state.seated() {
        let hint = if e.provider.is_empty() { e.model_name().to_string() } else { format!("{}, {}", e.model, e.provider) };
        items.push(Item::new(&e.name, &e.id).hint(&hint).on(e.id == now));
    }
    if items.len() == 2 {
        items.push(Item::new("None with a model", "@experts").hint("/experts"));
    }
    app.pick("Who answers", items, move |app, item| {
        if item.value == "@experts" {
            return settings_page(app, "experts");
        }
        app.choose_expert(&item.value);
    });
}

fn chat_items(chats: &[Value], with_project: bool) -> Vec<Item> {
    chats
        .iter()
        .map(|c| {
            let title = text::one_line(&s(c, "title"));
            let title = if title.is_empty() { "(untitled)".to_string() } else { text::fit(&title, 64) };
            let hint = if !with_project {
                format!("{}, {}", s(c, "when"), count(n(c, "turns") as usize, "turn"))
            } else if b(c, "scratch") {
                s(c, "when")
            } else {
                format!("{}, {}", s(c, "project_name"), s(c, "when"))
            };
            // What is kept of one is enough to open it and to delete it.
            Item::new(&title, &format!("{}\n{}\n{}", s(c, "id"), s(c, "project"), if b(c, "scratch") { "scratch" } else { "" })).hint(&hint)
        })
        .collect()
}

/// The id, the project and whether it is in none, from what a list keeps.
fn chat_of(value: &str) -> [&str; 3] {
    let mut parts = value.splitn(3, '\n');
    [(); 3].map(|()| parts.next().unwrap_or(""))
}

/// A list of chats: Enter opens one, and ctrl+x deletes it.
fn pick_chats(app: &mut App, title: &str, items: Vec<Item>, again: fn(&mut App)) {
    let here = app.session.clone();
    let items = items.into_iter().map(|i| { let on = !here.is_empty() && i.value.starts_with(&format!("{here}\n")); i.on(on) }).collect();
    app.pick(title, items, |app, item| {
        let [id, project, _] = chat_of(&item.value);
        app.act("history.open", json!({"id": id, "project": project}));
    });
    app.pick_other("delete", move |app, item| {
        if app.state.busy {
            // The one being deleted could be the one being written to.
            return app.fail("Not while something is running");
        }
        let [id, project, scratch] = chat_of(&item.value).map(str::to_string);
        // One in no project has a folder of its own, which goes with it.
        let goes = if scratch.is_empty() { "No undo." } else { "The chat and its files. No undo." };
        app.ask(&format!("Delete \"{}\"?", text::fit(&item.label, 40)), &[goes], "Delete", "Keep", move |app, yes| {
            if !yes {
                return again(app);
            }
            app.call("session.delete", json!({"id": id, "project": project}), move |app, result| {
                if let Err(error) = result {
                    app.fail(&error);
                }
                again(app);
            });
        });
    });
}

fn resume(app: &mut App) {
    // As many as the engine gives. What is older is in its project's history.
    app.call("recents", json!({"chats": 100}), |app, result| {
        let reply = match result {
            Ok(reply) => reply,
            Err(error) => return app.fail(&error),
        };
        let items = chat_items(list(&reply, "chats"), true);
        if items.is_empty() {
            return app.say("No earlier chats");
        }
        pick_chats(app, "Chats", items, resume);
        app.pick_none("Not lately, try /history");
    });
}

fn history(app: &mut App) {
    let root = app.state.root();
    app.call("history", json!({}), move |app, result| {
        let reply = match result {
            Ok(reply) => reply,
            Err(error) => return app.fail(&error),
        };
        let mut chats = list(&reply, "sessions").to_vec();
        for chat in &mut chats {
            chat["project"] = json!(root);
        }
        if chats.is_empty() {
            return app.say("No earlier chats here");
        }
        pick_chats(app, "Chats here", chat_items(&chats, false), history);
    });
}

fn projects(app: &mut App) {
    app.call("recents", json!({"chats": 1}), |app, result| {
        let reply = match result {
            Ok(reply) => reply,
            Err(error) => return app.fail(&error),
        };
        let items: Vec<Item> = list(&reply, "projects").iter().map(|p| Item::new(&s(p, "name"), &s(p, "root")).hint(&s(p, "display")).on(b(p, "current"))).collect();
        if items.is_empty() {
            return app.say("No projects yet");
        }
        app.pick("Projects", items, |app, item| open_path(app, PathBuf::from(item.value)));
        app.pick_other("remove", |app, item| {
            app.ask(&format!("Remove {}?", item.label), &["From this list only. The folder stays."], "Remove", "Keep", move |app, yes| {
                if !yes {
                    return projects(app);
                }
                app.call("project.forget", json!({"path": item.value}), |app, result| {
                    if let Err(error) = result {
                        app.fail(&error);
                    }
                    projects(app);
                });
            });
        });
    });
}

fn last_index(app: &App) -> Option<usize> {
    if app.state.busy {
        return None;
    }
    app.state.turns.len().checked_sub(1)
}

fn retry(app: &mut App, _: &str) {
    match last_index(app) {
        Some(index) => ask_again(app, index),
        None => app.fail("Nothing to retry"),
    }
}

/// The expert in the box answers it this time, if one is picked.
fn ask_again(app: &mut App, index: usize) {
    let route = app.route_target().unwrap_or_default();
    app.act("turn.retry", json!({"index": index, "expert": route, "route": route}));
}

fn undo(app: &mut App, _: &str) {
    match last_index(app) {
        Some(index) => app.act("turn.delete", json!({"index": index})),
        None => app.fail("Nothing to undo"),
    }
}

/// Any prompt of the chat, and what the app offers on hovering it: ask it
/// again, or take it away. Its answer copied and its thinking opened as well.
fn turns(app: &mut App) {
    if app.state.turns.is_empty() {
        return app.fail("Nothing asked yet");
    }
    let items: Vec<Item> = app
        .state
        .turns
        .iter()
        .enumerate()
        .rev()
        .map(|(i, t)| {
            let who = t.route.as_ref().map(|r| app.state.expert_name(&r.expert)).unwrap_or_default();
            let asked = text::one_line(&t.prompt);
            let asked = if asked.is_empty() { t.attachments.iter().map(|a| a.name.clone()).collect::<Vec<_>>().join(", ") } else { asked };
            Item::new(&text::fit(&asked, 70), &i.to_string()).hint(&who)
        })
        .collect();
    app.pick("Prompts", items, |app, item| {
        let index: usize = item.value.parse().unwrap_or(0);
        let Some(turn) = app.state.turns.get(index).cloned() else { return };
        let mut items = Vec::new();
        if !app.state.busy {
            items.push(Item::new("Ask again", "retry"));
        }
        if !turn.reply.trim().is_empty() {
            items.push(Item::new("Copy the answer", "reply"));
        }
        items.push(Item::new("Copy the prompt", "prompt"));
        if turn.has_thought() {
            items.push(Item::new("Open or close its thinking", "thinking"));
        }
        if !app.state.busy {
            items.push(Item::new("Delete", "delete"));
        }
        app.pick(&item.label, items, move |app, item| match item.value.as_str() {
            "retry" => ask_again(app, index),
            "delete" => app.act("turn.delete", json!({"index": index})),
            "thinking" => app.feed.toggle_thinking(index),
            "reply" => copy_text(app, turn.reply.trim(), "the answer"),
            _ => copy_text(app, &turn.prompt, "the prompt"),
        });
    });
}

fn copy_text(app: &mut App, said: &str, what: &str) {
    crate::copy_to_clipboard(said);
    app.say(&format!("Copied {what}"));
}

/// The code in a reply, each block with its language.
fn code_in(reply: &str) -> Vec<(String, String)> {
    let mut out = Vec::new();
    let mut going: Option<(String, String)> = None;
    for event in Parser::new(reply) {
        match event {
            Event::Start(Tag::CodeBlock(kind)) => {
                let lang = match kind {
                    CodeBlockKind::Fenced(info) => info.split([' ', ',', '{']).next().unwrap_or("").to_string(),
                    CodeBlockKind::Indented => String::new(),
                };
                going = Some((lang, String::new()));
            }
            Event::Text(words) => {
                if let Some((_, code)) = &mut going {
                    code.push_str(&words);
                }
            }
            Event::End(TagEnd::CodeBlock) => out.extend(going.take()),
            _ => {}
        }
    }
    out
}

fn copy(app: &mut App, args: &str) {
    let Some(reply) = app.state.turns.iter().rev().map(|t| t.reply.trim()).find(|r| !r.is_empty()).map(str::to_string) else { return app.fail("Nothing to copy") };
    let blocks = code_in(&reply);
    if args == "code" && blocks.len() == 1 {
        return copy_text(app, &blocks[0].1, "the code");
    }
    if blocks.is_empty() || args == "all" {
        if args == "code" {
            return app.fail("No code in the last answer");
        }
        return copy_text(app, &reply, "the answer");
    }
    let mut items = if args == "code" { Vec::new() } else { vec![Item::new("The whole answer", "@all")] };
    items.extend(blocks.iter().enumerate().map(|(i, (lang, code))| {
        let first = text::one_line(code.lines().find(|l| !l.trim().is_empty()).unwrap_or(""));
        let kind = if lang.is_empty() { "code" } else { lang };
        Item::new(&text::fit(&first, 56), &i.to_string()).hint(&format!("{kind}, {}", count(code.lines().count(), "line")))
    }));
    app.pick("Copy", items, move |app, item| match item.value.parse::<usize>().ok().and_then(|i| blocks.get(i)) {
        Some((_, code)) => copy_text(app, code, "the code"),
        None => copy_text(app, &reply, "the answer"),
    });
}

fn show_thinking(app: &mut App, args: &str) {
    app.show_thinking = match args.to_lowercase().as_str() {
        "on" | "show" => true,
        "off" | "hide" => false,
        _ => !app.show_thinking,
    };
    app.say(if app.show_thinking { "Showing the thinking" } else { "Hiding the thinking" });
}

pub fn toggle_auto(app: &mut App) {
    let on = !b(&app.state.raw, "auto_edits");
    app.state.raw["auto_edits"] = json!(on);
    app.configure(json!({"tools": {"auto_edits": on}}));
    app.say(if on { "Edits allowed without asking" } else { "Asking before edits" });
}

fn attach_file(app: &mut App, args: &str) {
    if args.is_empty() {
        let start = if app.browsed.is_empty() { app.folder.to_string_lossy().to_string() } else { app.browsed.clone() };
        let wanted = Wanted { folder: true, either: true, ..Default::default() };
        return app.browse("Attach", &start, wanted, |app, path| attach::add(app, Path::new(&path)));
    }
    let path = app.folder.join(shellish(args));
    if !path.exists() {
        return app.fail(&format!("{args} is not there"));
    }
    attach::add(app, &path);
}

fn home() -> Option<PathBuf> {
    std::env::var_os("HOME").or_else(|| std::env::var_os("USERPROFILE")).filter(|h| !h.is_empty()).map(PathBuf::from)
}

/// A path as it is shown: ~ for home.
pub fn homely(path: &str) -> String {
    match home().and_then(|home| Path::new(path).strip_prefix(home).ok().map(Path::to_path_buf)) {
        Some(rest) if rest.as_os_str().is_empty() => "~".into(),
        Some(rest) => Path::new("~").join(rest).to_string_lossy().to_string(),
        None => path.to_string(),
    }
}

/// A path as this machine gives it, as anybody would write it. Windows names
/// what is really there "\\?\C:\work", which is not known for a home folder
/// and is more than many programs can open. One too long for them is left.
pub fn plain(path: PathBuf) -> PathBuf {
    match path.to_str().and_then(unmarked) {
        Some(plain) => PathBuf::from(plain),
        None => path,
    }
}

fn unmarked(path: &str) -> Option<String> {
    let rest = path.strip_prefix(r"\\?\")?;
    let plain = match rest.strip_prefix(r"UNC\") {
        Some(share) => format!(r"\\{share}"),
        None if rest.as_bytes().get(1) == Some(&b':') => rest.to_string(),
        None => return None,
    };
    (plain.len() < 260).then_some(plain)
}

/// A path as far as it is typed: the folder it has come to, the start of a
/// name in there, and all that was typed before that name.
pub fn begun<'a>(typed: &'a str, base: &Path) -> (PathBuf, &'a str, &'a str) {
    let slash = typed.rfind(|c: char| c == '/' || cfg!(windows) && c == '\\');
    let quote = typed.len() - typed.trim_start_matches([' ', '"', '\'']).len();
    let (lead, name) = typed.split_at(slash.map_or(quote, |i| i + 1));
    (base.join(shellish(lead)), name, lead)
}

/// The home folder and the one above, which go on with a slash: they are not
/// the start of the name of something.
pub fn names_a_folder(name: &str, lead: &str) -> bool {
    name == ".." || name == "~" && !lead.contains(['/', '\\'])
}

/// A path as typed: ~ for home, and quotes around one with spaces.
pub fn shellish(raw: &str) -> String {
    let raw = raw.trim().trim_matches(['"', '\'']);
    if raw == "~" {
        return home().map_or(raw.to_string(), |h| h.to_string_lossy().to_string());
    }
    if let Some(rest) = raw.strip_prefix("~/") {
        if let Some(home) = home() {
            let whole = home.join(rest).to_string_lossy().to_string();
            // The slash at the end says it is a folder that is being gone into.
            return if rest.is_empty() { format!("{}/", whole.trim_end_matches('/')) } else { whole };
        }
    }
    raw.to_string()
}

fn keep_test(app: &mut App, _: &str) {
    let Some((id, name)) = app.testing.clone() else { return app.fail("Nothing is being tested") };
    app.call("lab.keep", json!({"id": id}), move |app, result| {
        match result {
            Ok(_) => {
                app.testing = None;
                app.say(&format!("Kept {name}"));
            }
            Err(error) => app.fail(&error),
        }
        app.reload_config();
    });
}

fn end_test(app: &mut App, _: &str) {
    if app.testing.take().is_none() {
        return app.fail("Nothing is being tested");
    }
    app.act("lab.test.stop", json!({}));
    app.say("Stopped testing");
}

fn eject(app: &mut App) {
    app.act("release", json!({"all": true}));
    app.say("Models unloaded");
}

fn open_folder(app: &mut App, args: &str) {
    if args.is_empty() {
        let start = app.folder.to_string_lossy().to_string();
        return app.browse("Work in", &start, Wanted { folder: true, ..Default::default() }, |app, path| open_path(app, PathBuf::from(path)));
    }
    let path = app.folder.join(shellish(args));
    let Ok(path) = std::fs::canonicalize(&path) else {
        return app.fail(&format!("{args} is not there"));
    };
    open_path(app, plain(path));
}

fn open_path(app: &mut App, path: PathBuf) {
    let shown = path.to_string_lossy().to_string();
    app.call("project.open", json!({"path": shown}), move |app, result| match result {
        Ok(_) => {
            app.folder = path;
            app.refresh_files();
        }
        Err(error) => app.fail(&error),
    });
}

/// What Crucible is fetching for itself: stopped while it is, and gone on
/// with or tried again when it is not.
fn setup(app: &mut App) {
    let setup = app.state.raw.get("setup").cloned().unwrap_or(Value::Null);
    let items = list(&setup, "items");
    if b(&setup, "running") {
        return app.ask("Stop the downloads?", &["They carry on from where they were when resumed."], "Stop", "Keep going", |app, yes| {
            if yes {
                app.act("setup.stop", json!({}));
            }
        });
    }
    if items.iter().any(|i| ["failed", "stopped"].contains(&s(i, "state").as_str())) {
        app.act("setup.retry", json!({}));
        return app.say("Carrying on");
    }
    app.say("Everything is here");
}

/// Dollars, as a cost is read: cents under ten, whole dollars over.
fn dollars(amount: f64) -> String {
    if amount < 10.0 { format!("${amount:.2}") } else { format!("${amount:.0}") }
}

/// How wide the names and the bars of /usage are, in a window this wide.
fn usage_columns(cols: usize) -> (usize, usize) {
    if cols >= 84 { (22, 20) } else { (16, 8) }
}

fn meter(cols: usize, label: &str, share: f64, said: &str) -> Line<'static> {
    let (names, room) = usage_columns(cols);
    let mut spans = vec![Span::raw("   "), Span::styled(text::pad(label, names), theme::dim())];
    spans.extend(chrome::bar(share, room));
    if share > 0.9 {
        spans[2].style = theme::bad();
    }
    spans.push(Span::styled(format!("  {said}"), theme::dim()));
    Line::from(spans)
}

/// What the foot of the app's side menu says: the models in memory, what the
/// frontier ones have cost, and how much of their limits is left.
fn usage(app: &mut App) {
    let raw = app.state.raw.clone();
    let seats = list(&raw, "local_models").iter().map(|m| if b(m, "delegator") || s(m, "seat").is_empty() { "Delegator".to_string() } else { app.state.expert_name(&s(m, "seat")) }).collect::<Vec<_>>();
    app.read("Usage", move |cols| usage_rows(&raw, &seats, cols).into_iter().map(|row| Line::from(text::fit_spans(row.spans, cols - 1))).collect());
}

fn usage_rows(raw: &Value, seats: &[String], cols: usize) -> Vec<Line<'static>> {
    let names = usage_columns(cols).0;
    let tally = |key: &str| {
        let v = raw.get(key).cloned().unwrap_or(Value::Null);
        format!("{} in, {} out, {}", compact(n(&v, "input_tokens")), compact(n(&v, "output_tokens")), count(n(&v, "turns") as usize, "prompt"))
    };
    let line = |label: &str, said: String| Line::from(vec![Span::raw("   "), Span::styled(text::pad(label, names), theme::dim()), Span::styled(said, theme::text())]);
    let mut rows = vec![chrome::heading("TOKENS"), line("This chat", tally("session_usage")), line("This project", tally("project_usage"))];
    let size = n(raw, "context_size");
    if size > 0.0 {
        let used = n(raw, "context_used");
        rows.push(meter(cols, "Context", used / size, &format!("{} of {}", compact(used), compact(size))));
    }
    rows.push(Line::default());
    rows.push(chrome::heading("IN MEMORY"));
    let total = n(raw, "memory_total");
    for (m, who) in list(raw, "local_models").iter().zip(seats) {
        let file = s(m, "file");
        let said = format!("{}  {}", bytes(n(m, "bytes")), file.strip_suffix(".gguf").unwrap_or(&file));
        rows.push(if total > 0.0 { meter(cols, who, n(m, "bytes") / total, &said) } else { line(who, said) });
    }
    if list(raw, "local_models").is_empty() {
        rows.push(line("Nothing", String::new()));
    }
    let frontier = list(raw, "frontier");
    if !frontier.is_empty() {
        rows.push(Line::default());
        rows.push(chrome::heading("FRONTIER"));
    }
    for m in frontier {
        let part = |key: &str| m.get(key).cloned().unwrap_or(Value::Null);
        let sent = |t: &Value| n(t, "input") + n(t, "cache_read") + n(t, "cache_write");
        let (session, month) = (part("session"), part("month"));
        let cost = match (session.get("cost").and_then(Value::as_f64), month.get("cost").and_then(Value::as_f64)) {
            (Some(a), Some(m)) => format!("{} this chat, {} this month", dollars(a), dollars(m)),
            _ => "no price".to_string(),
        };
        rows.push(line(&s(m, "model"), cost));
        rows.push(line("", format!("{}, {} in, {} out", s(m, "provider"), compact(sent(&session)), compact(n(&session, "output")))));
        for limit in list(m, "limits") {
            let (of, left) = (n(limit, "limit"), n(limit, "remaining"));
            let resets = s(limit, "resets");
            let when = if resets.is_empty() { String::new() } else { format!(", resets {resets}") };
            rows.push(meter(cols, &format!("  {}", s(limit, "what")), if of > 0.0 { (of - left) / of } else { 0.0 }, &format!("{} of {} left{when}", compact(left), compact(of))));
        }
        if n(m, "context") > 0.0 {
            rows.push(meter(cols, "  context", n(m, "prompt") / n(m, "context"), &format!("{} of {}", compact(n(m, "prompt")), compact(n(m, "context")))));
        }
    }
    rows
}

/// The end of the log the engine writes, and after it what it printed, which
/// is only anything when it failed before it had a log.
fn log(app: &mut App) {
    app.call("about", json!({}), |app, result| {
        let path = result.ok().and_then(|a| a.get("files").map(|f| s(f, "log"))).unwrap_or_default();
        let mut said = if path.is_empty() { String::new() } else { end_of(Path::new(&shellish(&path)), 400_000) };
        for line in app.engine.said.lock().unwrap().iter() {
            said.push_str(line);
            said.push('\n');
        }
        app.read("Engine log", move |cols| view::log(&said, cols));
        if let Some(overlay::Overlay::Read(m)) = &mut app.overlay {
            m.view.top = usize::MAX / 2;
        }
    });
}

/// The last lines of a file, as many whole ones as `most` bytes hold.
fn end_of(path: &Path, most: u64) -> String {
    let read = || -> std::io::Result<String> {
        let mut file = std::fs::File::open(path)?;
        let from = file.metadata()?.len().saturating_sub(most);
        file.seek(SeekFrom::Start(from))?;
        let mut raw = Vec::new();
        file.take(most).read_to_end(&mut raw)?;
        let said = String::from_utf8_lossy(&raw);
        Ok(if from > 0 { said.split_once('\n').map_or("", |(_, rest)| rest).to_string() } else { said.to_string() })
    };
    read().unwrap_or_default()
}

pub fn licenses(app: &mut App) {
    app.read("Licenses", |cols| view::words(crate::NOTICES, cols));
}

pub fn update(app: &mut App) {
    app.ask("Update Crucible CLI?", &["Leaves for a moment to install the newest version."], "Update", "Not now", |app, yes| {
        if yes {
            app.external = Some(External::Update(crate::update_command()));
        }
    });
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::engine::Engine;

    fn app() -> App {
        let mut app = App::new(Engine::none(), "/".into(), false);
        app.state.apply(json!({"experts": [{"id": "programming", "name": "Programming", "tag": "PRG", "phase": "dormant"}, {"id": "tax", "name": "Tax Law", "tag": "TAX", "phase": "unconfigured"}]}));
        app.files = vec!["src/build.js".into(), "docs/bus.md".into(), "README.md".into()];
        app
    }

    fn typed(app: &mut App, text: &str) -> Vec<String> {
        app.input.set(text);
        after_typing(app);
        refresh_menu(app);
        if menu_open(app) { menu(app).iter().map(|c| c.name.clone()).collect() } else { Vec::new() }
    }

    #[test]
    fn no_command_answers_to_two_names_of_anothers() {
        let mut seen = std::collections::HashSet::new();
        for c in COMMANDS {
            assert!(seen.insert(c.name), "{}", c.name);
            assert!(c.also.is_empty() || seen.insert(c.also), "{}", c.also);
            assert!(!c.what.ends_with('.') && text::width(c.what) <= 40, "{}", c.what);
        }
    }

    #[test]
    fn the_menu_offers_what_begins_so_then_what_has_it() {
        let mut app = app();
        assert_eq!(typed(&mut app, "/mod"), vec!["/models"]);
        assert_eq!(typed(&mut app, "/think"), vec!["/thinking", "/showthinking"]);
        assert_eq!(typed(&mut app, "/prog"), vec!["/programming"]);
        assert!(typed(&mut app, "/tax").is_empty(), "an expert with no model is not offered");
        assert!(typed(&mut app, "/models x").is_empty());
        assert!(typed(&mut app, "what /mod").is_empty());
    }

    #[test]
    fn a_file_is_found_by_letters_of_it() {
        let mut app = app();
        assert_eq!(typed(&mut app, "look at @sbjs"), vec!["@src/build.js"]);
        assert_eq!(typed(&mut app, "@bu")[0], "@docs/bus.md", "the shorter of two as good");
        assert_eq!(fuzzy("a/b.c", "zz"), None);
        complete(&mut app);
        assert_eq!(app.input.text, "@docs/bus.md ");
        assert!(typed(&mut app, "@README.md").is_empty(), "written out, there is nothing to offer");
    }

    #[test]
    fn esc_puts_the_menu_away_and_leaves_what_was_typed() {
        let mut app = app();
        typed(&mut app, "fix @bu");
        assert!(menu_open(&app));
        shut_menu(&mut app);
        assert!(!menu_open(&app));
        assert_eq!(app.input.text, "fix @bu");
        assert!(!typed(&mut app, "fix @bus").is_empty());
    }

    #[test]
    fn an_expert_is_known_by_its_name_its_id_or_its_tag() {
        let app = app();
        for name in ["programming", "Programming", "PRG", "prg"] {
            assert_eq!(app.state.expert_named(name).as_deref(), Some("programming"));
        }
        assert_eq!(app.state.expert_named("tax-law").as_deref(), Some("tax"));
        assert_eq!(app.state.expert_named(""), None);
    }

    #[test]
    fn the_code_in_an_answer_is_taken_out_whole() {
        let blocks = code_in("Do this:\n\n```python title=x\na = 1\n\nb = 2\n```\n\nthen\n\n```\nplain\n```\n");
        assert_eq!(blocks, vec![("python".into(), "a = 1\n\nb = 2\n".into()), (String::new(), "plain\n".into())]);
    }

    #[test]
    fn a_path_is_offered_as_it_is_typed() {
        let folder = std::env::temp_dir().join(format!("crucible-paths-{}", std::process::id()));
        std::fs::create_dir_all(folder.join("alpha/inner")).unwrap();
        std::fs::write(folder.join("apple.txt"), "").unwrap();
        let mut app = app();
        app.folder = folder.clone();
        assert_eq!(typed(&mut app, "/open a"), vec!["alpha/"], "only folders can be worked in");
        assert_eq!(typed(&mut app, "/attach a"), vec!["alpha/", "apple.txt"]);
        complete(&mut app);
        assert_eq!(app.input.text, "/attach alpha/");
        assert_eq!(menu(&app).len(), 1);
        // Enter goes on with a path begun, and takes one written out whole.
        typed(&mut app, "/open al");
        run_chosen(&mut app);
        assert_eq!(app.input.text, "/open alpha/");
        typed(&mut app, "/open alpha");
        run_chosen(&mut app);
        assert_eq!(app.input.text, "");
        // What the home folder is called is not in this one.
        assert_eq!(typed(&mut app, "/open ~"), vec!["~/"]);
        assert_eq!(typed(&mut app, "/open alpha/.."), vec!["alpha/../"]);
        assert_eq!(typed(&mut app, "/open alpha/../al"), vec!["alpha/../alpha/"]);
        typed(&mut app, "/open ~");
        run_chosen(&mut app);
        assert_eq!(app.input.text, "", "written out whole");
        std::fs::remove_dir_all(&folder).unwrap();
    }

    #[test]
    fn a_path_windows_gives_is_written_as_anybody_would() {
        for (given, wanted) in [
            (r"\\?\C:\work\tides", r"C:\work\tides"),
            (r"\\?\UNC\box\share\a", r"\\box\share\a"),
            (r"\\?\Volume{4c1b}\a", r"\\?\Volume{4c1b}\a"),
            (r"C:\work", r"C:\work"),
            ("/home/me/tides", "/home/me/tides"),
        ] {
            assert_eq!(plain(given.into()), PathBuf::from(wanted));
        }
        let long = format!(r"\\?\C:\{}", "deep".repeat(80));
        assert_eq!(plain(long.clone().into()), PathBuf::from(long));
    }

    #[test]
    fn a_slash_that_is_no_command_is_sent_when_it_is_a_path() {
        let mut app = app();
        assert!(!run(&mut app, "etc/hosts is odd"));
        assert!(!run(&mut app, "programming why"), "a prompt for one expert");
        assert!(run(&mut app, "nonsense"));
        assert!(app.note.as_ref().is_some_and(|(said, bad, _)| *bad && said == "No command /nonsense"));
    }

    #[test]
    fn picking_an_expert_loads_it_and_is_remembered_where_the_app_does() {
        let mut app = app();
        run(&mut app, "programming");
        let asked: Vec<(String, Value)> = app.engine.asked.iter().map(|(_, m, p)| (m.clone(), p.clone())).collect();
        assert!(asked.contains(&("prefs.set".into(), json!({"key": "route", "value": "programming"}))));
        assert!(asked.contains(&("route.pick".into(), json!({"expert": "programming", "load": true}))));
        assert_eq!(app.route_target().as_deref(), Some("programming"));
        // One without a model sends prompts to the delegator, and says so.
        run(&mut app, "tax");
        assert_eq!(app.route_target(), None);
        assert_eq!(app.engine.asked.last().unwrap().2, json!({"expert": "", "load": true}));
    }

    #[test]
    fn whoever_reads_the_next_prompt_is_loaded_as_it_is_typed() {
        let mut app = app();
        app.first_push = false;
        let loads = |app: &App| app.engine.asked.iter().filter(|(_, m, _)| m == "route.pick").map(|(_, _, p)| s(p, "expert")).collect::<Vec<_>>();
        // Another chat each time, which is another prompt.
        let hello = |app: &mut App, provider: &str, more: Value| {
            let mut state = json!({"experts": [{"id": "programming", "name": "Programming", "phase": "dormant", "provider": provider}]});
            state.as_object_mut().unwrap().extend(more.as_object().unwrap().clone());
            app.state.apply(state);
            app.session += "|";
            typed(app, "hello");
        };
        for command in ["/", "/models", "!ls", " ", ""] {
            typed(&mut app, command);
        }
        assert!(loads(&app).is_empty(), "nothing for a command");
        typed(&mut app, "w");
        typed(&mut app, "why is the sea");
        assert_eq!(loads(&app), [""], "the delegator, once");
        hello(&mut app, "", json!({"local_models": [{"seat": "", "file": "d.gguf", "delegator": true}]}));
        assert_eq!(loads(&app).len(), 1, "it is there already");
        app.route = "programming".into();
        hello(&mut app, "", json!({"local_models": [{"seat": "", "file": "d.gguf", "delegator": true}]}));
        assert_eq!(loads(&app), ["", "programming"]);
        hello(&mut app, "", json!({"local_models": [{"seat": "programming", "file": "p.gguf", "delegator": false}]}));
        hello(&mut app, "", json!({"busy": true}));
        hello(&mut app, "Brain", json!({}));
        assert_eq!(loads(&app).len(), 2, "there already, at work, and a provider's");
    }

    #[test]
    fn a_long_log_is_read_from_its_end_in_whole_lines() {
        let file = std::env::temp_dir().join(format!("crucible-log-{}", std::process::id()));
        std::fs::write(&file, "info  | first\ninfo  | second\nwarn  | third\n").unwrap();
        assert_eq!(end_of(&file, 1000), "info  | first\ninfo  | second\nwarn  | third\n");
        assert_eq!(end_of(&file, 20), "warn  | third\n");
        std::fs::remove_file(&file).unwrap();
        assert_eq!(end_of(&file, 20), "");
    }

    #[test]
    fn what_is_picked_in_bench_is_there_when_it_is_opened_again() {
        let mut app = app();
        run(&mut app, "bench");
        let on = |app: &App| matches!(app.screen, Screen::Page(Page::Bench(_)));
        assert!(on(&app) && app.bench.is_none());
        app.back();
        assert!(!on(&app) && app.bench.is_some());
        run(&mut app, "bench");
        assert!(on(&app) && app.bench.is_none(), "the same one, and not another");
        // From a page under another, the chat is one step away.
        run(&mut app, "models");
        app.back_to_chat();
        assert!(matches!(app.screen, Screen::Chat) && app.bench.is_some());
    }

    #[test]
    fn what_is_asked_during_a_test_goes_to_the_model_under_it() {
        let mut app = app();
        run(&mut app, "programming");
        app.testing = Some(("tides".into(), "Tides".into()));
        app.state.apply(json!({"experts": [{"id": "programming", "name": "Programming", "phase": "ready"}, {"id": "lab-test", "name": "Tides (testing)", "phase": "ready"}]}));
        assert_eq!(app.route_target().as_deref(), Some("lab-test"));
        run(&mut app, "expert delegator");
        assert!(app.note.as_ref().is_some_and(|(said, bad, _)| *bad && said.contains("/endtest")));
        // Over, its seat is gone, and what it answered still says who it was.
        app.testing = None;
        app.state.apply(json!({"experts": [{"id": "programming", "name": "Programming", "phase": "ready"}]}));
        assert_eq!(app.route_target().as_deref(), Some("programming"));
        assert_eq!(app.state.expert_name("lab-test"), "Tides (testing)");
    }
}
