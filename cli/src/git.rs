// SPDX-License-Identifier: MIT
//! Git: what has changed and what it was, the commits so far, what CI made
//! of them, and shipping it. See sourcePane in ui/panes.js.

use crate::app::{App, Screen};
use crate::chrome;
use crate::list::{self, List};
use crate::screens::{open_outside, Page};
use crate::state::{b, list as items_of, n, s};
use crate::text::{self, count, fit, fit_left, width};
use crate::theme::{self, p};
use crate::view::{self, View};
use ratatui::crossterm::event::{KeyCode, KeyEvent, KeyModifiers};
use ratatui::layout::Rect;
use ratatui::text::{Line, Span};
use ratatui::Frame;
use serde_json::{json, Value};

const TABS: [&str; 3] = ["Changes", "History", "CI"];
const CHANGES: usize = 0;
const HISTORY: usize = 1;
const CI: usize = 2;

/// How long a package command may take, as in the app.
const PACKAGE_SECONDS: u64 = 1800;

#[derive(Default)]
pub struct Git {
    status: Option<Value>,
    log: Option<Vec<Value>>,
    ci: Option<Value>,
    tab: usize,
    lists: [List; 3],
    /// What is beside the list, the one that was last asked for, and whether
    /// that is still on its way.
    beside: Option<Wanted>,
    asked: Option<Wanted>,
    said: String,
    pub view: View,
    drawn: usize,
    /// How wide what is beside the list is.
    beside_cols: usize,
    in_view: bool,
    /// What git is doing, while it is.
    working: String,
    actions: usize,
    /// Whether the list and what is beside it are both showing, and the
    /// column that is between them.
    wide: bool,
    divide: u16,
}

#[derive(Clone, Debug, PartialEq)]
enum Wanted {
    Diff(String),
    Commit(String),
}

fn page(app: &mut App) -> Option<&mut Git> {
    match &mut app.screen {
        Screen::Page(Page::Git(x)) => Some(x),
        _ => None,
    }
}

impl Git {
    fn changes(&self) -> &[Value] {
        self.status.as_ref().map_or(&[], |v| items_of(v, "changes"))
    }

    fn runs(&self) -> &[Value] {
        self.ci.as_ref().map_or(&[], |v| items_of(v, "runs"))
    }

    fn total(&self) -> usize {
        match self.tab {
            CHANGES => self.changes().len(),
            HISTORY => self.log.as_ref().map_or(0, Vec::len),
            _ => self.runs().len(),
        }
    }

    fn is(&self, what: &str) -> bool {
        self.status.as_ref().is_some_and(|v| b(v, what))
    }

    fn remote(&self) -> String {
        self.status.as_ref().map(|v| s(v, "remote")).unwrap_or_default()
    }

    /// What belongs beside the row that is chosen.
    fn wanted(&self) -> Option<Wanted> {
        let at = self.lists[self.tab].at;
        match self.tab {
            CHANGES => self.changes().get(at).map(|c| Wanted::Diff(s(c, "path"))),
            HISTORY => self.log.as_ref()?.get(at).map(|c| Wanted::Commit(s(c, "hash"))),
            _ => None,
        }
    }
}

pub fn entering(app: &mut App) {
    load(app, true);
}

/// What git says of the project. CI is asked of GitHub, which takes its time:
/// only as this opens and when it is asked for, not after everything done.
fn load(app: &mut App, with_ci: bool) {
    app.call("git.status", json!({}), move |app, result| {
        let Some(x) = page(app) else { return };
        let status = match result {
            Ok(status) => status,
            Err(error) => {
                x.status = Some(json!({"git": true, "error": error}));
                return;
            }
        };
        let repo = b(&status, "repo");
        let on_github = repo && b(&status, "gh") && s(&status, "remote").contains("github.com");
        x.status = Some(status);
        // The same file can have changed again.
        x.beside = None;
        if repo {
            app.call("git.log", json!({"limit": 100}), |app, result| {
                if let (Some(x), Ok(got)) = (page(app), result) {
                    x.log = Some(items_of(&got, "commits").to_vec());
                    follow(app);
                }
            });
        }
        if on_github && with_ci {
            app.call("git.ci", json!({}), |app, result| {
                if let (Some(x), Ok(got)) = (page(app), result) {
                    x.ci = Some(got);
                }
            });
        }
        follow(app);
    });
}

/// Read what belongs beside the row chosen, one at a time: going down a long
/// list asks for the ones stopped on, not for every one passed.
fn follow(app: &mut App) {
    let Some(x) = page(app) else { return };
    let Some(wanted) = x.wanted() else { return };
    if x.asked.is_some() || x.beside.as_ref() == Some(&wanted) {
        return;
    }
    x.asked = Some(wanted.clone());
    let (method, params) = match &wanted {
        Wanted::Diff(path) => ("git.diff", json!({"path": path})),
        // Names as they are written, and the list of files as wide as it is
        // going to be drawn.
        Wanted::Commit(hash) => {
            let cols = if x.beside_cols > 0 { x.beside_cols } else { 80 };
            ("git.run", json!({"args": format!("-c core.quotepath=false show --stat={cols} --patch {hash}")}))
        }
    };
    app.call(method, params, move |app, result| {
        let Some(x) = page(app) else { return };
        x.asked = None;
        x.said = match result {
            Ok(got) => {
                let said = if s(&got, "diff").is_empty() { s(&got, "output") } else { s(&got, "diff") };
                if said.trim().is_empty() { "No difference to show".to_string() } else { said }
            }
            Err(error) => text::capitalized(&error),
        };
        x.view = View::default();
        x.drawn = 0;
        x.beside = Some(wanted);
        follow(app);
    });
}

/// A git action: said while it runs and once it is done, and the status read
/// again after.
fn act(app: &mut App, doing: &str, done: &'static str, method: &str, params: Value) {
    if app.state.busy {
        return app.fail("Not while something is running");
    }
    let Some(x) = page(app) else { return };
    if !x.working.is_empty() {
        return;
    }
    x.working = doing.to_string();
    app.call(method, params, move |app, result| {
        if let Some(x) = page(app) {
            x.working.clear();
        }
        match result {
            Ok(reply) => {
                let said = [s(&reply, "summary"), s(&reply, "url")].into_iter().find(|x| !x.is_empty());
                app.say(&match said {
                    Some(more) if done.is_empty() => text::capitalized(&more),
                    Some(more) => format!("{done}: {more}"),
                    None => done.to_string(),
                });
            }
            Err(error) => app.fail(&error),
        }
        load(app, false);
    });
}

fn read_output(app: &mut App, title: &str, said: &str) {
    let said = said.to_string();
    app.read(title, move |cols| view::words(&said, cols));
}

fn commit(app: &mut App) {
    let Some(x) = page(app) else { return };
    let changed = x.changes().len();
    if changed == 0 {
        return app.fail("Nothing changed since the last commit");
    }
    app.type_in(&format!("Commit {}", count(changed, "file")), "The message", "", false, false, |app, message| {
        if !message.trim().is_empty() {
            act(app, "Committing", "", "git.commit", json!({"message": message.trim()}));
        }
    });
    app.verb("commit");
}

/// Push where there is somewhere to push to, and otherwise make one.
fn push(app: &mut App) {
    let Some(x) = page(app) else { return };
    if !x.remote().is_empty() {
        let ahead = x.status.as_ref().map_or(0.0, |v| n(v, "ahead")) as usize;
        let what = if ahead > 0 { count(ahead, "commit") } else { "Your commits".to_string() };
        let body = format!("{what} to {}", x.remote());
        return app.ask("Push?", &[&body], "Push", "Not now", |app, yes| {
            if yes {
                act(app, "Pushing", "Pushed", "git.push", json!({}));
            }
        });
    }
    if !x.is("gh") {
        return app.fail("Publishing needs gh, GitHub's command line");
    }
    let name = app.state.raw.get("project").map(|x| s(x, "name")).unwrap_or_default();
    app.type_in("Publish to GitHub", "Private, under your account", &name, false, false, |app, name| {
        if !name.trim().is_empty() {
            act(app, "Publishing", "Published", "git.publish", json!({"name": name.trim(), "private": true}));
        }
    });
    app.verb("publish");
}

fn release(app: &mut App) {
    let Some(x) = page(app) else { return };
    if !x.is("gh") {
        return app.fail("A release needs gh, GitHub's command line");
    }
    app.type_in("Release: tag", "v1.0.0", "", false, false, |app, tag| {
        let tag = tag.trim().to_string();
        if tag.is_empty() {
            return;
        }
        app.type_in(&format!("Release {tag}: notes"), "", "", false, true, move |app, notes| {
            act(app, "Releasing", "Released", "git.release", json!({"tag": tag, "notes": notes.trim()}));
        });
        app.verb("release");
    });
    app.verb("next");
}

/// The command that packages it, whatever that is here, and what it said.
fn package(app: &mut App) {
    if app.state.busy {
        return app.fail("Not while something is running");
    }
    let was = app.data.get("ship").and_then(Value::as_str).unwrap_or("").to_string();
    app.type_in("Package it with", "npm run build, cargo build --release", &was, false, false, |app, command| {
        let command = command.trim().to_string();
        if command.is_empty() {
            return;
        }
        app.data.insert("ship".into(), json!(command));
        if let Some(x) = page(app) {
            x.working = format!("Running {command}");
        }
        app.call("project.run", json!({"command": command, "timeout": PACKAGE_SECONDS}), |app, result| {
            if let Some(x) = page(app) {
                x.working.clear();
            }
            match result {
                Ok(done) => read_output(app, "Package", &format!("{}\n\n{}", text::capitalized(&s(&done, "summary")), s(&done, "output"))),
                Err(error) => app.fail(&error),
            }
            load(app, false);
        });
    });
    app.verb("run");
}

fn command(app: &mut App) {
    if app.state.busy {
        return app.fail("Not while something is running");
    }
    app.type_in("git", "log --oneline -5, branch, stash", "", false, false, |app, args| {
        let args = args.trim().to_string();
        if args.is_empty() {
            return;
        }
        if let Some(x) = page(app) {
            x.working = format!("Running git {args}");
        }
        app.call("git.run", json!({"args": args}), move |app, result| {
            if let Some(x) = page(app) {
                x.working.clear();
            }
            match result {
                Ok(got) => {
                    let tail = if b(&got, "ok") { String::new() } else { format!("\n(exit status {})", n(&got, "status") as i64) };
                    read_output(app, "git", &format!("$ git {args}\n{}{tail}", s(&got, "output")));
                }
                Err(error) => app.fail(&error),
            }
            load(app, false);
        });
    });
    app.verb("run");
}

/// Something a prompt did can have changed what git says.
pub fn on_push(app: &mut App) {
    let done = app.state.turns.last().map_or(0, |t| t.actions.len());
    let Some(x) = page(app) else { return };
    let grew = done > x.actions && x.status.is_some();
    x.actions = done;
    if grew {
        load(app, false);
    }
}

pub fn waiting(x: &Git) -> bool {
    !x.working.is_empty()
}

pub fn key(app: &mut App, key: KeyEvent) {
    let ctrl = key.modifiers.contains(KeyModifiers::CONTROL);
    let Some(x) = page(app) else { return };
    if x.in_view {
        if x.view.key(key) {
            return;
        }
        match key.code {
            KeyCode::Esc | KeyCode::Left | KeyCode::Char('h' | 'q') | KeyCode::Tab => x.in_view = false,
            _ => {}
        }
        return;
    }
    let total = x.total();
    let tab = x.tab;
    if x.lists[tab].key(key, total) {
        return follow(app);
    }
    let repo = x.is("repo");
    let remote = !x.remote().is_empty();
    match key.code {
        KeyCode::Esc | KeyCode::Char('q') => app.back(),
        KeyCode::Tab | KeyCode::BackTab if repo => {
            x.tab = (tab + if key.code == KeyCode::Tab { 1 } else { TABS.len() - 1 }) % TABS.len();
            follow(app);
        }
        KeyCode::Enter | KeyCode::Right | KeyCode::Char('l') => {
            if tab != CI {
                x.in_view = total > 0;
                return;
            }
            let Some(url) = x.runs().get(x.lists[CI].at).map(|r| s(r, "url")).filter(|u| u.starts_with("https://")) else { return };
            match open_outside(&url) {
                Ok(()) => app.say("Opened in your browser"),
                Err(error) => app.fail(&error),
            }
        }
        KeyCode::Char('r' | 'R') if !ctrl => load(app, true),
        KeyCode::Char('i') if x.is("git") && !repo => act(app, "Starting a repository", "Started", "git.init", json!({})),
        KeyCode::Char('c') if repo && !ctrl => commit(app),
        KeyCode::Char('p') if repo && !ctrl => push(app),
        KeyCode::Char('u') if remote && !ctrl => act(app, "Pulling", "Pulled", "git.pull", json!({})),
        KeyCode::Char('b') if repo && !ctrl => package(app),
        KeyCode::Char('t') if repo && !ctrl => release(app),
        KeyCode::Char(':') if repo => command(app),
        _ => {}
    }
}

/// The side the mouse is over, when both are showing.
pub fn wheel(x: &mut Git, column: u16, by: isize) {
    let over = if x.wide && x.tab != CI { column > x.divide } else { x.in_view };
    if over { x.view.wheel(by) } else { x.lists[x.tab].wheel(by) }
}

pub fn click(app: &mut App, x: u16, y: u16) {
    let cols = app.feed.area.width as usize;
    let Some(me) = page(app) else { return };
    if let Some(i) = chrome::tab_hit(&TABS, cols, x, y).filter(|_| me.is("repo")) {
        me.in_view = false;
        me.tab = i;
        return follow(app);
    }
    let tab = me.tab;
    if me.in_view && !me.wide {
        return;
    }
    if let Some(i) = me.lists[tab].hit(x, y) {
        me.in_view = false;
        me.lists[tab].at = i;
        follow(app);
    } else if me.wide {
        me.in_view = tab != CI && me.total() > 0;
    }
}

/// A CI run as it stands: a mark, a word, and the word's color.
fn run_mark(run: &Value) -> (String, ratatui::style::Style) {
    if s(run, "status") != "completed" {
        return ("◐ running".into(), theme::lit());
    }
    match s(run, "conclusion").as_str() {
        "success" => ("✓ passed".into(), theme::good()),
        "skipped" => ("- skipped".into(), theme::dim()),
        "" => ("✗ failed".into(), theme::bad()),
        "failure" => ("✗ failed".into(), theme::bad()),
        other => (format!("✗ {}", other.replace('_', " ")), theme::bad()),
    }
}

pub fn draw(frame: &mut Frame, app: &mut App, area: Rect) {
    let ms = app.born.elapsed().as_millis() as usize;
    let home = app.state.project_display();
    let App { screen: Screen::Page(Page::Git(x)), note, .. } = app else { return };
    let repo = x.is("repo");
    let mut keys: Vec<chrome::Key> = Vec::new();
    if x.in_view {
        keys.extend([("arrows", "scroll"), ("/", "find")]);
    } else if repo {
        if x.total() > 0 {
            keys.push(("enter", if x.tab == CI { "open on GitHub" } else { "read" }));
        }
        if !x.changes().is_empty() {
            keys.push(("c", "commit"));
        }
        if !x.remote().is_empty() {
            keys.extend([("p", "push"), ("u", "pull")]);
        } else if x.is("gh") {
            keys.push(("p", "publish"));
        }
        keys.extend([("tab", "next"), ("b", "package")]);
        if x.is("gh") {
            keys.push(("t", "release"));
        }
        keys.extend([(":", "git"), ("R", "refresh")]);
    } else if x.is("git") && x.status.is_some() {
        keys.push(("i", "start a repository"));
    }
    keys.push(("esc", "back"));
    let right = if repo { chrome::tabs(&TABS, x.tab) } else { vec![Span::styled(home, theme::dim())] };
    let mut body = chrome::page(frame, area, chrome::Page { title: "Git", sub: "", right, keys: &keys, note });
    let cols = body.width as usize;
    let Some(status) = &x.status else { return chrome::empty(frame, body, "Reading...") };
    let error = s(status, "error");
    if !repo {
        let said = if !b(status, "git") { "git is not installed".to_string() } else if !error.is_empty() { text::capitalized(&error) } else { "Not a repository yet".to_string() };
        return chrome::empty(frame, body, &said);
    }

    // --- the branch, and where it goes ------------------------------------------
    let branch = s(status, "branch");
    let mut head = vec![Span::raw(" ".repeat(chrome::EDGE)), Span::styled(if branch.is_empty() { "(no branch)".to_string() } else { branch }, theme::bold(theme::text()))];
    for (of, word) in [("ahead", "ahead"), ("behind", "behind")] {
        let by = n(status, of) as usize;
        if by > 0 {
            head.push(Span::styled(format!("   {by} {word}"), theme::lit()));
        }
    }
    let remote = s(status, "remote");
    let remote = if remote.is_empty() { "no remote".to_string() } else { remote };
    let room = cols.saturating_sub(text::line_width(&head) + 5);
    head.push(Span::styled(format!("   {}", fit_left(&remote, room)), theme::dim()));
    frame.buffer_mut().set_line(body.x, body.y, &Line::from(text::fit_spans(head, cols)), body.width);
    if !x.working.is_empty() {
        let line = crate::doing::indicator(ms, "Working", &x.working, "", cols.saturating_sub(2));
        frame.buffer_mut().set_line(body.x + 1, body.y + 1, &line, body.width - 1);
    }
    body.y += 2;
    body.height = body.height.saturating_sub(2);

    if x.in_view {
        if let Some(line) = x.view.finding(area.width as usize) {
            frame.buffer_mut().set_line(area.x, body.bottom().min(area.bottom() - 1), &line, area.width);
        }
    }

    // --- the list -----------------------------------------------------------------
    x.wide = list::has_both(body);
    // The runs have nothing beside them to give the room up for.
    let (left, right) = if x.tab == CI { (Some(body), None) } else { list::split(frame, body, body.width * 2 / 5, x.in_view) };
    if let Some(left) = left {
        let total = x.total();
        if total == 0 {
            let said = match x.tab {
                CHANGES => "Nothing changed since the last commit",
                HISTORY if x.log.is_none() => "Reading...",
                HISTORY => "No commits yet",
                _ if !b(status, "gh") => "CI needs gh, GitHub's command line",
                _ if !remote.contains("github.com") => "The project is not on GitHub",
                _ if x.ci.is_none() => "Asking GitHub...",
                _ => "No runs yet",
            };
            let why = x.ci.as_ref().filter(|_| x.tab == CI).map(|c| s(c, "why")).unwrap_or_default();
            chrome::empty(frame, left, if why.is_empty() { said } else { &why });
        }
        x.divide = left.right();
        let Git { lists, status, log, ci, tab, in_view, .. } = &mut **x;
        let empty = Value::Null;
        let changes = items_of(status.as_ref().unwrap_or(&empty), "changes");
        let commits = log.as_deref().unwrap_or(&[]);
        let runs = items_of(ci.as_ref().unwrap_or(&empty), "runs");
        let wide = left.width as usize;
        let words = runs.iter().map(|r| width(&run_mark(r).0)).max().unwrap_or(0);
        lists[*tab].draw(frame.buffer_mut(), left, total, 1, !*in_view, |i, here| match *tab {
            CHANGES => {
                let code = s(&changes[i], "status");
                let style = match code.trim().chars().next() {
                    Some('A' | '?') => theme::fg(p().add),
                    Some('D' | 'U') => theme::fg(p().del),
                    _ => theme::lit(),
                };
                vec![vec![Span::styled(text::pad(code.trim(), 3), style), Span::styled(fit_left(&text::one_line(&s(&changes[i], "path")), wide.saturating_sub(chrome::EDGE + 5)), chrome::name(here))]]
            }
            HISTORY => {
                let c = &commits[i];
                vec![vec![
                    Span::styled(format!("{}  ", s(c, "hash")), theme::lit()),
                    Span::styled(text::one_line(&s(c, "subject")), chrome::name(here)),
                    Span::styled(format!("  {}, {}", text::one_line(&s(c, "author")), s(c, "when")), theme::faint()),
                ]]
            }
            _ => {
                let r = &runs[i];
                let (mark, style) = run_mark(r);
                vec![vec![
                    Span::styled(text::pad(&mark, words + 2), style),
                    Span::styled(text::one_line(&s(r, "name")), chrome::name(here)),
                    Span::styled(format!("  {}", [s(r, "displayTitle"), s(r, "headBranch"), s(r, "event")].iter().filter(|x| !x.is_empty()).map(|x| text::one_line(x)).collect::<Vec<_>>().join(", ")), theme::faint()),
                ]]
            }
        });
    }

    // --- what the one chosen is -----------------------------------------------------
    let Some(right) = right else { return };
    x.beside_cols = right.width as usize;
    if x.beside.is_none() {
        if x.total() > 0 {
            frame.buffer_mut().set_string(right.x, right.y, fit("Reading...", right.width as usize), theme::faint());
        }
        return;
    }
    if x.beside.as_ref().map(std::mem::discriminant) != x.wanted().as_ref().map(std::mem::discriminant) {
        // The other tab's, until this one's own is here.
        return;
    }
    if x.drawn != right.width as usize {
        x.drawn = right.width as usize;
        x.view.set(view::diff(&x.said, right.width as usize));
    }
    x.view.draw(frame.buffer_mut(), right);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn what_is_beside_the_list_is_what_the_row_is() {
        let mut git = Git {
            status: Some(json!({"repo": true, "changes": [{"path": "a.rs", "status": "M"}, {"path": "b.rs", "status": "??"}]})),
            log: Some(vec![json!({"hash": "abc1234"})]),
            ..Default::default()
        };
        git.lists[CHANGES].at = 1;
        assert_eq!(git.wanted(), Some(Wanted::Diff("b.rs".into())));
        git.tab = HISTORY;
        assert_eq!(git.wanted(), Some(Wanted::Commit("abc1234".into())));
        git.tab = CI;
        assert_eq!((git.wanted(), git.total()), (None, 0));
        assert_eq!(Git::default().wanted(), None);
    }

    #[test]
    fn a_run_says_how_it_went() {
        let of = |status: &str, end: &str| run_mark(&json!({"status": status, "conclusion": end})).0;
        assert_eq!(of("in_progress", ""), "◐ running");
        assert_eq!(of("completed", "success"), "✓ passed");
        assert_eq!(of("completed", "timed_out"), "✗ timed out");
        assert_eq!(of("completed", "failure"), "✗ failed");
    }
}
