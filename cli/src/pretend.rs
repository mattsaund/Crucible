// SPDX-License-Identifier: MIT
//! An engine that is not there, for the tests: what a busy one says of itself
//! and answers when it is asked, with the names in it as awkward as names
//! get. The shapes are the real one's.

use crate::app::{App, Screen};
use crate::engine::{Engine, Msg};
use crate::state::s;
use crate::text;
use serde_json::{json, Value};

/// A name in characters two columns wide, one in several code points, and one
/// longer than any column it is put in.
const WIDE: &str = "潮汐表-日本語モデル-7B-Q4_K_M.gguf";
const JOINED: &str = "👩‍💻 Família & Søn";
const LONG: &str = "Qwen3.5-Coder-Next-Uncensored-Distilled-30B-A3B-Instruct-2512-UD-Q4_K_XL-00001-of-00003.gguf";

/// What the engine pushes. `at` is how far the reply has come: nothing to it,
/// arriving, or done, with an edit waiting in between.
pub fn state(at: usize) -> Value {
    let now = text::now() * 1000.0;
    let streaming = at % 4 == 1 || at % 4 == 2;
    let mut said = json!({
        "auto_edits": false, "busy": streaming, "mood": if streaming { "answering" } else { "idle" },
        "status": if streaming { "Programming is thinking" } else { "" }, "status_since": now,
        "context_size": 8192, "context_used": 5000, "tokens_per_second": 41.7,
        "delegator": {"model": WIDE, "stays_loaded": true}, "delegator_ready": true, "delegator_progress": 0.4,
        "experts": [
            {"id": "programming", "name": JOINED, "tag": "PRG", "blurb": "Writes and fixes software, 潮汐 and all.", "model": LONG, "phase": "ready", "progress": 1.0},
            {"id": "writing", "name": "Writing", "tag": "WRT", "blurb": "", "model": WIDE, "phase": "loading", "progress": 0.37},
            {"id": "tides", "name": "", "tag": "", "blurb": "", "model": "brain-1", "provider": "Brain", "phase": "failed", "progress": 0.0},
            {"id": "tax", "name": "Tax", "tag": "TAX", "blurb": "", "model": "", "phase": "empty", "progress": 0.0}],
        "frontier": [{"model": "brain-1", "provider": "Brain", "session": {"input": 1200, "output": 90, "requests": 2}, "month": {"input": 1200, "output": 90, "requests": 2}, "limits": []}],
        "local_models": [{"seat": "programming", "file": LONG, "bytes": 18_000_000_000u64, "delegator": false}, {"seat": "", "file": WIDE, "bytes": 730_895_168, "delegator": true}],
        "memory_total": 50_323_132_416u64, "notices": [], "platform": "linux", "names_filed": 1, "shelf_rev": at, "version": "0.0.0",
    });
    let more = json!({
        "project": {"display": "~/work/潮汐", "name": "潮汐", "open": true, "root": "/nowhere/work/潮汐"},
        "project_usage": {"input_tokens": 200_645, "output_tokens": 27_282, "turns": 15}, "session_usage": {"input_tokens": 4060, "output_tokens": 595, "turns": 2},
        "reasoning_effort": "medium", "thinking": "", "session": "a", "session_name": JOINED,
        "server": {"enabled": true, "listening": true, "answering": false, "port": 8338, "model": WIDE, "network": true, "lan": "192.168.0.7", "lan6": "", "key": true, "https": true, "addresses": {}, "recent": [{"at": 1, "model": WIDE, "status": 200, "prompt": 12, "completion": 5, "ms": 1500}, {"at": 1, "model": "", "status": 401, "ms": 2}]},
        "setup": {"running": at % 3 == 1, "items": [{"id": "python", "label": "Python", "state": "working", "detail": "downloading 5 MB of 10 MB", "progress": 0.5}, {"id": "model", "label": "A model to start with", "state": "failed", "detail": "no space left on the disk"}]},
        "downloads": [{"id": 1, "repo": "someone/潮汐-GGUF", "option": "Q4_K_M", "format": "gguf", "total": 1000, "done": 400, "rate": 50, "state": "downloading", "error": ""}, {"id": 2, "repo": "someone/else", "option": "Q8_0", "format": "gguf", "total": 1000, "done": 0, "rate": 0, "state": "failed", "error": "HTTP 404"}],
    });
    said.as_object_mut().unwrap().extend(more.as_object().unwrap().clone());
    said["turns"] = json!([
            {"rev": 1, "prompt": "Make a page of the tides 🌊 for 横浜, please", "reply": "I will start with the page.\n\n| 時刻 | m |\n|---|---|\n| 03:12 | 1.8 |\n\n```rust\nfn tide(at: f64) -> f64 { at.sin() } // 潮汐\n```\n\n1. One\n2. **Two** and `three`\n\n> And a quote.\n",
             "reasoning": "The person wants a small page. 潮汐 is the tide.", "route": {"expert": "programming", "confidence": 0.98, "source": "delegator", "detail": ""}, "streaming": false, "tokens_per_second": 41.0, "output_tokens": 500, "prompt_tokens": 900,
             "actions": [
                {"summary": "wrote 潮汐/index.html  +3 -1", "language": "潮汐/index.html", "body": "@@ line 2 @@\n <h1>潮汐</h1>\n-<p>old</p>\n+<p>👩‍💻 new</p>\n+<p>two</p>\n+<p>three</p>", "thought_at": 10, "said_at": 27},
                {"summary": "$ cargo test  (exit 1)", "body": "running 1 test\nfailed 潮汐\n\u{1b}[31mred\u{1b}[0m", "thought_at": 20, "failed": true},
                {"summary": "handed to Writing", "thought_at": 30}]},
            {"rev": 2 + at, "prompt": "And now?", "reply": if streaming { "Checking the 潮汐 " } else { "Done." }, "reasoning": "Let me look.", "route": {"expert": "writing", "confidence": 0.5, "source": "delegator", "detail": ""}, "streaming": streaming, "tokens_per_second": 12.0, "output_tokens": 95, "prompt_tokens": 3160}]);
    if streaming {
        said["activity"] = json!({"kind": "write", "label": "Writing", "detail": "src/潮汐/とても長い名前のファイル.rs", "since": now - 4000.0, "progress": 0.25, "bytes": 12_345, "lines": 321, "tail": "fn tide() {\n    // 潮汐\n}\n", "language": "src/tide.rs"});
        said["bench"] = json!({"running": true, "size": "quick", "effort": "default", "benchmarks": ["gsm8k", "mbpp"], "started": now / 1000.0 - 60.0, "models": [
            {"path": "/m/a", "name": WIDE, "state": "done", "result": "r1", "benchmarks": {"gsm8k": {"n": 50, "correct": 25}}},
            {"path": "/m/b", "name": LONG, "state": "running", "current": "gsm8k", "started": now / 1000.0 - 30.0, "benchmarks": {"gsm8k": {"n": 12, "correct": 5}}}]});
    }
    if at % 4 == 2 {
        said["pending_edit"] = json!({"path": "src/潮汐.rs", "before": "fn a() {}\nfn b() {}\n", "after": "fn a() {}\nfn 潮汐() {}\nfn c() {}\n"});
    }
    said
}

fn recipe() -> Value {
    json!({"id": "tide-teller", "name": JOINED, "purpose": "", "stage": "testing", "stage_text": "ready to test", "method": "qlora", "format": "gguf", "quantization": "Q4_K_M",
        "base": {"id": "someone/潮汐-135M", "label": "someone/潮汐-135M", "source": "hub", "bytes": 0}, "data": [{"id": "/nowhere/tides.jsonl", "label": "tides.jsonl", "path": "/nowhere/tides.jsonl", "source": "local"}],
        "context": 512, "epochs": 2, "learning_rate": 1e-4, "parameters_b": 0.134, "export_bytes": 81_549_723, "trained_path": "/m/潮汐.gguf", "trained_there": true, "trained_bytes": 81_549_723, "trained_display": "~/models/潮汐.gguf",
        "fit": {"known": true, "possible": true, "needed": 2_147_483_648u64, "have": 8_147_483_648u64, "note": ""}, "missing": [], "tools": [],
        "held_out": {"measured": true, "records": 12, "base": {"loss": 2.5, "perplexity": 12.0}, "tuned": {"loss": 1.5, "perplexity": 4.4}}})
}

fn result(id: &str) -> Value {
    let marks = |right: usize| json!({"n": 50, "correct": right});
    json!({"id": id, "date": "2026-10-26", "crucible": "0.9.5", "llama": "b1", "size": "quick", "seconds": 766, "stopped": id == "r2",
        "model": {"file": if id == "r1" { WIDE } else { LONG }, "bytes": 1_246_255_456, "params": 1_170_340_608, "quant": "Q8_0", "repo": "someone/潮汐-GGUF", "sha256": id},
        "benchmarks": {"arc": marks(48), "gsm8k": marks(42), "hellaswag": marks(24), "humaneval": marks(31), "ifeval": marks(43), "math500": marks(28), "mbpp": marks(21), "mmlu_pro": marks(15), "truthfulqa": marks(26)},
        "overall": 0.62, "skills": {"code": 0.52, "commonsense": 0.48, "instructions": 0.86, "knowledge": 0.3, "math": 0.7, "reasoning": 0.96, "truthfulness": 0.52},
        "hardware": {"backend": "CUDA", "gpu_count": 1, "memory_gb": 16.7}, "settings": {"context": 20480, "effort": "default", "temperature": 0}, "speed": {"gen_tps": 255.9, "prompt_tps": 23313.0},
        "items": {"gsm8k": [{"i": 11, "ok": false, "read": "69潮4", "answer": "Each dozen costs $68.\n\nSo it is 204 👩‍💻.", "ms": 8445, "tokens": 349}, {"i": 12, "ok": true, "read": "4", "answer": "4", "ms": 5, "tokens": 3}]}})
}

/// What it says when it is asked. What is only done, and what this has no
/// answer to, is answered with nothing.
pub fn answer(method: &str, params: &Value) -> Result<Value, String> {
    let listing = |id: &str| json!({"id": id, "name": id.rsplit('/').next(), "author": "someone", "params_b": 6.8, "downloads": 247_007, "likes": 123, "context": 128_000, "license": "other", "updated": "2026-09-22T20:41:28.000Z", "vision": true, "tools": true, "reasoning": true, "gated": false});
    let models = json!([{"name": WIDE, "path": "/m/a", "bytes": 730_895_168, "format": "gguf"}, {"name": LONG, "path": "/m/b", "bytes": 18_000_000_000u64, "format": "gguf"}, {"name": "tiny-mlx", "path": "/m/c", "bytes": 5, "format": "mlx"}]);
    Ok(match method {
        // Nothing here is written to the machine the tests run on, nor
        // answered in a way that would have it written.
        "shelf.bytes" | "shelf.archive" | "shelf.download" => return Err("it could not be read".into()),
        "config" => json!({"models_dir": "/m", "reasoning_effort": "medium", "defaults": {"temperature": 0.7, "top_p": 0.95, "top_k": 40, "min_p": 0.05, "n_ctx": 8192, "split_mode": "layer", "flash_attn": true},
            "experts": [{"id": "programming", "name": JOINED, "blurb": "Software.", "model": LONG, "tag": "PRG", "keywords": ["潮汐", "code"], "examples": ["Why does this fail"], "effort": "high"}, {"id": "writing", "name": "Writing", "model": WIDE}, {"id": "tides", "name": "", "model": "brain-1", "provider": "brain"}, {"id": "tax", "name": "Tax", "model": ""}],
            "providers": [{"id": "brain", "name": "Brain", "kind": "openai", "base_url": "http://127.0.0.1:1/v1", "models": ["brain-1"], "has_key": true}],
            "router": {"model": WIDE}, "routing": {"default_expert": "", "min_confidence": 0.6}, "gpu": {"mode": "auto", "priority": [1, 0]}, "server": {"port": 8338, "network": true, "api_key": "sk-1", "enabled": true},
            "tools": {"actions": 60, "auto_edits": false, "mcp": [{"name": "潮汐", "command": "npx", "args": ["-y", "a b"], "enabled": true}]}}),
        "models" => json!({"directory": "/m", "display": "~/models", "models": models, "cannot": {"mlx": "MLX does not run here"},
            "runtimes": [{"id": "llama.cpp", "name": "llama.cpp", "formats": ["gguf"]}, {"id": "smallm", "name": "SmaLLM", "formats": ["gguf"]}]}),
        "runners.list" | "runners.check" => json!({"checking": false, "formats": [{"id": "gguf", "name": "GGUF", "runtime": "smallm"}, {"id": "safetensors", "name": "Safetensors", "runtime": ""}], "runners": [
            {"id": "llama.cpp", "name": "llama.cpp", "built_in": true, "installed": "b1", "formats": ["gguf"], "runs": [], "about": "Built in"},
            {"id": "smallm", "name": "SmaLLM", "installed": "0.8.2", "latest": "0.8.3", "update": true, "bytes": 5_462_507, "formats": ["gguf"], "runs": ["gguf"], "needs": "", "about": "Small models, any card or processor", "part": -1.0},
            {"id": "tides", "name": JOINED, "formats": ["gguf", "safetensors"], "runs": [], "needs": "", "about": "潮汐", "working": true, "said": "Downloading", "part": 0.4, "download": 4_160_000_000u64},
            {"id": "far", "name": LONG, "formats": ["safetensors"], "runs": [], "needs": "Linux only", "about": "", "part": -1.0}]}),
        "providers" => json!({"known": [{"name": "OpenAI", "kind": "openai", "base_url": "https://api.openai.com/v1", "key_variable": "OPENAI_API_KEY"}], "providers": [{"id": "brain", "name": "Brain", "kind": "openai", "base_url": "http://127.0.0.1:1/v1", "models": ["brain-1", "潮汐-1"], "key": {"present": true, "source": "typed"}, "on_your_network": true, "seats": ["Tides"]}]}),
        "provider.models" => json!({"models": ["brain-1", "潮汐-1"]}),
        "runtimes" => json!({"bytes": 20_949_144, "directory": "~/runtimes", "loadable": true, "runtimes": [{"id": "cpu", "name": "CPU", "active": true, "installed": true, "devices": 1, "bytes": 5, "blurb": "The processor.", "source": "downloaded"}, {"id": "cuda", "name": "CUDA", "buildable": true, "blurb": "NVIDIA cards."}, {"id": "vulkan", "name": "Vulkan", "blocker": "glslc is not installed", "needs_tool": "glslc"}]}),
        "llama.versions" | "llama.check" => json!({"running": "b1", "newer": "b3", "checked_at": 1, "versions": [{"tag": "b1", "running": true, "chosen": true, "installed": true, "bundled": true, "disk": 5}, {"tag": "b2", "installed": true, "disk": 5}, {"tag": "b3", "published": true, "bytes": 9}]}),
        "devices" => json!({"gpus": [{"index": 0, "name": "NVIDIA 潮汐 5090", "memory_total": 32_000_000_000u64, "memory_free": 12_000_000_000u64, "backend": "CUDA"}, {"index": 1, "name": "NVIDIA GeForce RTX 3060 With A Long Name", "memory_total": 12_000_000_000u64, "memory_free": 11_000_000_000u64, "backend": "CUDA"}], "support": {}}),
        "trainer" => json!({"directory": "~/trainer", "flavor": "cuda", "note": "not installed", "present": false}),
        "about" => json!({"version": "0.0.0", "files": {"config": "~/.config/crucible/config.json", "log": ""}, "trusted": ["/nowhere/work/潮汐"], "update": {"latest": "v9.9.9", "available": true, "checked_at": 1}}),
        "prefs" => json!({"cli_history": ["make a page", "/help"], "route": "programming"}),
        "recents" => json!({"chats": [{"id": "a", "title": JOINED, "project": "/nowhere/work/潮汐", "project_name": "潮汐", "turns": 2, "when": "36 min ago"}, {"id": "b", "title": LONG, "project": "", "scratch": true, "turns": 1, "when": "yesterday"}], "projects": [{"root": "/nowhere/work/潮汐", "name": "潮汐", "display": "~/work/潮汐", "current": true}]}),
        "history" => json!({"sessions": [{"id": "a", "title": JOINED, "turns": 2, "when": "36 min ago"}]}),
        "project.tree" => json!({"root": "~/work/潮汐", "entries": [{"path": "src", "name": "src", "dir": true}, {"path": "src/潮汐.rs", "name": "潮汐.rs", "bytes": 74}, {"path": "README.md", "name": "README.md", "bytes": 74}, {"path": "👩‍💻.txt", "name": "👩‍💻.txt", "bytes": 4}]}),
        "project.read" => json!({"path": params["path"], "kind": "text", "editable": true, "language": "md", "bytes": 74, "content": "# 潮汐\n\nA *small* project 👩‍💻 with\ttabs.\n\nmore\n"}),
        "project.search" => json!({"results": [{"path": "src/潮汐.rs", "line": 2, "text": "\u{b}\u{1}潮汐 is here"}, {"path": LONG, "line": 9999, "text": LONG}]}),
        "git.status" => json!({"repo": true, "git": true, "gh": true, "branch": "潮汐", "ahead": 1, "behind": 2, "remote": "https://github.com/someone/tides", "changes": [{"path": "src/潮汐.rs", "status": "M"}, {"path": "new.txt", "status": "??"}]}),
        "git.log" => json!({"commits": [{"hash": "8c9382f", "subject": "潮汐 and a word", "author": JOINED, "when": "64 minutes ago"}]}),
        "git.ci" => json!({"available": true, "runs": [{"name": "Build 潮汐", "status": "completed", "conclusion": "failure", "url": "https://github.com/x"}]}),
        "git.run" => json!({"output": "diff --git a/x b/x\n@@ -1 +1 @@\n-old\n+潮汐\n", "exit": 0}),
        "shelf" => json!({"root": "~/work/潮汐", "build": {"name": "潮汐", "files": 2, "page": "index.html", "project": false, "updated": 1}, "items": [{"path": "a/tides.csv", "name": "tides.csv", "kind": "table", "bytes": 99, "added": 1}, {"path": "b.pdf", "name": LONG, "kind": "pdf", "bytes": 99_999, "added": 1}, {"path": "c.png", "name": "👩‍💻.png", "kind": "image", "bytes": 9, "added": 1}]}),
        "shelf.view" => match s(params, "path").as_str() {
            "a/tides.csv" => json!({"show": "text", "language": "csv", "text": "時刻,m\n\"03,12\",1.8\n", "bytes": 99}),
            "c.png" => json!({"show": "image", "bytes": 9}),
            _ => json!({"show": "text", "language": "md", "text": "# 潮汐\n\nwords", "bytes": 99}),
        },
        "kit.status" => json!({"pieces": [{"id": "gh", "label": "GitHub's command line", "why": "publishing 潮汐 to GitHub, pull requests and releases, all of them", "bytes": 5, "fetched": false, "missing": true}, {"id": "node", "label": "Node.js", "why": "running it", "bytes": 5, "fetched": true, "missing": false}]}),
        "self.source" => json!({"found": true, "folder": "/nowhere/crucible/潮汐/and/a/very/long/way/down/from/there", "why": ""}),
        "preview.candidates" => json!({"pages": ["index.html", "潮汐.html"]}),
        "app.name" => json!({"name": "潮汐", "can": true}),
        "app.package" => json!({"file": "/nowhere/潮汐", "launch": "/nowhere/潮汐"}),
        "market.formats" => json!({"formats": [{"id": "gguf", "name": "GGUF", "lacks": "", "installable": false}, {"id": "mlx", "name": "MLX", "lacks": "Apple silicon only", "installable": false}, {"id": "safetensors", "name": "Safetensors", "lacks": "Needs a runtime", "installable": true}, {"id": "exl3", "name": "EXL3", "lacks": "Needs gcc or clang", "installable": false}, {"id": "litert", "name": "LiteRT", "lacks": "Needs LiteRT-LM", "installable": true}, {"id": "openvino", "name": "OpenVINO", "lacks": "Needs OpenVINO", "installable": true}]}),
        "market.search" => json!({"listings": [listing("someone/潮汐-7B-GGUF"), listing("someone/else-with-a-very-long-name-indeed-and-then-some-GGUF")], "next": "more"}),
        "market.model" => {
            let mut detail = listing(&s(params, "id"));
            detail["options"] = json!([{"name": "Q4_K_M", "repo": params["id"], "bytes": 4_000_000_000u64, "files": 1, "fit": "gpu", "recommended": true, "names": ["x-Q4_K_M.gguf"]}, {"name": "Q8_0", "repo": params["id"], "bytes": 8_000_000_000u64, "files": 2, "fit": "no", "here": true}, {"name": "AWQ", "repo": params["id"], "bytes": 4_000_000_000u64, "files": 9, "fit": "gpu", "folder": "someone/AWQ", "lacks": "Needs vLLM, SGLang or LMDeploy", "installable": true}]);
            detail["machine"] = json!({"vram": 8_000_000_000u64, "ram": 1, "gpus": 1});
            detail
        }
        "market.readme" => json!({"text": "# 潮汐\n\n![logo](x.png)\n\n| a | b |\n|---|---|\n| 潮 | <b>c</b> |\n"}),
        "hub.search" => json!({"results": [{"id": "someone/潮汐-135M", "downloads": 5, "likes": 1}]}),
        "lab.recipes" => json!({"memory": 8_000_000_000u64, "recipes": [recipe()]}),
        "lab.save" => recipe(),
        "lab.fit" => json!({"memory": 1, "methods": {"lora": {"known": true, "possible": false, "needed": 2, "have": 1, "note": "too big"}, "qlora": {"known": true, "possible": true, "needed": 1, "have": 1, "note": ""}}, "sizes": {"Q4_K_M": 81_549_723, "Q8_0": 0}}),
        "lab.run" => json!({"phase": "training", "label": "training 潮汐", "name": JOINED, "recipe": "tide-teller", "percent": 41.0, "step": 41, "total": 100, "loss": 1.5, "seconds": 60, "seconds_left": 90, "curve": [[1, 3.0], [20, 2.0], [41, 1.5]], "log": ["loading 潮汐"], "notes": []}),
        "lab.condense.sizes" => json!({"file": WIDE, "options": [{"name": "Q4_K_M", "bytes": 5, "worth": true, "recommended": true}, {"name": "Q2_K", "bytes": 3, "worth": true}]}),
        "bench.results" => json!({"results": [result("r1"), result("r2")]}),
        "bench.board" => {
            let mut posted = result("r3");
            posted["posted"] = json!({"user": "someone", "issue": 1, "url": "https://github.com/x", "at": "2026-10-26T16:07:10Z"});
            json!({"entries": [posted], "updated": "2026-10-26T16:07:20Z"})
        }
        "bench.result" => result("r1"),
        "bench.posting" => json!({"gh": false, "public": true, "repo": "someone/bench", "posting": result("r1")}),
        "browse" => json!({"path": "/nowhere", "parent": "/", "home": "/nowhere", "entries": ["work", "潮汐"], "files": ["tides.jsonl"]}),
        "reasoning.profile" => json!({"expert": params["expert"], "model": WIDE, "settled": true, "thinking": "optional", "levels": ["low", "medium", "high"], "standard": "medium", "effort": "", "thinking_set": "", "thinks_unasked": true}),
        _ => json!({}),
    })
}

/// Everything it was asked, answered, and what that made it ask, until there
/// is nothing left to answer.
pub fn settle(app: &mut App) {
    settle_with(app, answer);
}

pub fn settle_with(app: &mut App, mut answer: impl FnMut(&str, &Value) -> Result<Value, String>) {
    for _ in 0..12 {
        let asked = std::mem::take(&mut app.engine.asked);
        if asked.is_empty() {
            return;
        }
        for (id, method, params) in asked {
            app.handle(Msg::Reply(app.engine.run, id, answer(&method, &params)));
        }
    }
}

/// The program at its first screen, with a chat open.
pub fn app() -> App {
    let mut app = App::new(Engine::none(), "/".into(), false);
    app.handle(Msg::Push(0, state(0)));
    settle(&mut app);
    assert!(matches!(app.screen, Screen::Chat));
    app
}
