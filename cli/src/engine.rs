// SPDX-License-Identifier: MIT
//! The engine: crucible-engine, as a child, spoken to in JSON one line at a
//! time. Requests go in, replies and the state come out. See
//! src/gui/headless.cpp for the other end.

use crate::app::App;
use ratatui::crossterm::event::Event as TermEvent;
use serde_json::{json, Value};
use std::collections::VecDeque;
use std::io::{self, BufRead, BufReader, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::mpsc::Sender;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

/// Something done away from the screen's thread, for that thread to finish.
pub type Work = Box<dyn FnOnce(&mut App) + Send>;

pub enum Msg {
    Term(TermEvent),
    /// The state, from the engine started `run`th: one that was replaced can
    /// still have something on its way.
    Push(u32, Value),
    Reply(u32, u64, Result<Value, String>),
    Gone(u32, String),
    Work(Work),
    /// The color of the terminal's window, said later than it was asked.
    Window([u8; 3]),
    /// The program was told to end: the terminal was closed, say.
    Quit,
    Tick,
}

pub struct Engine {
    child: Option<Child>,
    stdin: Option<ChildStdin>,
    next: u64,
    pub run: u32,
    program: PathBuf,
    pub tx: Sender<Msg>,
    pub said: Arc<Mutex<VecDeque<String>>>,
    /// What was asked of it, for the tests, which have no engine to ask.
    #[cfg(test)]
    pub asked: Vec<(u64, String, Value)>,
}

const ENGINE: &str = if cfg!(windows) { "crucible-engine.exe" } else { "crucible-engine" };

/// Beside this program, as the download lays it out, or in a build tree.
pub fn find() -> Option<PathBuf> {
    if let Some(path) = std::env::var_os("CRUCIBLE_ENGINE") {
        return Some(PathBuf::from(path));
    }
    let me = std::env::current_exe().ok()?;
    let me = std::fs::canonicalize(&me).map_or(me, crate::commands::plain);
    let here = me.parent()?;
    let mut places = vec![here.join(ENGINE), here.join("../lib/crucible-cli").join(ENGINE)];
    for up in here.ancestors().take(5) {
        places.push(up.join("build/bin").join(ENGINE));
    }
    places.into_iter().find(|p| p.is_file())
}

impl Engine {
    pub fn start(program: &Path, tx: Sender<Msg>) -> io::Result<Engine> {
        let mut engine = Engine {
            child: None,
            stdin: None,
            next: 1,
            run: 0,
            program: program.to_path_buf(),
            tx,
            said: Arc::new(Mutex::new(VecDeque::new())),
            #[cfg(test)]
            asked: Vec::new(),
        };
        engine.spawn()?;
        Ok(engine)
    }

    /// One that is not there, for a test to draw with.
    #[cfg(test)]
    pub fn none() -> Engine {
        let (tx, _) = std::sync::mpsc::channel();
        Engine { child: None, stdin: None, next: 1, run: 0, program: PathBuf::new(), tx, said: Arc::default(), asked: Vec::new() }
    }

    /// Start it again: on the llama.cpp just chosen, which an engine takes up
    /// as it starts. The one that was running is let go of, and ends by
    /// itself once its input has closed.
    pub fn restart(&mut self) -> io::Result<()> {
        self.stdin = None;
        if let Some(child) = self.child.take() {
            std::thread::spawn(move || see_out(child));
        }
        self.run += 1;
        self.spawn()
    }

    fn spawn(&mut self) -> io::Result<()> {
        let mut command = Command::new(&self.program);
        command.stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped());
        // Ctrl+C in an editor or a shell opened from here goes to everything
        // in the front of the terminal. In a group of its own the engine is
        // not there, and does not end under a chat that is still open.
        #[cfg(unix)]
        std::os::unix::process::CommandExt::process_group(&mut command, 0);
        #[cfg(windows)]
        std::os::windows::process::CommandExt::creation_flags(&mut command, 0x200);
        let mut child = command.spawn()?;
        self.stdin = child.stdin.take();
        let stdout = child.stdout.take().expect("a piped stdout");
        let stderr = child.stderr.take().expect("a piped stderr");
        self.child = Some(child);

        let keep = Arc::clone(&self.said);
        std::thread::spawn(move || {
            for line in BufReader::new(stderr).lines().map_while(Result::ok) {
                let mut lines = keep.lock().unwrap();
                if lines.len() >= 200 {
                    lines.pop_front();
                }
                lines.push_back(line);
            }
        });

        let last = Arc::clone(&self.said);
        let tx = self.tx.clone();
        let run = self.run;
        std::thread::spawn(move || {
            let mut reader = BufReader::with_capacity(1 << 20, stdout);
            let mut raw = Vec::new();
            loop {
                raw.clear();
                match reader.read_until(b'\n', &mut raw) {
                    Ok(0) | Err(_) => break,
                    Ok(_) => {}
                }
                let Ok(mut doc) = serde_json::from_slice::<Value>(&raw) else { continue };
                let msg = if let Some(state) = doc.get_mut("push") {
                    Msg::Push(run, state.take())
                } else {
                    let id = doc.get("id").and_then(Value::as_u64).unwrap_or(0);
                    if doc.get("ok").and_then(Value::as_bool) == Some(true) {
                        Msg::Reply(run, id, Ok(doc.get_mut("result").map(Value::take).unwrap_or(Value::Null)))
                    } else {
                        let error = doc.get("error").and_then(Value::as_str).unwrap_or("failed").to_string();
                        Msg::Reply(run, id, Err(error))
                    }
                };
                if tx.send(msg).is_err() {
                    return;
                }
            }
            std::thread::sleep(Duration::from_millis(100));
            let tail: Vec<String> = last.lock().unwrap().iter().rev().take(12).rev().cloned().collect();
            let _ = tx.send(Msg::Gone(run, tail.join("\n")));
        });
        // The turn still arriving can come as what it adds, which State puts
        // back together. An engine from before this knows no such method, says
        // so to nobody, and goes on sending turns whole.
        self.call("push.grown", json!({"on": true}));
        Ok(())
    }

    /// Ask for something. The answer arrives as `Msg::Reply` with this id.
    pub fn call(&mut self, method: &str, params: Value) -> u64 {
        let id = self.next;
        self.next += 1;
        if let Some(stdin) = &mut self.stdin {
            let mut line = json!({"id": id, "method": method, "params": params}).to_string();
            line.push('\n');
            let _ = stdin.write_all(line.as_bytes()).and_then(|()| stdin.flush());
        }
        #[cfg(test)]
        self.asked.push((id, method.to_string(), params));
        id
    }

    /// Run `work` on a thread of its own, and what it comes back with on the
    /// screen's.
    pub fn away(&self, work: impl FnOnce() -> Work + Send + 'static) {
        // A test presses whatever there is to press, and is not to leave a
        // file in anybody's downloads for it.
        if cfg!(test) {
            return;
        }
        let tx = self.tx.clone();
        std::thread::spawn(move || {
            let _ = tx.send(Msg::Work(work()));
        });
    }

    /// Closing its input is how it is told. A model being unloaded can take a
    /// moment; one that will not go after that is put down.
    pub fn stop(&mut self) {
        self.stdin = None;
        if let Some(child) = self.child.take() {
            see_out(child);
        }
    }
}

fn see_out(mut child: Child) {
    let deadline = Instant::now() + Duration::from_secs(6);
    while Instant::now() < deadline {
        if matches!(child.try_wait(), Ok(Some(_))) {
            return;
        }
        std::thread::sleep(Duration::from_millis(30));
    }
    let _ = child.kill();
    let _ = child.wait();
}
