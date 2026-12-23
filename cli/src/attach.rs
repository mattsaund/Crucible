// SPDX-License-Identifier: MIT
//! What goes with the next prompt: files, pictures, a folder.
//!
//! Each is a tile in the box, filled in as the engine says what it is, and
//! none of it is read here but pictures, which are made small enough to send
//! (see picture.rs) while the prompt is still being typed.

use crate::app::App;
use crate::picture::{self, Sent};
use crate::state::{list, n, s};
use crate::text::{self, bytes, count};
use crate::theme;
use base64::engine::general_purpose::STANDARD;
use base64::Engine as _;
use ratatui::text::{Line, Span};
use serde_json::{json, Value};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

#[derive(Default)]
pub struct Tile {
    id: u64,
    pub path: String,
    pub name: String,
    /// "PDF", "PNG", "FOLDER".
    pub label: String,
    /// How much there is of it: its size, or how many files.
    pub size: String,
    pub error: String,
    pub waiting: bool,
    image: Option<Sent>,
}

/// A prompt on its way, waiting on what goes with it.
pub struct Outbox {
    pub params: Value,
    pub tiles: Vec<Tile>,
}

fn new_tile(app: &mut App, path: &Path) -> Tile {
    app.tiles_made += 1;
    let path = path.to_string_lossy().to_string();
    let name = path.trim_end_matches(['/', '\\']).rsplit(['/', '\\']).next().unwrap_or(&path).to_string();
    Tile { id: app.tiles_made, name, path, waiting: true, ..Default::default() }
}

fn tile(app: &mut App, id: u64) -> Option<&mut Tile> {
    let sent = app.outbox.as_mut().map(|o| o.tiles.iter_mut()).into_iter().flatten();
    app.attached.iter_mut().chain(sent).find(|t| t.id == id)
}

/// Put `path` in the box.
pub fn add(app: &mut App, path: &Path) {
    let whole = path.to_string_lossy();
    if app.attached.iter().any(|t| t.path == whole) {
        return;
    }
    let tile = new_tile(app, path);
    let (id, path) = (tile.id, tile.path.clone());
    app.attached.push(tile);
    inspect(app, id, path);
}

/// Ask what it is, and read it now when it is a picture.
fn inspect(app: &mut App, id: u64, path: String) {
    app.call("attach.inspect", json!({"paths": [path]}), move |app, result| {
        let info = result.as_ref().ok().and_then(|r| list(r, "items").first().cloned());
        let kind = info.as_ref().map(|i| s(i, "kind")).unwrap_or_default();
        if kind == "missing" {
            let name = tile(app, id).map(|t| t.name.clone()).unwrap_or_default();
            app.fail(&format!("{name} is not there"));
            app.attached.retain(|t| t.id != id);
            if let Some(out) = &mut app.outbox {
                out.tiles.retain(|t| t.id != id);
            }
            return send_ready(app);
        }
        let Some(one) = tile(app, id) else { return };
        if let Some(info) = info {
            one.name = text::one_line(&s(&info, "name"));
            one.label = s(&info, "label");
            one.size = if kind == "folder" { count(n(&info, "files") as usize, "file") } else { bytes(n(&info, "bytes")) };
            one.error = s(&info, "error");
        }
        if kind != "image" {
            one.waiting = false;
            return send_ready(app);
        }
        let path = one.path.clone();
        app.call("attach.image", json!({"path": path}), move |app, result| {
            let image = match result {
                Ok(image) => image,
                Err(error) => return done(app, id, Err(error)),
            };
            // Shrinking a photograph takes a moment, and the box is being
            // typed in meanwhile.
            app.engine.away(move || {
                let made = picture::for_sending(&s(&image, "mime"), &s(&image, "data"));
                Box::new(move |app| done(app, id, made))
            });
        });
    });
}

fn done(app: &mut App, id: u64, made: Result<Sent, String>) {
    if let Some(one) = tile(app, id) {
        one.waiting = false;
        match made {
            Ok(image) => one.image = Some(image),
            Err(error) => one.error = error,
        }
    }
    send_ready(app);
}

/// Send `params` with what is in the box and the files at `named`, once each
/// of them has been read.
pub fn send(app: &mut App, params: Value, named: Vec<PathBuf>) {
    let mut tiles = std::mem::take(&mut app.attached);
    let mut fresh = Vec::new();
    for path in named {
        if tiles.iter().any(|t| Path::new(&t.path) == path) {
            continue;
        }
        let tile = new_tile(app, &path);
        fresh.push((tile.id, tile.path.clone()));
        tiles.push(tile);
    }
    app.outbox = Some(Outbox { params, tiles });
    for (id, path) in fresh {
        inspect(app, id, path);
    }
    send_ready(app);
}

fn send_ready(app: &mut App) {
    if app.outbox.as_ref().is_none_or(|o| o.tiles.iter().any(|t| t.waiting)) {
        return;
    }
    let Some(Outbox { mut params, tiles }) = app.outbox.take() else { return };
    let sent: Vec<Value> = tiles
        .iter()
        .map(|t| match &t.image {
            Some(image) => json!({"path": t.path, "image": {"mime": image.mime, "data": image.data}}),
            None => json!({"path": t.path}),
        })
        .collect();
    params["attachments"] = json!(sent);
    app.call("submit", params, |app, result| {
        if let Err(error) = result {
            app.fail(&error);
        }
    });
}

/// The tiles, on one line at the top of the box.
pub fn row(tiles: &[Tile], cols: usize) -> Line<'static> {
    let mut spans = Vec::new();
    for (i, t) in tiles.iter().enumerate() {
        let start = text::line_width(&spans);
        let mut one = vec![Span::styled(if i == 0 { "+ " } else { "   + " }, theme::flame()), Span::styled(t.name.clone(), theme::text())];
        if t.waiting {
            one.push(Span::styled(" ...", theme::faint()));
        } else if !t.error.is_empty() {
            one.push(Span::styled(format!(" {}", t.error), theme::bad()));
        } else {
            one.push(Span::styled(format!(" {} {}", t.label, t.size).trim_end().to_string(), theme::faint()));
        }
        // Those there is no room for are counted, but for the first, which
        // is cut.
        let left = tiles.len() - i;
        let tail = if left > 1 { 9 } else { 0 };
        if i > 0 && start + text::line_width(&one) + tail > cols {
            spans.push(Span::styled(format!("   +{left} more"), theme::faint()));
            break;
        }
        spans.extend(one);
    }
    Line::from(text::fit_spans(spans, cols))
}

/// Pictures and documents, by their endings: what is attached when its path
/// is pasted, as a terminal does with a file let go of over it.
const DROPPED: [&str; 17] =
    ["png", "jpg", "jpeg", "gif", "webp", "bmp", "pdf", "docx", "doc", "odt", "rtf", "epub", "xlsx", "xls", "ods", "pptx", "odp"];

/// The files a paste names, when that is all it is. A terminal that has a
/// file dropped on it types the file's path, quoted or escaped as its shell
/// would want it, and the file is what was meant.
pub fn dropped(pasted: &str) -> Vec<PathBuf> {
    let pasted = pasted.trim();
    if pasted.is_empty() || pasted.len() > 8192 {
        return Vec::new();
    }
    let mut words: Vec<String> = Vec::new();
    let (mut word, mut quote, mut chars) = (String::new(), None, pasted.chars());
    while let Some(c) = chars.next() {
        match quote {
            Some(q) if c == q => quote = None,
            Some(_) => word.push(c),
            None if c == '"' || c == '\'' => quote = Some(c),
            None if c == '\\' && !cfg!(windows) => word.extend(chars.next()),
            None if c.is_whitespace() => {
                if !word.is_empty() {
                    words.push(std::mem::take(&mut word));
                }
            }
            None => word.push(c),
        }
    }
    if !word.is_empty() {
        words.push(word);
    }
    let mut out = Vec::new();
    for word in words {
        // Nobody writes one of these by hand, so whatever it is of is meant.
        // A plain path to a folder or to code can as well be words.
        if let Some(rest) = word.strip_prefix("file://") {
            let path = PathBuf::from(unescape(rest));
            if !path.exists() {
                return Vec::new();
            }
            out.push(path);
            continue;
        }
        let path = PathBuf::from(&word);
        let ending = path.extension().map(|e| e.to_string_lossy().to_lowercase()).unwrap_or_default();
        if !path.is_absolute() || !DROPPED.contains(&ending.as_str()) || !path.is_file() {
            return Vec::new();
        }
        out.push(path);
    }
    out
}

/// "%20" and the like, as the bytes they stand for.
fn unescape(uri: &str) -> String {
    let raw = uri.as_bytes();
    let mut out = Vec::with_capacity(raw.len());
    let mut i = 0;
    while i < raw.len() {
        let hex = (raw[i] == b'%').then(|| raw.get(i + 1..i + 3)).flatten().and_then(|h| std::str::from_utf8(h).ok()).and_then(|h| u8::from_str_radix(h, 16).ok());
        match hex {
            Some(byte) => {
                out.push(byte);
                i += 3;
            }
            None => {
                out.push(raw[i]);
                i += 1;
            }
        }
    }
    String::from_utf8_lossy(&out).to_string()
}

/// The picture on the clipboard, as a PNG, by whatever this machine reads it
/// with. A terminal pastes text and nothing else.
fn clipboard_png() -> Option<Vec<u8>> {
    let read = |program: &str, args: &[&str]| -> Option<Vec<u8>> {
        let out = Command::new(program).args(args).stdin(Stdio::null()).stderr(Stdio::null()).output().ok()?;
        (out.status.success() && out.stdout.starts_with(b"\x89PNG")).then_some(out.stdout)
    };
    if cfg!(target_os = "macos") || cfg!(windows) {
        let file = std::env::temp_dir().join(format!("crucible-paste-{}.png", std::process::id()));
        let shown = file.to_string_lossy().to_string();
        let mut made = if cfg!(windows) {
            let script = format!("$i = Get-Clipboard -Format Image; if ($i) {{ $i.Save('{}') }}", shown.replace('\'', "''"));
            Command::new("powershell").args(["-NoProfile", "-STA", "-Command", &script]).stdin(Stdio::null()).stdout(Stdio::null()).stderr(Stdio::null()).spawn().ok()?
        } else {
            let script = format!("set f to open for access POSIX file \"{shown}\" with write permission\nwrite (the clipboard as «class PNGf») to f\nclose access f");
            Command::new("osascript").args(["-e", &script]).stdin(Stdio::null()).stdout(Stdio::null()).stderr(Stdio::null()).spawn().ok()?
        };
        let _ = made.wait();
        let raw = std::fs::read(&file).ok();
        let _ = std::fs::remove_file(&file);
        return raw.filter(|r| r.starts_with(b"\x89PNG"));
    }
    if std::env::var_os("WAYLAND_DISPLAY").is_some() {
        if let Some(raw) = read("wl-paste", &["--no-newline", "--type", "image/png"]) {
            return Some(raw);
        }
    }
    read("xclip", &["-selection", "clipboard", "-t", "image/png", "-o"])
}

/// Attach the picture on the clipboard: kept in Crucible's own folder first,
/// as the app keeps one that is pasted into it.
pub fn paste_picture(app: &mut App) {
    app.engine.away(|| match clipboard_png() {
        None => Box::new(|app| app.say("No picture on the clipboard")),
        Some(raw) => {
            let data = STANDARD.encode(raw);
            Box::new(move |app| {
                let batch = format!("cli{:x}", (text::now() * 1000.0) as u64);
                app.call("attach.store", json!({"batch": batch, "path": "pasted.png", "data": data}), |app, result| match result {
                    Ok(kept) => add(app, Path::new(&s(&kept, "path"))),
                    Err(error) => app.fail(&error),
                });
            })
        }
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    fn said(line: &Line<'_>) -> String {
        line.spans.iter().map(|s| s.content.as_ref()).collect()
    }

    #[test]
    fn a_dropped_file_is_known_by_its_path() {
        let folder = std::env::temp_dir().join(format!("crucible dropped {}", std::process::id()));
        std::fs::create_dir_all(&folder).unwrap();
        let (picture, code) = (folder.join("a shot.png"), folder.join("a.rs"));
        std::fs::write(&picture, "x").unwrap();
        std::fs::write(&code, "x").unwrap();
        let shown = picture.to_string_lossy().to_string();
        assert_eq!(dropped(&format!("'{shown}'")), vec![picture.clone()]);
        assert_eq!(dropped(&format!("\"{shown}\" ")), vec![picture.clone()]);
        if !cfg!(windows) {
            assert_eq!(dropped(&shown.replace(' ', "\\ ")), vec![picture.clone()]);
            assert_eq!(dropped(&format!("file://{}", shown.replace(' ', "%20"))), vec![picture.clone()]);
            assert_eq!(dropped(&format!("'{shown}' '{shown}'")).len(), 2);
            // Let go of as an address, a folder or code is one too.
            let uri = |of: &Path| format!("file://{}", of.to_string_lossy().replace(' ', "%20"));
            assert_eq!(dropped(&format!("{}\r\n{}\r\n", uri(&folder), uri(&code))), vec![folder.clone(), code.clone()]);
            assert!(dropped(&format!("{}/none", uri(&folder))).is_empty());
        }
        // Words with a path among them are words, and so is a path to code.
        assert!(dropped(&format!("look at '{shown}'")).is_empty());
        assert!(dropped(&format!("'{}'", code.to_string_lossy())).is_empty());
        assert!(dropped("shot.png").is_empty());
        std::fs::remove_dir_all(&folder).unwrap();
    }

    #[test]
    fn the_tiles_fit_on_their_line() {
        let one = |name: &str| Tile { name: name.into(), label: "PNG".into(), size: "1.2 MB".into(), ..Default::default() };
        assert_eq!(said(&row(&[one("a.png")], 40)), "+ a.png PNG 1.2 MB");
        assert_eq!(said(&row(&[one("a.png"), one("b.png"), one("c.png")], 40)), "+ a.png PNG 1.2 MB   +2 more");
        let waiting = Tile { name: "a.png".into(), waiting: true, ..Default::default() };
        assert_eq!(said(&row(&[waiting], 40)), "+ a.png ...");
        for cols in 3..60 {
            assert!(text::width(&said(&row(&[one("a long name.png"), one("b.png")], cols))) <= cols.max(3));
        }
    }
}
