// SPDX-License-Identifier: MIT
//! Everything the terminal is showing, and what each key does to it.

use crate::attach::{self, Outbox, Tile};
use crate::bench::Bench;
use crate::commands;
use crate::composer::Composer;
use crate::doing::{self, Shown};
use crate::engine::{Engine, Msg};
use crate::feed::{Feed, Local};
use crate::models::{self, Models};
use crate::overlay::{self, Overlay};
use crate::reasoning::{self, Profiles};
use crate::screens::{self, Page};
use crate::settings::{self, Settings};
use crate::shelf::{self, Shelf};
use crate::state::{self, b, list, s, Action, State};
use crate::text;
use crate::theme;
use ratatui::layout::Rect;
use ratatui::crossterm::event::{Event, KeyCode, KeyEvent, KeyEventKind, KeyModifiers, MouseButton, MouseEvent, MouseEventKind};
use serde_json::{json, Value};
use std::collections::{HashMap, VecDeque};
use std::path::PathBuf;
use std::time::{Duration, Instant};

pub type Then = Box<dyn FnOnce(&mut App, Result<Value, String>)>;

pub enum Screen {
    Chat,
    Settings(Box<Settings>),
    Models(Box<Models>),
    Page(Page),
}

/// Something that needs the terminal to itself for a moment.
pub enum External {
    Suspend,
    /// A file in the person's own editor, at a line of it, or 0.
    Edit(PathBuf, usize),
    /// What is in the box, in the person's own editor.
    Prompt,
    /// Their own shell, in the project.
    Shell,
    Update(String),
}

#[derive(Clone, Copy)]
pub struct Selection {
    pub from: (u16, u16),
    pub to: (u16, u16),
    pub done: bool,
}

/// The seat a model being tested is given. See kTestSeat in src/gui/app.hpp.
const TEST_SEAT: &str = "lab-test";

pub struct App {
    pub engine: Engine,
    pub state: State,
    pub config: Value,
    pub data: HashMap<String, Value>,
    waiting: HashMap<u64, Then>,
    pub input: Composer,
    /// Where the words in the box are drawn, and which row of them is first.
    pub box_at: (Rect, usize),
    pub screen: Screen,
    /// The screens under the one showing, which Esc goes back to.
    behind: Vec<Screen>,
    pub overlay: Option<Overlay>,
    pub feed: Feed,
    pub open: bool,
    /// Whether thinking is drawn in full. It starts closed, and /showthinking
    /// opens it.
    pub show_thinking: bool,
    /// Where prompts go: an expert's id, or empty for the delegator. The app
    /// and this remember it in the one place.
    pub route: String,
    routed: bool,
    /// The prompt a model was last loaded for as it was typed.
    loaded_for: String,
    pub profiles: Profiles,
    pub menu: commands::Menu,
    pub menu_at: usize,
    /// The word whose menu was put away with Esc, until another is typed.
    pub menu_shut: Option<String>,
    pub note: Option<(String, bool, Instant)>,
    pub quitting: bool,
    pub folder: PathBuf,
    pub began: Option<Instant>,
    pub born: Instant,
    pub queue: VecDeque<String>,
    pub attached: Vec<Tile>,
    pub outbox: Option<Outbox>,
    pub tiles_made: u64,
    pub local: Vec<Local>,
    pub session: String,
    names: String,
    pub ctrl_c: Option<Instant>,
    pub esc: Option<Instant>,
    /// The folder a file was last chosen from.
    pub browsed: String,
    pub selection: Option<Selection>,
    pub external: Option<External>,
    pub dirty: bool,
    pub truecolor: bool,
    pub gone: Option<String>,
    pub first_push: bool,
    resume: bool,
    /// The chat to go back to once an engine started again is up.
    returning: Option<String>,
    resent: Option<Instant>,
    trust_asked: String,
    pub files: Vec<String>,
    pub tree_asked: Option<Instant>,
    pub theme_choice: String,
    /// A fine-tune being tried: its recipe and its name.
    pub testing: Option<(String, String)>,
    /// Bench as it was left: what is picked for a run and what is being
    /// compared stay for as long as the program is open, as in the app.
    pub bench: Option<Box<Bench>>,
    /// The delegator being fetched, seated once it is in the folder.
    pub fetching_delegator: Option<settings::Wanted>,
    /// The downloads known to have finished.
    pub downloaded: Vec<String>,
    /// What a slider has been moved to and the engine not told of yet, and
    /// when it last moved.
    pub unsaved: Option<(Instant, Value)>,
    /// When the engine's status last changed: most of what it says is news,
    /// and what it said before a prompt is not news after it.
    pub status_at: Option<Instant>,
    last_status: String,
    last_notice: String,
    pub shown: Shown,
    pub shelf: Shelf,
    /// The question about an edit, drawn once for the room there is.
    pub edit_drawn: Option<(usize, usize, crate::transcript::Rows)>,
}

impl App {
    pub fn new(engine: Engine, folder: PathBuf, resume: bool) -> App {
        App {
            engine,
            state: State::default(),
            config: Value::Null,
            data: HashMap::new(),
            waiting: HashMap::new(),
            input: Composer::multiline(),
            box_at: Default::default(),
            screen: Screen::Chat,
            behind: Vec::new(),
            overlay: None,
            feed: Feed::default(),
            open: false,
            show_thinking: false,
            route: String::new(),
            routed: false,
            loaded_for: String::new(),
            profiles: Profiles::default(),
            menu: commands::Menu::default(),
            menu_at: 0,
            menu_shut: None,
            note: None,
            quitting: false,
            folder,
            began: None,
            born: Instant::now(),
            queue: VecDeque::new(),
            attached: Vec::new(),
            outbox: None,
            tiles_made: 0,
            local: Vec::new(),
            session: String::new(),
            names: String::new(),
            ctrl_c: None,
            esc: None,
            browsed: String::new(),
            selection: None,
            external: None,
            dirty: true,
            truecolor: theme::truecolor(),
            gone: None,
            first_push: true,
            resume,
            returning: None,
            resent: None,
            trust_asked: String::new(),
            files: Vec::new(),
            tree_asked: None,
            theme_choice: "auto".into(),
            testing: None,
            bench: None,
            fetching_delegator: None,
            downloaded: Vec::new(),
            unsaved: None,
            status_at: Some(Instant::now()),
            last_status: String::new(),
            last_notice: String::new(),
            shown: Shown::default(),
            shelf: Shelf::default(),
            edit_drawn: None,
        }
    }

    // --- talking to the engine ------------------------------------------------

    pub fn call(&mut self, method: &str, params: Value, then: impl FnOnce(&mut App, Result<Value, String>) + 'static) {
        let id = self.engine.call(method, params);
        self.waiting.insert(id, Box::new(then));
    }

    /// A call whose only news is if it failed.
    pub fn act(&mut self, method: &str, params: Value) {
        self.call(method, params, |app, result| {
            if let Err(error) = result {
                app.fail(&error);
            }
        });
    }

    /// Ask for a lookup and keep the answer under its name.
    pub fn fetch(&mut self, method: &str) {
        let name = method.to_string();
        self.call(method, json!({}), move |app, result| match result {
            Ok(value) => {
                app.data.insert(name.clone(), value);
                settings::fetched(app, &name);
            }
            Err(error) => {
                app.data.insert(format!("{name}!"), Value::String(error));
            }
        });
    }

    pub fn reload_config(&mut self) {
        self.call("config", json!({}), |app, result| {
            if let Ok(value) = result {
                app.config = value;
                // A slider still being moved is ahead of what was read.
                if let Some((_, patch)) = &app.unsaved {
                    state::merge(&mut app.config, patch);
                }
            }
        });
    }

    /// Change settings. The app and this share the one file. It shows at
    /// once, and is read back in case it was refused.
    pub fn configure(&mut self, patch: Value) {
        state::merge(&mut self.config, &patch);
        self.call("config.set", patch, |app, result| {
            match result {
                Ok(reply) => {
                    if let Some(first) = state::words(&reply, "warnings").first() {
                        app.fail(first);
                    }
                }
                Err(error) => app.fail(&error),
            }
            app.reload_config();
        });
    }

    /// Remember something about how this is used, beside what the app
    /// remembers about its window.
    pub fn remember(&mut self, key: &str, value: Value) {
        self.call("prefs.set", json!({"key": key, "value": value}), |_, _| {});
    }

    pub fn say(&mut self, text: &str) {
        self.note = Some((text.to_string(), false, Instant::now()));
    }

    pub fn fail(&mut self, text: &str) {
        self.note = Some((text::capitalized(text), true, Instant::now()));
    }

    /// Say what is under way, for as long as it takes. What is said otherwise
    /// goes by itself after a few seconds.
    pub fn say_until_done(&mut self, text: &str) {
        self.note = Some((text.to_string(), false, Instant::now() + Duration::from_secs(3600)));
    }

    /// Take back what was said of something under way, now that it is over.
    pub fn unsay(&mut self, text: &str) {
        if self.note.as_ref().is_some_and(|(said, _, _)| said == text) {
            self.note = None;
        }
    }

    // --- going between screens --------------------------------------------------

    /// To `screen`, with the one showing kept under it.
    pub fn go(&mut self, screen: Screen) {
        // What was said was about where it was said.
        self.note = None;
        let was = std::mem::replace(&mut self.screen, screen);
        if !matches!(was, Screen::Chat) {
            self.behind.push(was);
        }
    }

    /// Back to the screen this one was opened from.
    pub fn back(&mut self) {
        let under = self.behind.pop().unwrap_or(Screen::Chat);
        let was = std::mem::replace(&mut self.screen, under);
        self.left(was);
        screens::returned(self);
    }

    pub fn back_to_chat(&mut self) {
        let was = std::mem::replace(&mut self.screen, Screen::Chat);
        for screen in std::mem::take(&mut self.behind).into_iter().chain([was]) {
            self.left(screen);
        }
    }

    fn left(&mut self, screen: Screen) {
        // What was said there was about it, unless it is what closed it.
        if self.note.as_ref().is_some_and(|(_, _, at)| at.elapsed() > Duration::from_millis(100)) {
            self.note = None;
        }
        if let Screen::Page(Page::Bench(x)) = screen {
            self.bench = Some(x);
        }
    }

    // --- what comes in --------------------------------------------------------

    pub fn handle(&mut self, msg: Msg) {
        match msg {
            Msg::Term(event) => self.on_term(event),
            Msg::Push(run, value) if run == self.engine.run => self.on_push(value),
            Msg::Reply(run, id, result) if run == self.engine.run => {
                if let Some(then) = self.waiting.remove(&id) {
                    then(self, result);
                }
            }
            Msg::Gone(run, tail) if run == self.engine.run => {
                self.gone = Some(tail);
                self.quitting = true;
            }
            // From an engine that was replaced.
            Msg::Push(..) | Msg::Reply(..) | Msg::Gone(..) => return,
            Msg::Work(work) => work(self),
            Msg::Window(color) => {
                theme::begin(theme::Window::of(color));
                theme::choose(&self.theme_choice);
                self.recolor();
            }
            Msg::Quit => self.quitting = true,
            Msg::Tick => {
                settings::tick(self);
                screens::tick(self);
            }
        }
        self.shown.follow(&self.state, Instant::now());
        reasoning::follow(self);
        commands::refresh_menu(self);
        if self.note.as_ref().is_some_and(|(_, _, at)| at.elapsed() > Duration::from_secs(8)) {
            self.note = None;
        }
        self.dirty = true;
    }

    fn on_push(&mut self, value: Value) {
        if self.state.apply(value) {
            self.resent = None;
        } else if self.resent.is_none_or(|at| at.elapsed() > Duration::from_secs(1)) {
            // It names a turn this never had. Asked for whole, once: the
            // transcript stays as it was until they come.
            self.resent = Some(Instant::now());
            self.call("page.resend", json!({}), |_, _| {});
        }
        if self.first_push {
            self.first_push = false;
            self.startup();
        }
        if self.state.status != self.last_status {
            self.last_status = self.state.status.clone();
            self.status_at = Some(Instant::now());
        }
        self.hear_notices();
        // The names above the replies are the roster's, so a renamed expert
        // is a different drawing of every turn it answered.
        let names: String = self.state.experts.iter().map(|e| format!("{}={},", e.id, e.name)).collect();
        if names != self.names {
            self.names = names;
            self.feed.clear();
        }
        // The folder this is working in, as a chat from another project moves it.
        if let Some(project) = self.state.raw.get("project") {
            if b(project, "open") && !b(project, "scratchpad") {
                let root = s(project, "root");
                if !root.is_empty() {
                    self.folder = PathBuf::from(root);
                }
            }
        }
        let session = s(&self.state.raw, "session");
        if session != self.session {
            // A chat that had no id and gets one is the same chat.
            let named = self.session.is_empty() && !self.state.turns.is_empty() && self.state.turns.len() < 2;
            self.session = session;
            if !named {
                self.local.clear();
                self.feed.reset();
            }
        }
        if self.state.busy {
            if self.began.is_none() {
                self.began = Some(Instant::now());
                self.status_at = None;
            }
        } else {
            if self.began.take().is_some() {
                self.unsay("Stopping");
            }
            if self.outbox.is_none() {
                if let Some(next) = self.queue.pop_front() {
                    self.submit(next);
                }
            }
        }
        if self.state.pending_edit.is_none() {
            self.edit_drawn = None;
        }
        self.tell_route();
        self.ask_trust();
        shelf::follow(self);
        screens::on_push(self);
    }

    fn hear_notices(&mut self) {
        let notice = state::words(&self.state.raw, "notices").pop().unwrap_or_default();
        if notice == self.last_notice {
            return;
        }
        let first = self.last_notice.is_empty() && self.born.elapsed() < Duration::from_secs(1);
        self.last_notice = notice.clone();
        if !first && !notice.is_empty() {
            self.say(&text::capitalized(&text::clean(&notice)));
        }
    }

    fn startup(&mut self) {
        self.reload_config();
        self.fetch("models");
        self.fetch("providers");
        self.fetch("runtimes");
        self.call("prefs", json!({}), |app, result| {
            let Ok(prefs) = result else { return };
            app.input.recall(state::words(&prefs, "cli_history"));
            app.route = s(&prefs, "route");
            app.routed = false;
            app.tell_route();
            let theme_choice = s(&prefs, "cli_theme");
            if !theme_choice.is_empty() {
                app.set_theme(&theme_choice);
            }
        });
        let path = self.folder.to_string_lossy().to_string();
        self.call("project.open", json!({"path": path}), |app, result| {
            if let Err(error) = result {
                app.fail(&error);
            }
            app.after_open();
        });
    }

    /// The expert the box was left on, told to the engine now rather than
    /// with the first prompt: until then it takes the delegator to be wanted.
    /// Nothing is loaded for it until a prompt is sent.
    fn tell_route(&mut self) {
        if self.routed {
            return;
        }
        if let Some(expert) = self.route_target() {
            self.routed = true;
            self.call("route.pick", json!({"expert": expert, "load": false}), |_, _| {});
        }
    }

    /// Whoever will read the next prompt, loaded while it is being typed, as
    /// the app does (loadForTyping in ui/chat.js). Nothing is loaded for a
    /// terminal that was only opened, since the card may be wanted for
    /// something else. Somebody typing is about to ask for one, and the
    /// seconds it takes are spent on the typing and not after it. Once for
    /// each prompt, and never for a command.
    pub fn load_for_typing(&mut self) {
        let said = self.input.text.trim_start();
        if said.is_empty() || said.starts_with(['/', '!']) || self.first_push || self.state.busy || self.testing.is_some() {
            return;
        }
        let target = self.route_target().unwrap_or_default();
        let prompt = format!("{target}|{}|{}", self.session, self.state.turns.len());
        if self.loaded_for == prompt {
            return;
        }
        self.loaded_for = prompt;
        let here = list(&self.state.raw, "local_models").iter().any(|m| if target.is_empty() { b(m, "delegator") } else { s(m, "seat") == target && !b(m, "delegator") });
        // A provider's model is a request away, and one whose file is gone
        // would only say so.
        let nothing = self.state.expert(&target).is_some_and(|e| !e.provider.is_empty() || e.phase == "missing");
        if !here && !nothing {
            self.call("route.pick", json!({"expert": target, "load": true}), |_, _| {});
        }
    }

    fn after_open(&mut self) {
        let project = self.state.raw.get("project");
        if project.is_some_and(|p| !s(p, "pending_trust").is_empty()) {
            return;
        }
        self.refresh_files();
        if let Some(id) = self.returning.take().filter(|id| !id.is_empty()) {
            return self.act("history.open", json!({"id": id}));
        }
        if std::mem::take(&mut self.resume) {
            self.call("history", json!({}), |app, result| {
                let id = result.ok().and_then(|h| list(&h, "sessions").first().map(|f| s(f, "id"))).unwrap_or_default();
                if id.is_empty() {
                    app.say("Nothing to continue");
                } else {
                    app.act("history.open", json!({"id": id}));
                }
            });
        }
    }

    /// Start the engine again and come back to this chat: how it takes up
    /// another llama.cpp. The app closes its window for that and opens it
    /// again; here the screen stays.
    pub fn restart_engine(&mut self) {
        self.waiting.clear();
        self.outbox = None;
        self.queue.clear();
        self.returning = Some(self.session.clone());
        self.state = State::default();
        self.session.clear();
        self.feed.reset();
        self.first_push = true;
        self.trust_asked.clear();
        self.data.clear();
        self.back_to_chat();
        match self.engine.restart() {
            Ok(()) => self.say("Restarting"),
            Err(error) => {
                self.gone = Some(error.to_string());
                self.quitting = true;
            }
        }
    }

    fn ask_trust(&mut self) {
        let Some(project) = self.state.raw.get("project") else { return };
        let asking = s(project, "pending_trust");
        if asking.is_empty() {
            self.trust_asked.clear();
            return;
        }
        if asking == self.trust_asked {
            return;
        }
        self.trust_asked = asking.clone();
        let shown = s(project, "pending_display");
        let shown = if shown.is_empty() { asking } else { shown };
        self.ask("Trust this folder?", &[&shown, "", "Experts can read, change and run things here."], "Trust", "Not now", |app, yes| {
            app.call("trust.answer", json!({"trusted": yes}), |app, result| {
                if let Err(error) = result {
                    app.fail(&error);
                }
                app.after_open();
            });
            if !yes {
                app.say("Working in the Scratchpad");
            }
        });
    }

    pub fn refresh_files(&mut self) {
        self.tree_asked = Some(Instant::now());
        self.call("project.tree", json!({"depth": 6, "limit": 4000}), |app, result| {
            if let Ok(tree) = result {
                app.files = list(&tree, "entries").iter().filter(|e| !b(e, "dir")).map(|e| s(e, "path")).filter(|p| !p.is_empty()).collect();
            }
        });
    }

    pub fn set_theme(&mut self, choice: &str) {
        self.theme_choice = choice.to_string();
        if theme::choose(choice) {
            self.recolor();
        }
    }

    /// Everything that was kept is in the colors of before.
    fn recolor(&mut self) {
        crate::highlight::forget();
        self.feed.clear();
        self.edit_drawn = None;
    }

    // --- sending --------------------------------------------------------------

    /// Whatever was typed: a command, a shell line, or a prompt.
    pub fn send(&mut self) {
        let shown = self.input.text.trim().to_string();
        let text = self.input.expanded().trim().to_string();
        if text.is_empty() && self.attached.is_empty() {
            return;
        }
        if self.input.remember(&shown) {
            self.remember("cli_history", json!(self.input.kept()));
        }
        self.input.clear();
        self.menu_at = 0;
        self.feed.scroll = 0;
        // What was said was about the one before.
        self.note = None;

        if let Some(rest) = text.strip_prefix('/') {
            if commands::run(self, rest) {
                return;
            }
        }
        if let Some(line) = text.strip_prefix('!') {
            let line = line.trim();
            if !line.is_empty() {
                self.shell(line.to_string());
            }
            return;
        }
        if self.state.busy || self.outbox.is_some() {
            self.queue.push_back(text);
            self.say("Queued");
            return;
        }
        self.submit(text);
    }

    pub fn submit(&mut self, text: String) {
        let mut prompt = text;
        let mut expert = String::new();
        // A slash and a name for this prompt wins over the choice in the box.
        if let Some(rest) = prompt.strip_prefix('/') {
            if let Some((name, tail)) = rest.split_once(char::is_whitespace) {
                if let Some(id) = self.state.expert_named(name) {
                    expert = id;
                    prompt = tail.trim().to_string();
                }
            }
        }
        if expert.is_empty() && self.testing.is_some() {
            expert = TEST_SEAT.to_string();
        }
        let route = self.route_target().unwrap_or_default();
        if expert.is_empty() {
            expert = route.clone();
        }
        let root = self.state.root();
        let base = if root.is_empty() { self.folder.clone() } else { PathBuf::from(root) };
        let named: Vec<PathBuf> = prompt
            .split_whitespace()
            .filter_map(|word| word.strip_prefix('@'))
            .map(|name| base.join(name.trim_end_matches([',', '.', ':', ';', ')', '?', '!'])))
            .filter(|path| *path != base && path.exists())
            .collect();
        // The box's choice goes too, slash or not: it is what stays loaded.
        attach::send(self, json!({"prompt": prompt, "expert": expert, "route": route}), named);
    }

    /// A new chat, in the folder this terminal is in. The engine's new chat
    /// has no folder until its first message, which is right for a window
    /// and wrong here.
    pub fn new_chat(&mut self) {
        let project = self.state.raw.get("project").cloned().unwrap_or(Value::Null);
        let keep = b(&project, "open") && !b(&project, "scratchpad");
        let root = s(&project, "root");
        self.call("session.new", json!({}), move |app, result| {
            if let Err(error) = result {
                return app.fail(&error);
            }
            if keep {
                app.act("project.open", json!({"path": root}));
            }
        });
    }

    /// Where prompts go: an expert with a model, or None for the delegator.
    /// One that has since lost its model, or its seat, sends them back to it.
    /// While a model is being tested, what is asked is asked of it.
    pub fn route_target(&self) -> Option<String> {
        let wanted = if self.testing.is_some() { TEST_SEAT } else { &self.route };
        self.state.seated().find(|e| !wanted.is_empty() && e.id == wanted).map(|e| e.id.clone())
    }

    /// Send every prompt to one expert from now on, or to the delegator. It
    /// is loaded now, not when the first prompt to it is sent, and the
    /// delegator goes, since nothing is routed meanwhile.
    pub fn choose_expert(&mut self, id: &str) {
        if let Some((_, name)) = &self.testing {
            let said = format!("Testing {name}. /endtest first");
            return self.fail(&said);
        }
        self.route = id.to_string();
        self.routed = true;
        self.remember("route", json!(id));
        let target = self.route_target().unwrap_or_default();
        self.act("route.pick", json!({"expert": target, "load": true}));
        if !id.is_empty() && target.is_empty() {
            let name = self.state.expert_name(id);
            return self.fail(&format!("{name} has no model. /experts"));
        }
        let name = if target.is_empty() { "The delegator".to_string() } else { self.state.expert_name(&target) };
        self.say(&format!("{name} answers from here"));
    }

    pub fn shell(&mut self, line: String) {
        let index = self.local.len();
        self.local.push(Local { after: self.state.turns.len(), command: line.clone(), began: Instant::now(), done: None });
        self.call("project.run", json!({"command": line, "timeout": 600}), move |app, result| {
            let action = match result {
                Ok(done) => Action { summary: text::clean(&s(&done, "summary")), body: text::clean(&s(&done, "output")), ..Default::default() },
                Err(error) => Action { summary: format!("could not run {line}: {error}"), ..Default::default() },
            };
            if let Some(entry) = app.local.get_mut(index) {
                entry.done = Some(action);
            }
        });
    }

    pub fn stop(&mut self) {
        // What was waiting its turn goes back in the box, not away.
        let waiting: Vec<String> = self.queue.drain(..).collect();
        if !waiting.is_empty() && self.input.text.is_empty() {
            self.input.set(&waiting.join("\n\n"));
        }
        self.act("cancel", json!({}));
        // Said at once: stopping a model mid-thought can take a moment.
        self.state.status = "stopping".into();
        self.say("Stopping");
    }

    // --- keys and the mouse ---------------------------------------------------

    fn on_term(&mut self, event: Event) {
        match event {
            Event::Key(key) if key.kind != KeyEventKind::Release => self.on_key(key),
            Event::Paste(text) => self.on_paste(&text),
            Event::Mouse(mouse) => self.on_mouse(mouse),
            _ => {}
        }
    }

    fn on_paste(&mut self, text: &str) {
        match &mut self.overlay {
            Some(Overlay::Typing(m)) => m.field.paste(text),
            Some(Overlay::Picker(m)) => m.typed(&text::one_line(text)),
            Some(Overlay::Read(m)) => m.view.paste(text),
            Some(_) => {}
            None => match &mut self.screen {
                Screen::Chat => {
                    let files = attach::dropped(text);
                    if files.is_empty() {
                        self.input.paste(text);
                        commands::after_typing(self);
                    }
                    for path in files {
                        attach::add(self, &path);
                    }
                }
                _ => screens::paste(self, text),
            },
        }
    }

    fn on_mouse(&mut self, mouse: MouseEvent) {
        let wheel = match mouse.kind {
            MouseEventKind::ScrollUp => -3,
            MouseEventKind::ScrollDown => 3,
            _ => 0,
        };
        if wheel != 0 {
            if self.overlay.is_some() {
                overlay::wheel(self, wheel);
            } else if matches!(self.screen, Screen::Chat) {
                self.feed.scroll_by(-wheel);
            } else {
                screens::wheel(self, mouse.column, wheel);
            }
            return;
        }
        match mouse.kind {
            MouseEventKind::Down(MouseButton::Left) => {
                self.selection = Some(Selection { from: (mouse.column, mouse.row), to: (mouse.column, mouse.row), done: false });
            }
            MouseEventKind::Drag(MouseButton::Left) => {
                if let Some(selection) = &mut self.selection {
                    selection.to = (mouse.column, mouse.row);
                }
            }
            MouseEventKind::Up(MouseButton::Left) => {
                let Some(selection) = &mut self.selection else { return };
                if selection.from != selection.to {
                    selection.done = true;
                    return;
                }
                self.selection = None;
                self.on_click(mouse.column, mouse.row);
            }
            _ => {}
        }
    }

    fn on_click(&mut self, x: u16, y: u16) {
        if self.overlay.is_some() {
            overlay::click(self, x, y);
        } else if matches!(self.screen, Screen::Chat) {
            let (words, top) = self.box_at;
            if words.contains((x, y).into()) {
                let cols = self.input_cols();
                self.input.click(cols, (y - words.y) as usize + top, (x - words.x) as usize);
            } else if !commands::click(self, y) {
                self.feed.click(y);
            }
        } else {
            screens::click(self, x, y);
        }
    }

    pub fn on_key(&mut self, key: KeyEvent) {
        self.selection = None;
        if self.overlay.is_some() {
            overlay::key(self, key);
            return;
        }
        match self.screen {
            Screen::Chat => self.chat_key(key),
            Screen::Settings(_) => settings::key(self, key),
            Screen::Models(_) => models::key(self, key),
            Screen::Page(_) => screens::key(self, key),
        }
    }

    fn input_cols(&self) -> usize {
        (self.feed.area.width as usize).saturating_sub(5).max(10)
    }

    /// An edit waiting on an answer takes the keys that answer it, while the
    /// box is empty: a y typed into a sentence is not a yes.
    fn answer_edit(&mut self, key: KeyEvent) -> bool {
        if self.state.pending_edit.is_none() || !self.input.text.is_empty() {
            return false;
        }
        let ctrl = key.modifiers.contains(KeyModifiers::CONTROL);
        match key.code {
            KeyCode::Char('o') if ctrl => crate::ui::read_edit(self),
            KeyCode::Char('y' | 'Y') | KeyCode::Enter if !ctrl => self.act("edit.approve", json!({"approved": true})),
            KeyCode::Char('n' | 'N') | KeyCode::Esc if !ctrl => self.act("edit.approve", json!({"approved": false})),
            KeyCode::Char('a' | 'A') if !ctrl => {
                self.configure(json!({"tools": {"auto_edits": true}}));
                self.act("edit.approve", json!({"approved": true}));
            }
            _ => return false,
        }
        true
    }

    fn chat_key(&mut self, key: KeyEvent) {
        let ctrl = key.modifiers.contains(KeyModifiers::CONTROL);
        let shift = key.modifiers.contains(KeyModifiers::SHIFT);
        let page = (self.feed.area.height as isize - 2).max(1);
        if self.answer_edit(key) {
            return;
        }

        match key.code {
            KeyCode::Char('c') if ctrl => {
                if !self.input.text.is_empty() {
                    self.input.clear();
                    self.menu_at = 0;
                } else if self.state.busy {
                    self.stop();
                } else if self.ctrl_c.is_some_and(|t| t.elapsed() < Duration::from_secs(2)) {
                    self.quitting = true;
                } else {
                    self.ctrl_c = Some(Instant::now());
                    self.say("ctrl+c again to quit");
                }
            }
            KeyCode::Char('d') if ctrl => {
                if self.input.text.is_empty() {
                    self.quitting = true;
                } else {
                    self.input.key(KeyEvent::new(KeyCode::Delete, KeyModifiers::NONE), self.input_cols());
                }
            }
            KeyCode::Char('o') if ctrl => self.open = !self.open,
            KeyCode::Char('l') if ctrl => self.feed.clear(),
            KeyCode::Char('g') if ctrl => self.external = Some(External::Prompt),
            KeyCode::Char('v') if ctrl => attach::paste_picture(self),
            KeyCode::Char('z') if ctrl => self.external = Some(External::Suspend),
            KeyCode::Esc => self.chat_esc(),
            KeyCode::BackTab => commands::toggle_auto(self),
            KeyCode::PageUp => self.feed.scroll_by(page),
            KeyCode::PageDown => self.feed.scroll_by(-page),
            KeyCode::Up if shift => self.feed.scroll_by(1),
            KeyCode::Down if shift => self.feed.scroll_by(-1),
            KeyCode::End if ctrl => self.feed.scroll = 0,
            KeyCode::Home if ctrl => self.feed.go_to_top(),
            KeyCode::Tab => commands::complete(self),
            KeyCode::Up | KeyCode::Down if commands::menu_open(self) => {
                // Around from one end to the other.
                let all = commands::menu(self).len().max(1);
                let by = if key.code == KeyCode::Up { all - 1 } else { 1 };
                self.menu_at = (self.menu_at.min(all - 1) + by) % all;
            }
            // The way to take back something attached: a backspace with
            // nothing before the caret to delete.
            KeyCode::Backspace if self.input.at == 0 && !self.attached.is_empty() => {
                self.attached.pop();
            }
            KeyCode::Enter if !shift && !key.modifiers.contains(KeyModifiers::ALT) => {
                if self.input.text[..self.input.at].ends_with('\\') {
                    let at = self.input.at;
                    self.input.text.replace_range(at - 1..at, "\n");
                } else if commands::menu_open(self) {
                    commands::run_chosen(self);
                } else {
                    self.send();
                }
            }
            _ => {
                let cols = self.input_cols();
                let before = self.input.text.len();
                self.input.key(key, cols);
                if self.input.text.len() != before {
                    self.menu_at = 0;
                    commands::after_typing(self);
                }
            }
        }
    }

    /// Esc goes back or stops, whichever there is to do first: the menu,
    /// having scrolled away, what is running, the words in the box.
    fn chat_esc(&mut self) {
        if commands::menu_open(self) {
            commands::shut_menu(self);
        } else if self.feed.scroll > 0 {
            self.feed.scroll = 0;
        } else if self.state.busy {
            self.stop();
        } else if !self.input.text.is_empty() {
            if self.esc.is_some_and(|t| t.elapsed() < Duration::from_millis(900)) {
                self.input.clear();
                self.esc = None;
            } else {
                self.esc = Some(Instant::now());
                self.say("esc again to clear");
            }
        }
    }

    /// Whether something said is on screen that goes away by itself.
    pub fn fading(&self) -> bool {
        self.note.is_some() || self.status_at.is_some_and(|at| at.elapsed() < Duration::from_secs(8))
    }

    /// Whether something on screen moves by itself.
    pub fn animating(&self) -> bool {
        self.state.busy
            || self.began.is_some()
            || self.outbox.is_some()
            || self.local.iter().any(|l| l.done.is_none())
            || self.first_push
            || doing::loading(&self.state).is_some()
            || self.state.raw.get("setup").is_some_and(|x| b(x, "running"))
            || self.state.bench.as_ref().is_some_and(|x| b(x, "running"))
            || list(&self.state.raw, "downloads").iter().any(models::is_going)
            || self.unsaved.is_some()
            || screens::waiting(self)
    }
}
