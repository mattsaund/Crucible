// SPDX-License-Identifier: MIT
//! /models: search Hugging Face, see what will run here, download it, and
//! give it to an expert. See ui/models.js.

use crate::app::{App, Screen};
use crate::chrome;
use crate::composer::Composer;
use crate::form::{Did, Form, Row};
use crate::list::{self, List};
use crate::markdown;
use crate::overlay::Item;
use crate::pages::{format_name, model_cannot};
use crate::settings::{self, Settings};
use crate::state::{b, list as items_of, n, s, words};
use crate::text::{self, bytes, clock, compact, count, fit, fit_middle, line_width, pad, pad_left};
use crate::theme;
use ratatui::crossterm::event::{KeyCode, KeyEvent, KeyModifiers};
use ratatui::layout::Rect;
use ratatui::style::Style;
use ratatui::text::{Line, Span};
use ratatui::Frame;
use serde_json::{json, Value};
use std::time::{Duration, Instant};

const SORTS: [(&str, &str); 4] = [("best", "Best match"), ("downloads", "Most downloads"), ("likes", "Most likes"), ("updated", "Recently updated")];
const TABS: [&str; 2] = ["Hugging Face", "On this machine"];
const HUB: usize = 0;

pub struct Models {
    tab: usize,
    query: Composer,
    /// Whether the keys are the search box's.
    typing: bool,
    /// When the search was last changed: it is asked once the typing stops.
    typed: Option<Instant>,
    format: String,
    sort: usize,
    results: Option<Vec<Value>>,
    next: String,
    loading: bool,
    /// Which search is the newest: an answer to an earlier one is not drawn.
    asked: u64,
    error: String,
    list: List,
    /// Whether the keys are the opened model's, and whether both are showing.
    in_view: bool,
    wide: bool,
    open: String,
    detail: Option<Value>,
    readme: Option<String>,
    /// The README, set for the room beside the list, and what that is.
    readme_rows: Option<Vec<Line<'static>>>,
    cols: usize,
    form: Form,
    /// The file to be on once the model it is of is known.
    wanted: String,
    local: List,
}

impl Models {
    pub fn new(query: &str) -> Models {
        Models {
            tab: HUB,
            query: Composer::with(query, false),
            typing: true,
            typed: None,
            format: if cfg!(all(target_os = "macos", target_arch = "aarch64")) { "mlx" } else { "gguf" }.into(),
            sort: 0,
            results: None,
            next: String::new(),
            loading: false,
            asked: 0,
            error: String::new(),
            list: List::default(),
            in_view: false,
            wide: false,
            open: String::new(),
            detail: None,
            readme: None,
            readme_rows: None,
            cols: 0,
            form: Form::default(),
            wanted: String::new(),
            local: List::default(),
        }
    }

    pub fn paste(&mut self, words: &str) {
        if self.tab == HUB && self.typing {
            self.query.insert(&text::one_line(words));
            self.typed = Some(Instant::now());
        }
    }

    fn options(&self) -> &[Value] {
        self.detail.as_ref().map_or(&[], |d| items_of(d, "options"))
    }
}

fn page(app: &mut App) -> Option<&mut Models> {
    match &mut app.screen {
        Screen::Models(m) => Some(m),
        _ => None,
    }
}

/// The screen, opened from another: searching for `query`, and on the model
/// `repo` with its option holding `file` chosen, when those are given.
pub fn show(app: &mut App, query: &str, repo: &str, file: &str) {
    let mut m = Models::new(query);
    if !repo.is_empty() || !query.is_empty() {
        m.format = "gguf".into();
    }
    m.typing = query.is_empty();
    app.go(Screen::Models(Box::new(m)));
    entering(app);
    if !repo.is_empty() {
        open(app, repo.to_string(), file);
    }
}

pub fn entering(app: &mut App) {
    app.fetch("models");
    app.fetch("market.formats");
    if page(app).is_some_and(|m| m.results.is_none()) {
        search(app);
    }
}

// --- asking the hub -----------------------------------------------------------------

/// Search from the top. What is there stays until the answer is.
fn search(app: &mut App) {
    let Some(m) = page(app) else { return };
    m.typed = None;
    m.loading = true;
    m.error.clear();
    m.asked += 1;
    let asked = m.asked;
    let params = json!({"query": m.query.text.trim(), "format": m.format, "sort": SORTS[m.sort].0});
    app.call("market.search", params, move |app, result| {
        let Some(m) = page(app).filter(|m| m.asked == asked) else { return };
        m.loading = false;
        m.list.at = 0;
        match result {
            Ok(reply) => {
                m.results = Some(items_of(&reply, "listings").to_vec());
                m.next = s(&reply, "next");
                more(app);   // a page can have nothing on it to run, and the next one something
            }
            Err(error) => {
                m.results = Some(Vec::new());
                m.next.clear();
                m.error = text::capitalized(&error);
            }
        }
    });
}

/// The page after, once the end of this one is near.
fn more(app: &mut App) {
    let Some(m) = page(app) else { return };
    let had = m.results.as_ref().map_or(0, Vec::len);
    if m.next.is_empty() || m.loading || m.list.at + 6 < had {
        return;
    }
    m.loading = true;
    let asked = m.asked;
    let params = json!({"next": m.next, "format": m.format, "sort": SORTS[m.sort].0});
    app.call("market.search", params, move |app, result| {
        let Some(m) = page(app).filter(|m| m.asked == asked) else { return };
        m.loading = false;
        match result {
            Ok(reply) => {
                m.results.get_or_insert_default().extend(items_of(&reply, "listings").iter().cloned());
                m.next = s(&reply, "next");
            }
            // Said, and not asked for again by every press of a key.
            Err(error) => {
                m.next.clear();
                app.fail(&error);
            }
        }
    });
}

/// A model, and its README beside it, with `file` chosen of its options when
/// it is one of them.
fn open(app: &mut App, id: String, file: &str) {
    let Some(m) = page(app) else { return };
    m.in_view = true;
    if m.open == id && m.detail.is_some() {
        return;
    }
    m.open = id.clone();
    m.detail = None;
    m.readme = None;
    m.readme_rows = None;
    m.form = Form::default();
    m.wanted = file.to_string();
    ask_detail(app, true);
    app.call("market.readme", json!({"id": id}), move |app, result| {
        if let Some(m) = page(app).filter(|m| m.open == id) {
            m.readme = Some(result.map(|r| tidy(&s(&r, "text"))).unwrap_or_default());
            m.readme_rows = None;
        }
    });
}

/// What the opened model comes in. `first` puts the keys on the one asked
/// for, or the one suggested, or the repository that was opened: an MLX
/// one's siblings are its other quantizations.
fn ask_detail(app: &mut App, first: bool) {
    let Some(m) = page(app) else { return };
    let id = m.open.clone();
    let params = json!({"id": id, "format": m.format});
    app.call("market.model", params, move |app, result| {
        let Some(m) = page(app).filter(|m| m.open == id) else { return };
        let detail = match result {
            Ok(detail) => detail,
            Err(error) => {
                if first {
                    m.open.clear();
                    m.in_view = false;
                    app.fail(&error);
                }
                return;
            }
        };
        if first {
            let options = items_of(&detail, "options");
            let asked = options.iter().find(|o| !m.wanted.is_empty() && words(o, "names").contains(&m.wanted));
            let chosen = asked.or_else(|| options.iter().find(|o| b(o, "recommended"))).or_else(|| options.iter().find(|o| s(o, "repo") == id));
            if let Some(o) = chosen {
                m.form.land_on(&format!("o:{}", s(o, "name")));
            }
        }
        m.detail = Some(detail);
    });
}

/// A search typed a moment ago, now that the typing has stopped.
pub fn tick(app: &mut App) {
    if page(app).is_some_and(|m| m.typed.is_some_and(|t| t.elapsed() > Duration::from_millis(350))) {
        search(app);
    }
}

pub fn waiting(m: &Models) -> bool {
    m.typed.is_some()
}

/// A download that has just finished is a model the rest of the program can
/// now choose: the list of them is read again, and the option says so.
pub fn on_push(app: &mut App) {
    let done: Vec<String> = downloads(app).iter().filter(|d| s(d, "state") == "done").map(|d| s(d, "id")).collect();
    let new = done.iter().any(|id| !app.downloaded.contains(id));
    app.downloaded = done;
    if new {
        app.fetch("models");
        if page(app).is_some_and(|m| m.detail.is_some()) {
            ask_detail(app, false);
        }
    }
}

// --- downloads ----------------------------------------------------------------------

fn downloads(app: &App) -> &[Value] {
    items_of(&app.state.raw, "downloads")
}

pub fn is_going(d: &Value) -> bool {
    ["running", "starting"].contains(&s(d, "state").as_str())
}

fn on_its_way<'a>(all: &'a [Value], option: &Value) -> Option<&'a Value> {
    all.iter().find(|d| is_going(d) && s(d, "repo") == s(option, "repo") && s(d, "option") == s(option, "name"))
}

fn name_of(d: &Value) -> String {
    let repo = s(d, "repo");
    text::one_line(&format!("{} {}", repo.rsplit('/').next().unwrap_or(&repo), s(d, "option")))
}

/// How far one is, in words.
fn progress(d: &Value) -> (f64, String, Style) {
    let (total, done, rate) = (n(d, "total"), n(d, "done"), n(d, "rate"));
    let share = if total > 0.0 { (done / total).min(1.0) } else { 0.0 };
    let (said, style) = match s(d, "state").as_str() {
        "starting" => ("Starting".to_string(), theme::dim()),
        "running" => {
            let mut said = format!("{} of {}", bytes(done), bytes(total));
            if rate > 0.0 {
                said.push_str(&format!(", {}/s", bytes(rate)));
                if total > done {
                    said.push_str(&format!(", {} left", clock(((total - done) / rate) as u64)));
                }
            }
            (said, theme::dim())
        }
        "done" => ("Downloaded".into(), theme::good()),
        "canceled" => ("Canceled".into(), theme::dim()),
        _ => {
            let error = text::one_line(&s(d, "error"));
            (if error.is_empty() { "Failed".into() } else { text::capitalized(&error) }, theme::bad())
        }
    };
    (share, said, style)
}

/// Stop one that is going, or put away the word of one that is over.
fn end_download(app: &mut App) {
    let all = downloads(app).to_vec();
    let end = |app: &mut App, d: &Value| {
        let method = if is_going(d) { "market.cancel" } else { "market.dismiss" };
        app.act(method, json!({"id": s(d, "id")}));
    };
    match all.as_slice() {
        [] => {}
        [one] => end(app, one),
        _ => {
            let items = all.iter().map(|d| Item::new(&name_of(d), &s(d, "id")).hint(if is_going(d) { "cancel" } else { "clear" })).collect();
            app.pick("Downloads", items, move |app, item| {
                if let Some(d) = all.iter().find(|d| s(d, "id") == item.value) {
                    end(app, d);
                }
            });
        }
    }
}

/// Enter, on a line of an opened model.
fn chosen(app: &mut App, id: &str) {
    if let Some(name) = id.strip_prefix("o:") {
        take(app, name);
    } else if id == "@runtimes" {
        app.go(Screen::Settings(Box::new(Settings::open("runtimes"))));
        settings::entering(app);
    }
}

/// What Enter does to an option: fetch it, stop fetching it, or give it to
/// an expert once it is here.
fn take(app: &mut App, name: &str) {
    let Some(m) = page(app) else { return };
    let Some(detail) = &m.detail else { return };
    let (gated, format) = (b(detail, "gated"), s(detail, "format"));
    let Some(option) = m.options().iter().find(|o| s(o, "name") == name).cloned() else { return };
    if b(&option, "here") {
        let file = here_name(app, &option);
        return give(app, file);
    }
    if let Some(going) = on_its_way(downloads(app), &option) {
        let id = s(going, "id");
        return app.act("market.cancel", json!({"id": id}));
    }
    if gated {
        return app.fail("Gated. Accept its license on Hugging Face first");
    }
    app.act("market.download", json!({"repo": s(&option, "repo"), "option": name, "format": format}));
}

fn local(app: &App) -> &[Value] {
    app.data.get("models").map_or(&[], |m| items_of(m, "models"))
}

/// What a downloaded option is called in the models folder, which is what a
/// seat is given.
fn here_name(app: &App, option: &Value) -> String {
    let folder = s(option, "folder");
    if !folder.is_empty() {
        return folder;
    }
    let names = words(option, "names");
    let repo = s(option, "repo");
    let leaf = |file: &Value| s(file, "name").rsplit('/').next().unwrap_or_default().to_string();
    let files = local(app);
    let by_name = files.iter().find(|f| names.contains(&leaf(f)));
    let by_repo = || files.iter().find(|f| !repo.is_empty() && s(f, "name").contains(&repo));
    by_name.or_else(by_repo).map(|f| s(f, "name")).or_else(|| names.first().cloned()).unwrap_or_default()
}

fn give(app: &mut App, name: String) {
    let here = local(app).iter().find(|m| s(m, "name") == name);
    let format = here.map(|m| s(m, "format")).unwrap_or_default();
    let why = here.map(|m| model_cannot(app, m)).unwrap_or_default();
    if !why.is_empty() {
        return app.fail(&why);
    }
    // The delegator runs in Crucible itself, or on MLX.
    let routes = matches!(format.as_str(), "" | "gguf" | "mlx");
    let mut items = if routes { vec![Item::new("Delegator", "@delegator").hint("Picks the expert")] } else { Vec::new() };
    items.extend(app.state.experts.iter().map(|e| Item::new(&e.name, &e.id).hint(e.model_name()).on(e.model == name)));
    app.pick("Give it to", items, move |app, item| {
        if item.value == "@delegator" {
            app.configure(json!({"router": {"model": name}}));
            return app.say("The delegator has it");
        }
        let label = item.label.clone();
        app.call("expert.set", json!({"id": item.value, "model": name, "provider": ""}), move |app, result| {
            match result {
                Ok(_) => app.say(&format!("{label} has it")),
                Err(error) => app.fail(&error),
            }
            app.reload_config();
        });
    });
}

// --- keys -------------------------------------------------------------------------

/// What the models are kept as: each format has runtimes of its own, and
/// says what it still takes to run its models here.
fn pick_format(app: &mut App) {
    let Some(on) = page(app).map(|m| m.format.clone()) else { return };
    let all = app.data.get("market.formats").map_or(&[][..], |f| items_of(f, "formats"));
    let items = all.iter().map(|f| Item::new(&s(f, "name"), &s(f, "id")).hint(&s(f, "lacks")).on(s(f, "id") == on)).collect();
    app.pick("Format", items, |app, item| {
        let Some(m) = page(app).filter(|m| m.format != item.value) else { return };
        m.format = item.value.clone();
        m.open.clear();
        m.detail = None;
        m.in_view = false;
        m.results = None;
        search(app);
    });
}

fn pick_sort(app: &mut App) {
    let Some(m) = page(app) else { return };
    let on = m.sort;
    let items = SORTS.iter().enumerate().map(|(i, (id, name))| Item::new(name, id).on(i == on)).collect();
    app.pick("Sort by", items, |app, item| {
        let Some(m) = page(app) else { return };
        m.sort = SORTS.iter().position(|(id, _)| *id == item.value).unwrap_or(0);
        search(app);
    });
}

pub fn key(app: &mut App, key: KeyEvent) {
    let ctrl = key.modifiers.contains(KeyModifiers::CONTROL);
    let rows = detail_rows(app);
    let files = local(app).len();
    let Some(m) = page(app) else { return };
    match key.code {
        KeyCode::Char('c') if ctrl => return app.back_to_chat(),
        KeyCode::Tab | KeyCode::BackTab => {
            m.tab = (m.tab + 1) % TABS.len();
            return;
        }
        KeyCode::Char('f') if ctrl => return pick_format(app),
        KeyCode::Char('s') if ctrl => return pick_sort(app),
        KeyCode::Char('x') if ctrl => return end_download(app),
        _ => {}
    }

    if m.tab != HUB {
        if m.local.key(key, files) || ctrl {
            return;
        }
        match key.code {
            KeyCode::Esc | KeyCode::Char('q') => app.back(),
            KeyCode::Enter => {
                let at = m.local.at;
                if let Some(name) = local(app).get(at).map(|f| s(f, "name")) {
                    give(app, name);
                }
            }
            KeyCode::Char('x') | KeyCode::Delete => end_download(app),
            KeyCode::Char('R') => app.fetch("models"),
            // What is searched is Hugging Face, from here as well.
            KeyCode::Char('/') => {
                m.tab = HUB;
                m.typing = true;
            }
            _ => {}
        }
        return;
    }

    if m.typing {
        match key.code {
            KeyCode::Esc => {
                // The words first, then the screen.
                if m.query.text.is_empty() {
                    return app.back();
                }
                m.query.clear();
                m.typed = Some(Instant::now());
            }
            KeyCode::Enter | KeyCode::Down => {
                m.typing = false;
                if m.typed.is_some() {
                    search(app);
                }
            }
            _ => {
                let before = m.query.text.clone();
                // Pressed to search, by somebody who is in the search already.
                if before.is_empty() && key.code == KeyCode::Char('/') {
                    return;
                }
                m.query.key(key, 10_000);
                if m.query.text != before {
                    m.typed = Some(Instant::now());
                }
            }
        }
        return;
    }

    if m.in_view {
        match m.form.key(&rows, key) {
            Did::Act => {
                let id = rows[m.form.at].id.clone();
                chosen(app, &id);
            }
            Did::Nothing => match key.code {
                KeyCode::Esc | KeyCode::Left | KeyCode::Char('q' | 'h') => m.in_view = false,
                KeyCode::Char('/') => {
                    m.in_view = false;
                    m.typing = true;
                }
                KeyCode::Char('x') | KeyCode::Delete if !ctrl => end_download(app),
                KeyCode::Char('o') if !ctrl => {
                    let page = format!("https://huggingface.co/{}", m.open);
                    if let Err(error) = crate::screens::open_outside(&page) {
                        app.fail(&error);
                    }
                }
                _ => {}
            },
            _ => {}
        }
        return;
    }

    let total = m.results.as_ref().map_or(0, Vec::len);
    // Up from the first is the search over it.
    if key.code == KeyCode::Up && m.list.at == 0 {
        m.typing = true;
        return;
    }
    if m.list.key(key, total) {
        return more(app);
    }
    match key.code {
        _ if ctrl => {}
        KeyCode::Esc | KeyCode::Char('q') => app.back(),
        KeyCode::Char('/') => m.typing = true,
        KeyCode::Char('f') => pick_format(app),
        KeyCode::Char('s') => pick_sort(app),
        KeyCode::Char('x') | KeyCode::Delete => end_download(app),
        KeyCode::Enter | KeyCode::Right | KeyCode::Char('l') => {
            let id = m.results.iter().flatten().nth(m.list.at).map(|r| s(r, "id"));
            if let Some(id) = id {
                open(app, id, "");
            }
        }
        _ => {}
    }
}

pub fn wheel(app: &mut App, column: u16, by: isize) {
    let Some(m) = page(app) else { return };
    if m.tab != HUB {
        return m.local.wheel(by);
    }
    // Whichever the mouse is over, whoever has the keys.
    let over = if m.wide { m.form.is_over(column) } else { m.in_view };
    if over {
        m.form.wheel(by);
    } else {
        m.list.wheel(by);
        more(app);
    }
}

pub fn click(app: &mut App, x: u16, y: u16) {
    let rows = detail_rows(app);
    let cols = app.feed.area.width as usize;
    let Some(m) = page(app) else { return };
    if let Some(i) = chrome::tab_hit(&TABS, cols, x, y) {
        m.tab = i;
        return;
    }
    if m.tab != HUB {
        let Some(i) = m.local.hit(x, y) else { return };
        let again = m.local.at == i;
        m.local.at = i;
        if again {
            if let Some(name) = local(app).get(i).map(|f| s(f, "name")) {
                give(app, name);
            }
        }
        return;
    }
    if m.wide || !m.in_view {
        if let Some(i) = m.list.hit(x, y) {
            m.typing = false;
            m.list.at = i;
            let id = m.results.iter().flatten().nth(i).map(|r| s(r, "id")).unwrap_or_default();
            return open(app, id, "");
        }
    }
    if m.wide || m.in_view {
        if let Did::Act = m.form.click(&rows, x, y) {
            m.in_view = true;
            m.typing = false;
            let id = rows[m.form.at].id.clone();
            chosen(app, &id);
        }
    }
}

// --- drawing ----------------------------------------------------------------------

/// "27B", "600M", "2.4T".
pub fn params_label(billions: f64) -> String {
    let short = |x: f64| format!("{x:.1}").trim_end_matches(".0").to_string();
    if billions <= 0.0 {
        String::new()
    } else if billions < 0.0005 {
        format!("{:.0}K", billions * 1e6)
    } else if billions < 0.9995 {
        // Under a billion by more than rounding: 999,885,952 weights are "1B".
        format!("{:.0}M", billions * 1000.0)
    } else if billions >= 1000.0 {
        format!("{}T", short(billions / 1000.0))
    } else if billions >= 10.0 {
        format!("{billions:.0}B")
    } else {
        format!("{}B", short(billions))
    }
}

/// Whether a model of that size runs here, in the app's words.
pub fn fit_word(fit: &str) -> (&'static str, Style) {
    match fit {
        "gpu" => ("Fits on GPU", theme::good()),
        "partial" => ("Partial offload", theme::lit()),
        "cpu" => ("CPU only", theme::lit()),
        "mac" => ("Mac only", theme::bad()),
        "none" => ("Not here", theme::bad()),
        _ => ("Too large", theme::bad()),
    }
}

/// How many days after 1970 the date is that an ISO time starts with.
fn day_of(iso: &str) -> Option<i64> {
    let mut parts = iso.get(..10)?.split('-').map(|x| x.parse::<i64>().ok());
    let (year, month, day) = (parts.next()??, parts.next()??, parts.next()??);
    // Years that begin in March, so that the odd day is at the end of one.
    let year = if month <= 2 { year - 1 } else { year };
    let of_year = (153 * ((month + 9) % 12) + 2) / 5 + day - 1;
    let era = year.div_euclid(400);
    let of_era = year.rem_euclid(400);
    Some(era * 146_097 + of_era * 365 + of_era / 4 - of_era / 100 + of_year - 719_468)
}

/// "today", "3 days ago", "2 months ago".
fn updated_ago(iso: &str, today: i64) -> String {
    let Some(days) = day_of(iso).map(|d| (today - d).max(0) as usize) else { return String::new() };
    match days {
        0 => "today".into(),
        1..60 => format!("{} ago", count(days, "day")),
        60..730 => format!("{} ago", count(days / 30, "month")),
        _ => format!("{} ago", count(days / 365, "year")),
    }
}

fn today() -> i64 {
    (text::now() / 86400.0) as i64
}

fn abilities(row: &Value) -> Vec<&'static str> {
    [("vision", "vision"), ("tools", "tools"), ("reasoning", "reasoning")].iter().filter(|(key, _)| b(row, key)).map(|(_, said)| *said).collect()
}

fn joined(parts: &[String], between: &str) -> String {
    parts.iter().filter(|x| !x.is_empty()).cloned().collect::<Vec<_>>().join(between)
}

/// The opened model: what it is, what it comes in, and its README.
fn detail_rows(app: &App) -> Vec<Row> {
    let Screen::Models(m) = &app.screen else { return Vec::new() };
    if m.open.is_empty() {
        return Vec::new();
    }
    let cols = m.cols.saturating_sub(chrome::EDGE + 1).max(12);
    let wide = cols >= 60;
    let set = |spans: Vec<Span<'static>>| Row::lines(text::wrap(&spans, cols, &[], &[]));
    let mut rows = vec![set(vec![Span::styled(m.open.clone(), theme::bold(theme::text()))])];
    let Some(d) = &m.detail else {
        rows.push(Row::note("Reading..."));
        return rows;
    };
    let updated = updated_ago(&s(d, "updated"), today());
    let base = s(d, "base_model");
    let known = [
        format!("↓ {}", compact(n(d, "downloads"))),
        format!("♥ {}", compact(n(d, "likes"))),
        if updated.is_empty() { updated } else { format!("updated {updated}") },
        if base.is_empty() { base } else { format!("from {base}") },
    ];
    rows.push(set(vec![Span::styled(joined(&known, "   "), theme::dim())]));
    let context = n(d, "context");
    let facts = [
        ("PARAMS", params_label(n(d, "params_b"))),
        ("ARCH", s(d, "architecture")),
        ("CONTEXT", if context >= 1000.0 { format!("{:.0}K", context / 1000.0) } else if context > 0.0 { format!("{context:.0}") } else { String::new() }),
        ("LICENSE", s(d, "license")),
        ("CAN", abilities(d).join(", ")),
    ];
    let mut spans = Vec::new();
    for (name, value) in facts.iter().filter(|(_, v)| !v.is_empty()) {
        spans.push(Span::styled(format!("{name} "), theme::faint()));
        spans.push(Span::styled(format!("{}   ", text::one_line(value)), theme::text()));
    }
    rows.push(set(spans));
    if b(d, "gated") {
        rows.push(Row::bad("Gated. Accept its license on Hugging Face first."));
    }

    rows.push(Row::head("DOWNLOAD"));
    let options = m.options();
    if options.is_empty() {
        rows.push(Row::note(&format!("Nothing to download as {}", format_name(&m.format))));
    }
    let names = options.iter().map(|o| text::width(&s(o, "name"))).max().unwrap_or(0).clamp(6, cols.saturating_sub(28).max(6));
    for o in options {
        let going = on_its_way(downloads(app), o);
        let (word, style) = fit_word(&s(o, "fit"));
        let state = if b(o, "here") { ("here", theme::good()) } else if going.is_some() { ("downloading", theme::lit()) } else { ("", theme::dim()) };
        let mut spans = vec![Span::styled(pad(&s(o, "name"), names), theme::text()), Span::styled(if b(o, "recommended") { " ★ " } else { "   " }, theme::lit())];
        // Where there is not room for both, whether it is here says more
        // than whether it would run.
        if wide {
            spans.push(Span::styled(pad(word, 17), style));
            spans.push(Span::styled(pad(state.0, 13), state.1));
        } else {
            let (said, style) = if state.0.is_empty() { (word, style) } else { state };
            spans.push(Span::styled(pad(said, 16), style));
        }
        spans.push(Span::styled(pad_left(&bytes(n(o, "bytes")), 9), theme::dim()));
        let enter = if b(o, "here") { "give it to an expert" } else if going.is_some() { "cancel" } else { "download" };
        rows.push(Row::line(&format!("o:{}", s(o, "name")), spans, "").enter(enter));
        if let Some(d) = going {
            let (share, said, _) = progress(d);
            rows.push(Row::bar(share, &format!("{}{said}", chrome::percent(share))));
        }
    }
    // A model can be downloaded before what runs it. Which of them need what,
    // when it is not the same for all.
    let mut needs: Vec<(String, Vec<String>)> = Vec::new();
    for o in options.iter().filter(|o| !s(o, "lacks").is_empty()) {
        let why = s(o, "lacks");
        match needs.iter_mut().find(|(w, _)| *w == why) {
            Some((_, whose)) => whose.push(s(o, "name")),
            None => needs.push((why, vec![s(o, "name")])),
        }
    }
    for (why, whose) in &needs {
        rows.push(Row::note(&if whose.len() == options.len() { why.clone() } else { format!("{}: {why}", whose.join(", ")) }));
    }
    if options.iter().any(|o| b(o, "installable")) {
        rows.push(Row::button("@runtimes", "Runtimes", ""));
    }

    rows.push(Row::head("README"));
    match &m.readme {
        None => rows.push(Row::note("Reading...")),
        Some(text) if text.is_empty() => rows.push(Row::note("None")),
        Some(_) => rows.push(Row::lines(m.readme_rows.clone().unwrap_or_default())),
    }
    rows
}

/// The downloads, each on a line: what it is, how far, how fast.
fn strip(frame: &mut Frame, all: &[Value], area: Rect) {
    let cols = area.width as usize;
    let names = all.iter().map(|d| text::width(&name_of(d))).max().unwrap_or(0).clamp(12, (cols * 2 / 5).max(12));
    let cells = if cols >= 90 { 16 } else { 8 };
    for (i, d) in all.iter().enumerate().take(area.height as usize) {
        let (share, said, style) = progress(d);
        let mut spans = vec![Span::raw(" ".repeat(chrome::EDGE)), Span::styled(pad(&fit_middle(&name_of(d), names), names), theme::text()), Span::raw("  ")];
        if is_going(d) {
            spans.extend(chrome::bar(share, cells));
            spans.push(Span::styled(format!(" {}", chrome::percent(share)), theme::lit()));
        }
        spans.push(Span::styled(said, style));
        frame.buffer_mut().set_line(area.x, area.y + i as u16, &Line::from(text::fit_spans(spans, cols)), area.width);
    }
}

pub fn draw(frame: &mut Frame, app: &mut App, area: Rect) {
    if let Some(m) = page(app) {
        let cols = list::beside(area, area.width * 2 / 5) as usize;
        if m.cols != cols || m.readme_rows.is_none() {
            m.cols = cols;
            m.readme_rows = m.readme.as_ref().map(|source| markdown::render(source, cols.saturating_sub(chrome::EDGE + 1)));
        }
    }
    let all = downloads(app).to_vec();
    let going = all.iter().any(is_going);
    let rows = detail_rows(app);
    let files: Vec<(String, f64, String, String)> = local(app)
        .iter()
        .map(|f| {
            let name = s(f, "name");
            let whose: Vec<&str> = app.state.experts.iter().filter(|e| e.model == name && e.provider.is_empty()).map(|e| e.name.as_str()).collect();
            (name, n(f, "bytes"), format_name(&s(f, "format")), whose.join(", "))
        })
        .collect();
    let folder = app.data.get("models").map(|x| s(x, "display")).unwrap_or_default();
    let known = app.data.contains_key("models");
    let caret_free = app.overlay.is_none();
    let App { screen: Screen::Models(m), note, .. } = app else { return };
    let cols = area.width as usize;

    let ending = if all.is_empty() { None } else { Some(("x", if going { "cancel" } else { "clear" })) };
    let mut keys: Vec<chrome::Key> = if m.tab != HUB {
        if files.is_empty() { Vec::new() } else { vec![("enter", "give it to an expert")] }
    } else if m.typing {
        vec![("down", "results"), ("ctrl+f", "format"), ("ctrl+s", "sort")]
    } else if m.in_view {
        m.form.keys(&rows, &[("o", "open its page"), ("/", "search")])
    } else {
        vec![("enter", "open"), ("/", "search"), ("f", "format"), ("s", "sort")]
    };
    if !m.typing || m.tab != HUB {
        keys.extend(ending);
    }
    keys.extend([("tab", TABS[1 - m.tab]), ("esc", if m.typing && m.tab == HUB && !m.query.text.is_empty() { "clear" } else { "back" })]);
    let right = chrome::tabs(&TABS, m.tab);
    let mut body = chrome::page(frame, area, chrome::Page { title: "Models", sub: if m.tab == HUB { "" } else { &folder }, right, keys: &keys, note });

    // What is on its way, along the foot of either side.
    let tall = (all.len() as u16).min(if body.height >= 16 { 4 } else { 1 });
    if tall > 0 && body.height > tall + 4 {
        body.height -= tall + 1;
        strip(frame, &all, Rect { y: body.bottom() + 1, height: tall, ..body });
    }

    if m.tab != HUB {
        if files.is_empty() {
            return chrome::empty(frame, body, if known { "Nothing here yet" } else { "Reading..." });
        }
        let whose = cols >= 76;
        let kinds = files.iter().map(|f| text::width(&f.2)).max().unwrap_or(0).max(4) + 2;
        let names = cols.saturating_sub(chrome::EDGE + 1 + kinds + 11 + if whose { 24 } else { 0 });
        m.local.draw(frame.buffer_mut(), body, files.len(), 1, true, |i, here| {
            let (name, size, format, experts) = &files[i];
            let mut spans = vec![Span::styled(pad(&fit_middle(&text::one_line(name), names), names), chrome::name(here))];
            if whose {
                spans.push(Span::styled(format!("  {}", pad(experts, 22)), theme::flame()));
            }
            spans.push(Span::styled(pad_left(format, kinds), theme::faint()));
            spans.push(Span::styled(pad_left(&bytes(*size), 11), theme::dim()));
            vec![spans]
        });
        return;
    }

    // What is searched for, how, and whether it is being asked.
    let mut line = vec![Span::raw(" ".repeat(chrome::EDGE)), Span::styled("/ ", if m.typing { theme::flame() } else { theme::faint() })];
    let state = joined(&[if m.loading { "searching".into() } else { String::new() }, format_name(&m.format), SORTS[m.sort].1.to_string()], "   ");
    let from = line_width(&line);
    let room = cols.saturating_sub(from + state.len() + 3).max(8);
    let (_, caret) = m.query.caret(10_000);
    let skip = caret.saturating_sub(room - 1);
    if m.query.text.is_empty() {
        line.push(Span::styled("Search Hugging Face", theme::faint()));
    } else {
        let shown: String = {
            // The end of a long one, where the caret is.
            let mut x = 0;
            text::pieces(&m.query.text).filter(|(_, w)| { x += w; x > skip }).map(|(g, _)| g).collect()
        };
        line.push(Span::styled(fit(&shown, room), theme::text()));
    }
    let free = cols.saturating_sub(line_width(&line) + state.len() + 1);
    line.push(Span::raw(" ".repeat(free)));
    line.push(Span::styled(state, theme::dim()));
    frame.buffer_mut().set_line(body.x, body.y, &Line::from(text::fit_spans(line, cols)), body.width);
    if m.typing && caret_free {
        frame.set_cursor_position((body.x + ((from + caret - skip) as u16).min(body.width - 1), body.y));
    }
    body.y += 2;
    body.height = body.height.saturating_sub(2);

    m.wide = list::has_both(body);
    let (left, right) = list::split(frame, body, area.width * 2 / 5, m.in_view);
    let opened = m.open.clone();
    if let Some(left) = left {
        let results = m.results.as_deref().unwrap_or_default();
        if results.is_empty() {
            let said = if !m.error.is_empty() { m.error.as_str() } else if m.results.is_none() { "Searching..." } else { "Nothing found" };
            chrome::empty(frame, left, said);
        }
        let today = today();
        let room = (left.width as usize).saturating_sub(chrome::EDGE + 1);
        m.list.draw(frame.buffer_mut(), left, results.len(), 2, !m.in_view && !m.typing, |i, here| {
            let r = &results[i];
            let caps = abilities(r).join(", ");
            let name = text::one_line(&s(r, "name"));
            let mut first = vec![Span::styled(name.clone(), if here || s(r, "id") == opened { theme::bold(theme::text()) } else { theme::text() })];
            if !caps.is_empty() && text::width(&name) + caps.len() + 2 <= room {
                first.push(Span::styled(format!("  {caps}"), theme::faint()));
            }
            let when = updated_ago(&s(r, "updated"), today);
            let known = [
                text::one_line(&s(r, "author")),
                params_label(n(r, "params_b")),
                format!("↓ {}", compact(n(r, "downloads"))),
                format!("♥ {}", compact(n(r, "likes"))),
            ];
            let known = joined(&known, "   ");
            let mut second = vec![Span::styled(known.clone(), theme::dim())];
            if text::width(&known) + when.len() + 2 <= room {
                second.push(Span::raw(" ".repeat(room - text::width(&known) - when.len())));
                second.push(Span::styled(when, theme::faint()));
            }
            vec![first, second]
        });
    }
    if let Some(right) = right {
        if m.open.is_empty() {
            let some = m.results.as_ref().is_some_and(|found| !found.is_empty());
            return chrome::empty(frame, right, if some { "Enter opens one" } else { "" });
        }
        m.form.draw(frame.buffer_mut(), right, &rows);
    }
}

// --- a README -----------------------------------------------------------------------

/// The tags that are laid out over lines of their own, whose end may be
/// further down.
const BLOCKS: [&str; 15] = ["img", "picture", "source", "video", "a", "p", "div", "span", "center", "h1", "h2", "h3", "h4", "h5", "h6"];

/// Where in `line` a tag begins that does not end on it.
fn left_open(line: &str) -> Option<usize> {
    let at = line.rfind('<')?;
    let after = &line[at + 1..];
    let name: String = after.chars().take_while(char::is_ascii_alphanumeric).collect::<String>().to_lowercase();
    (!after.contains('>') && BLOCKS.contains(&name.as_str())).then_some(at)
}

/// Without its HTML: a tag is gone, a line break is a space, and an address
/// between those marks is only the address.
fn untagged(line: &str) -> String {
    let mut out = String::with_capacity(line.len());
    let mut rest = line;
    while let Some(at) = rest.find('<') {
        out.push_str(&rest[..at]);
        let after = &rest[at + 1..];
        let named = after.strip_prefix('/').unwrap_or(after).starts_with(|c: char| c.is_ascii_alphabetic());
        match after.find('>') {
            Some(end) if named => {
                let tag = &after[..end];
                if tag.contains("://") && !tag.contains(' ') {
                    out.push_str(tag);
                } else if tag.to_lowercase().trim_end_matches(['/', ' ']) == "br" {
                    out.push(' ');
                }
                rest = &after[end + 1..];
            }
            _ => {
                out.push('<');
                rest = after;
            }
        }
    }
    out.push_str(rest);
    out
}

/// Markdown's links as their words, and its pictures as nothing.
fn unlinked(line: &str) -> String {
    // A line this long is data, and nobody's sentence.
    if line.len() > 4000 {
        return line.to_string();
    }
    let mut out = String::with_capacity(line.len());
    let mut rest = line;
    while let Some(at) = rest.find('[') {
        let mut deep = 0;
        let close = rest[at..].char_indices().find_map(|(i, c)| {
            deep += match c { '[' => 1, ']' => -1, _ => 0 };
            (deep == 0).then_some(at + i)
        });
        let link = close.and_then(|close| {
            let target = rest[close + 1..].strip_prefix('(')?;
            Some((close, close + 2 + target.find(')')? + 1))
        });
        match link {
            Some((close, after)) => {
                let picture = rest[..at].ends_with('!');
                out.push_str(&rest[..at - usize::from(picture)]);
                if !picture {
                    out.push_str(&unlinked(&rest[at + 1..close]));
                }
                rest = &rest[after..];
            }
            None => {
                out.push_str(&rest[..=at]);
                rest = &rest[at + 1..];
            }
        }
    }
    out.push_str(rest);
    out
}

/// "> [!NOTE]" heads a callout on GitHub. Here it is the word.
fn callout(line: &str) -> Option<String> {
    let quoted = line.strip_prefix('>')?;
    let kind = quoted.trim().strip_prefix("[!")?.strip_suffix(']')?;
    let known = ["NOTE", "TIP", "IMPORTANT", "WARNING", "CAUTION"].contains(&kind.to_uppercase().as_str());
    known.then(|| format!("> **{}**", text::capitalized(&kind.to_lowercase())))
}

fn is_item(line: &str) -> bool {
    let line = line.trim_start();
    let after = line.strip_prefix(['-', '*', '+']).or_else(|| {
        let digits = line.trim_start_matches(|c: char| c.is_ascii_digit());
        if digits.len() < line.len() { digits.strip_prefix(['.', ')']) } else { None }
    });
    after.is_some_and(|x| x.starts_with(' '))
}

/// A model card as something to read: no front matter, no pictures and no
/// HTML. Links are their words, and code is left as it is.
fn tidy(source: &str) -> String {
    let mut whole = String::with_capacity(source.len());
    let source = source.replace("\r\n", "\n").replace('\r', "\n");
    let mut rest = source.trim_start_matches('\u{feff}');
    while let Some((before, after)) = rest.split_once("<!--") {
        let Some((_, after)) = after.split_once("-->") else { break };
        whole.push_str(before);
        rest = after;
    }
    whole.push_str(rest);
    let mut lines: Vec<&str> = whole.trim_start().lines().collect();
    if lines.first().is_some_and(|l| l.trim_end() == "---") {
        if let Some(end) = lines.iter().skip(1).position(|l| l.trim_end() == "---") {
            lines.drain(..end + 2);
        }
    }

    let mut out = String::with_capacity(whole.len());
    let mut fenced = false;
    // Lines left of a tag that began above and has not closed: one card gives
    // an <img> its attributes on lines of their own.
    let mut in_tag = 0;
    let mut blank = true;
    for line in lines {
        let mut line = line.to_string();
        if in_tag > 0 && !fenced {
            match line.find('>') {
                None => {
                    in_tag -= 1;
                    continue;
                }
                Some(end) => line = line[end + 1..].to_string(),
            }
            in_tag = 0;
        }
        let fence = line.trim_start().starts_with("```") || line.trim_start().starts_with("~~~");
        fenced ^= fence;
        if !fence && !fenced {
            if let Some(at) = left_open(&line) {
                line.truncate(at);
                in_tag = 20;
            }
            // Indented by the HTML it sat in, not to say anything. A nested
            // list item keeps its place.
            let start = if is_item(&line) { line.as_str() } else { line.trim_start() };
            line = callout(start).unwrap_or_else(|| unlinked(&untagged(start)).replace("&nbsp;", " "));
            if line.trim().is_empty() {
                if blank {
                    continue;
                }
                line.clear();
            }
        }
        blank = line.is_empty();
        out.push_str(&line);
        out.push('\n');
        if out.len() > 60_000 {
            break;
        }
    }
    if fenced {
        out.push_str("```\n");
    }
    out.trim().to_string()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::overlay::Overlay;
    use crate::pretend;
    use ratatui::crossterm::event::KeyModifiers;

    /// The Models page in a window, as it is once everything is answered.
    fn at_models() -> App {
        let mut app = pretend::app();
        crate::commands::run(&mut app, "models");
        see(&mut app);
        app
    }

    fn see(app: &mut App) {
        pretend::settle(app);
        let mut screen = ratatui::Terminal::new(ratatui::backend::TestBackend::new(110, 40)).unwrap();
        screen.draw(|frame| crate::ui::draw(frame, app)).unwrap();
    }

    fn press(app: &mut App, code: KeyCode) {
        app.handle(crate::engine::Msg::Term(ratatui::crossterm::event::Event::Key(KeyEvent::new(code, KeyModifiers::NONE))));
        see(app);
    }

    fn menu(app: &App) -> Vec<(String, String)> {
        let Some(Overlay::Picker(p)) = &app.overlay else { panic!("no menu is open") };
        p.items.iter().map(|x| (x.label.clone(), x.hint.clone())).collect()
    }

    #[test]
    fn a_format_is_chosen_from_the_ones_there_are_each_with_what_it_lacks() {
        let mut app = at_models();
        page(&mut app).unwrap().format = "gguf".into();
        page(&mut app).unwrap().typing = false;
        press(&mut app, KeyCode::Char('f'));
        let row = |name: &str, hint: &str| (name.to_string(), hint.to_string());
        assert_eq!(
            menu(&app),
            vec![row("GGUF", ""), row("MLX", "Apple silicon only"), row("Safetensors", "Needs a runtime"), row("EXL3", "Needs gcc or clang"), row("LiteRT", "Needs LiteRT-LM"), row("OpenVINO", "Needs OpenVINO")]
        );
        // The chosen one is searched for at once.
        app.handle(crate::engine::Msg::Term(ratatui::crossterm::event::Event::Key(KeyEvent::new(KeyCode::Down, KeyModifiers::NONE))));
        app.handle(crate::engine::Msg::Term(ratatui::crossterm::event::Event::Key(KeyEvent::new(KeyCode::Down, KeyModifiers::NONE))));
        app.handle(crate::engine::Msg::Term(ratatui::crossterm::event::Event::Key(KeyEvent::new(KeyCode::Enter, KeyModifiers::NONE))));
        assert_eq!(page(&mut app).unwrap().format, "safetensors");
        let search = app.engine.asked.iter().find(|(_, method, _)| method == "market.search").unwrap();
        assert_eq!(s(&search.2, "format"), "safetensors");
        // And its next page is asked for in it too.
        let m = page(&mut app).unwrap();
        m.loading = false;
        m.next = "the-page-after".into();
        m.results = Some(Vec::new());
        more(&mut app);
        let after = app.engine.asked.iter().find(|(_, _, params)| s(params, "next") == "the-page-after").unwrap();
        assert_eq!(s(&after.2, "format"), "safetensors");
    }

    #[test]
    fn a_model_that_lacks_its_runtime_says_so_and_leads_to_the_runtimes() {
        let mut app = at_models();
        page(&mut app).unwrap().typing = false;
        press(&mut app, KeyCode::Enter);
        let rows = detail_rows(&app);
        // One of its three needs something, so it is said of that one.
        assert!(rows.iter().any(|r| r.label.contains("AWQ: Needs vLLM, SGLang or LMDeploy")), "{:?}", rows.iter().map(|r| &r.label).collect::<Vec<_>>());
        assert!(rows.iter().any(|r| r.id == "@runtimes"));
        chosen(&mut app, "@runtimes");
        assert!(matches!(app.screen, Screen::Settings(_)));
        assert!(app.engine.asked.iter().any(|(_, method, _)| method == "runners.list"), "{:?}", app.engine.asked);
    }

    #[test]
    fn a_model_kept_as_a_folder_is_given_by_its_folder_and_only_where_something_runs_it() {
        let mut app = at_models();
        let folder = json!({"name": "AWQ", "repo": "someone/x-AWQ", "folder": "someone/x-AWQ", "names": ["model.safetensors"]});
        assert_eq!(here_name(&app, &folder), "someone/x-AWQ");
        let row = json!({"name": "someone/x-AWQ", "format": "safetensors", "bytes": 5});
        app.data.insert("models".into(), json!({"models": [row], "cannot": {"safetensors": "Needs a runtime for Safetensors"}}));
        give(&mut app, "someone/x-AWQ".into());
        assert!(app.overlay.is_none());
        assert_eq!(app.note.as_ref().unwrap().0, "Needs a runtime for Safetensors");
        app.data.insert("models".into(), json!({"models": [row], "cannot": {}}));
        give(&mut app, "someone/x-AWQ".into());
        // Not to the delegator, which runs in Crucible itself.
        assert!(!menu(&app).iter().any(|(name, _)| name == "Delegator"));
        assert_eq!(menu(&app).len(), app.state.experts.len());
    }

    #[test]
    fn a_card_is_read_without_its_pictures_and_its_html() {
        let card = "---\nlicense: mit\ntags:\n- a\n---\n<div align=\"center\">\n  <img src=\"x\"\n    width=\"10\"\n    alt=\"y\"/>\n</div>\n\n# Name <a href=\"z\">link</a>\n[![badge](b.svg)](c) See [the *paper*](https://x.y/z) and <https://a.b>.<br>\n\n\n\n> [!NOTE]\n> Mind it.\n\n   indented by HTML\n  - a nested item\n<!-- hidden\nacross lines -->\n```\n<b>kept</b> [as](is)\n```\n";
        let said = tidy(card);
        assert_eq!(
            said,
            "# Name link\n See the *paper* and https://a.b. \n\n> **Note**\n> Mind it.\n\nindented by HTML\n  - a nested item\n\n```\n<b>kept</b> [as](is)\n```"
        );
    }

    #[test]
    fn a_card_that_is_nothing_but_marks_does_no_harm() {
        for odd in ["", "---", "---\n", "<", "[", "![", "[](", "<img", "<!--", "[[[[", "``` \n<b>", "&nbsp;", "\u{feff}---\nx: y\n---\n"] {
            tidy(odd);
        }
        assert_eq!(tidy("\u{feff}---\nx: y\n---\nwords"), "words");
        assert_eq!(tidy("a < b and c > d"), "a < b and c > d");
        assert_eq!(tidy("[not a link] (x)"), "[not a link] (x)");
        assert!(tidy(&"word ".repeat(100_000)).len() < 600_000);
    }

    #[test]
    fn a_date_is_said_as_how_long_ago_it_was() {
        assert_eq!(day_of("1970-01-01T00:00:00Z"), Some(0));
        assert_eq!(day_of("2000-03-01"), Some(11_017));
        assert_eq!(day_of("2024-02-29T10:00:00.000Z"), Some(19_782));
        assert_eq!(day_of("yesterday, at noon"), None);
        let today = day_of("2026-12-22").unwrap();
        for (iso, said) in [("2026-12-22", "today"), ("2026-12-21", "1 day ago"), ("2026-11-01", "51 days ago"), ("2026-10-01", "2 months ago"), ("2024-12-01", "2 years ago"), ("2027-01-01", "today"), ("", "")] {
            assert_eq!(updated_ago(iso, today), said, "{iso}");
        }
    }

    #[test]
    fn parameters_are_said_as_the_app_says_them() {
        for (n, said) in [(0.0, ""), (0.35, "350M"), (0.999_885_952, "1B"), (1.2, "1.2B"), (7.0, "7B"), (27.4, "27B"), (1000.0, "1T"), (2400.0, "2.4T")] {
            assert_eq!(params_label(n), said);
        }
    }
}
