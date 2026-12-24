// SPDX-License-Identifier: MIT
//! Preview: the project's pages, each opened in the browser, or made into a
//! program of its own. A terminal cannot draw a page, so what the app shows
//! in a frame beside the chat is shown by what does.

use crate::app::{App, Screen};
use crate::chrome;
use crate::list::List;
use crate::screens::{open_outside, project_root, Page};
use crate::state::{s, words};
use crate::text::{self, fit_left};
use crate::theme;
use ratatui::crossterm::event::{KeyCode, KeyEvent};
use ratatui::layout::Rect;
use ratatui::text::Span;
use ratatui::Frame;
use serde_json::json;

#[derive(Default)]
pub struct Preview {
    pages: Option<Vec<String>>,
    list: List,
    /// The one to be on, once the pages are known.
    wanted: String,
    working: String,
}

impl Preview {
    pub fn on(page: &str) -> Preview {
        Preview { wanted: page.to_string(), ..Default::default() }
    }
}

fn page(app: &mut App) -> Option<&mut Preview> {
    match &mut app.screen {
        Screen::Page(Page::Preview(x)) => Some(x),
        _ => None,
    }
}

pub fn entering(app: &mut App) {
    app.call("preview.candidates", json!({}), |app, result| {
        let Some(x) = page(app) else { return };
        match result {
            Ok(reply) => {
                let pages = words(&reply, "pages");
                if let Some(at) = pages.iter().position(|p| *p == x.wanted) {
                    x.list.at = at;
                }
                x.pages = Some(pages);
            }
            Err(error) => {
                x.pages = Some(Vec::new());
                app.fail(&error);
            }
        }
    });
}

pub fn waiting(x: &Preview) -> bool {
    !x.working.is_empty()
}

fn opened(app: &mut App, result: Result<(), String>) {
    match result {
        Ok(()) => app.say("Opened in your browser"),
        Err(error) => app.fail(&error),
    }
}

fn open_page(app: &mut App, name: &str) {
    let full = project_root(app).join(name);
    let result = open_outside(&full.to_string_lossy());
    opened(app, result);
}

/// A page made into a program that is opened like any other.
fn make(app: &mut App, name: String) {
    app.call("app.name", json!({"page": name}), move |app, result| {
        let got = result.unwrap_or_default();
        if got.get("can").is_some_and(|can| can == false) {
            return app.fail("No app runner. Reinstall Crucible to make apps");
        }
        let place = if cfg!(windows) { "It goes in the Start menu" } else if cfg!(target_os = "macos") { "It goes in Applications" } else { "It goes in your applications menu" };
        app.type_in("Make it an app", place, &s(&got, "name"), false, false, move |app, called| {
            let called = called.trim().to_string();
            if called.is_empty() {
                return;
            }
            if let Some(x) = page(app) {
                x.working = format!("Making {called}");
            }
            app.call("app.package", json!({"page": name, "name": called}), |app, result| {
                if let Some(x) = page(app) {
                    x.working.clear();
                }
                let made = match result {
                    Ok(made) => made,
                    Err(error) => return app.fail(&error),
                };
                let launch = s(&made, "launch");
                app.ask(&format!("{} is ready", s(&made, "name")), &[&text::capitalized(&s(&made, "where"))], "Open it", "Done", move |app, yes| {
                    if yes {
                        app.act("app.open", json!({"launch": launch}));
                    }
                });
            });
        });
        app.verb("make");
    });
}

pub fn key(app: &mut App, key: KeyEvent) {
    let Some(x) = page(app) else { return };
    let total = x.pages.as_ref().map_or(0, Vec::len);
    if x.list.key(key, total) {
        return;
    }
    let here = x.pages.as_ref().and_then(|p| p.get(x.list.at)).cloned();
    match (key.code, here) {
        (KeyCode::Esc | KeyCode::Char('q'), _) => app.back(),
        (KeyCode::Char('r' | 'R'), _) => entering(app),
        (KeyCode::Char('u'), _) => {
            app.type_in("Open an address", "http://localhost:3000", "http://localhost:", false, false, |app, url| {
                let url = url.trim().to_string();
                if !url.starts_with("http://") && !url.starts_with("https://") {
                    return app.fail("An address starts with http:// or https://");
                }
                let result = open_outside(&url);
                opened(app, result);
            });
            app.verb("open");
        }
        (KeyCode::Enter | KeyCode::Right, Some(name)) => open_page(app, &name),
        (KeyCode::Char('a'), Some(name)) => make(app, name),
        _ => {}
    }
}

pub fn wheel(x: &mut Preview, by: isize) {
    x.list.wheel(by);
}

pub fn click(app: &mut App, x: u16, y: u16) {
    let Some(me) = page(app) else { return };
    let Some(at) = me.list.hit(x, y) else { return };
    let again = me.list.at == at;
    me.list.at = at;
    if again {
        if let Some(name) = me.pages.as_ref().and_then(|p| p.get(at)).cloned() {
            open_page(app, &name);
        }
    }
}

pub fn draw(frame: &mut Frame, app: &mut App, area: Rect) {
    let home = app.state.project_display();
    let ms = app.born.elapsed().as_millis() as usize;
    let App { screen: Screen::Page(Page::Preview(x)), note, .. } = app else { return };
    let some = x.pages.as_ref().is_some_and(|p| !p.is_empty());
    let keys: &[chrome::Key] = if some {
        &[("enter", "open in your browser"), ("a", "make it an app"), ("u", "an address"), ("R", "refresh"), ("esc", "back")]
    } else {
        &[("u", "an address"), ("R", "refresh"), ("esc", "back")]
    };
    let mut body = chrome::page(frame, area, chrome::Page { title: "Preview", sub: "", right: vec![Span::styled(home, theme::dim())], keys, note });
    let Some(pages) = &x.pages else { return chrome::empty(frame, body, "Looking...") };
    if pages.is_empty() {
        return chrome::empty(frame, body, "No pages in the project yet");
    }
    if !x.working.is_empty() {
        let line = crate::doing::indicator(ms, "Working", &x.working, "", body.width as usize - 2);
        frame.buffer_mut().set_line(body.x + 1, body.y, &line, body.width - 1);
        body.y += 2;
        body.height = body.height.saturating_sub(2);
    }
    let room = (body.width as usize).saturating_sub(chrome::EDGE + 1);
    x.list.draw(frame.buffer_mut(), body, pages.len(), 1, true, |i, here| vec![vec![Span::styled(fit_left(&text::one_line(&pages[i]), room), chrome::name(here))]]);
}
