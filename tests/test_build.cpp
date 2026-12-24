// SPDX-License-Identifier: MIT
//
// What the tools beyond the folder parse and refuse, and how the models they
// are asked of are held.
//
// The loop a prompt is worked in is Python and is tested there, against a
// scripted core. What is here is the core's side of the tools: the verbs the
// workshop reads, the settings that gate them, and the small pure functions
// under the screen and version control tools, which are the parts of those
// that can be wrong without a screen or a repository to try them on. And the
// leases that keep a model in use from being freed under its user, and how
// much context a turn with the tools is given.
#include "test_helpers.hpp"

#include <atomic>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <chrono>
#include <thread>

#if defined(_WIN32)
#  include <io.h>
#else
#  include <unistd.h>
#endif

#include "crucible/api/surface.hpp"
#include "crucible/engine/engine.hpp"
#include "crucible/engine/leases.hpp"
#include "crucible/llm/model_host.hpp"
#include "crucible/tools/computer.hpp"
#include "crucible/tools/fetch.hpp"
#include "crucible/tools/git.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/subprocess.hpp"

namespace {

tools::WorkshopSettings everything_on(const std::filesystem::path& root) {
    tools::WorkshopSettings settings;
    settings.enabled          = true;
    settings.root             = root;
    settings.web              = true;
    settings.computer_control = true;
    return settings;
}

}  // namespace

TEST(a_turn_with_the_tools_gets_the_most_context_that_fits_and_never_less_than_its_own) {
    std::vector<int> tried;
    const auto up_to = [&tried](int most_that_fits) {
        tried.clear();
        return [&tried, most_that_fits](int n_ctx) {
            tried.push_back(n_ctx);
            return n_ctx <= most_that_fits;
        };
    };
    // The most first, then three quarters of it, a half, three eighths:
    // whichever fits first.
    CHECK_EQ(roomiest_context(8192, 32768, 0, up_to(40000)), 32768);
    CHECK_EQ(roomiest_context(8192, 32768, 0, up_to(20000)), 16384);
    CHECK(tried == std::vector<int>({32768, 24576, 16384}));
    // None fits: the seat's own context, which was never in question.
    CHECK_EQ(roomiest_context(8192, 32768, 0, up_to(9000)), 8192);
    CHECK(tried == std::vector<int>({32768, 24576, 16384, 12288}));
    // Never past what the model was trained to.
    CHECK_EQ(roomiest_context(8192, 32768, 16384, up_to(100000)), 16384);
    CHECK(tried == std::vector<int>({16384}));
    // A model trained to less than the seat's context keeps the seat's, and
    // a seat already as large as the most asks nothing.
    CHECK_EQ(roomiest_context(8192, 32768, 4096, up_to(100000)), 8192);
    CHECK_EQ(roomiest_context(32768, 32768, 0, up_to(100000)), 32768);
    CHECK(tried.empty());
}

// ---------------------------------------------------------------------------
// Leases: a model in use is not freed under its user
// ---------------------------------------------------------------------------

TEST(a_lease_holds_a_model_until_it_is_let_go) {
    Leases leases;
    CHECK(!leases.held("/m/coder.gguf"));
    {
        Leases::Lease first  = leases.take("/m/coder.gguf");
        Leases::Lease second = leases.take("/m/coder.gguf");
        CHECK_EQ(leases.count("/m/coder.gguf"), 2);
        first.release();
        CHECK(leases.held("/m/coder.gguf"));
        // Moved, the hold goes with it and is not counted twice.
        Leases::Lease moved = std::move(second);
        CHECK(!second.held());
        CHECK_EQ(leases.count("/m/coder.gguf"), 1);
    }
    CHECK(!leases.held("/m/coder.gguf"));
}

TEST(a_wait_for_room_ends_when_a_lease_does_or_when_stopped) {
    Leases leases;
    Leases::Lease held = leases.take("/m/big.gguf");

    // A release that happens before the wait starts is not missed: the
    // count read before asking the host is what the wait compares against.
    const std::uint64_t since = leases.releases();
    std::thread letting_go([&held] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        held.release();
    });
    CHECK(leases.wait_for_release({}, since, std::chrono::seconds(5)));
    letting_go.join();

    // Stopped: the cancel switch is looked at while waiting.
    std::atomic<bool> stop{false};
    std::thread stopping([&stop] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        stop.store(true);
    });
    const auto started = std::chrono::steady_clock::now();
    CHECK(!leases.wait_for_release([&stop] { return stop.load(); }, leases.releases(),
                                   std::chrono::seconds(30)));
    stopping.join();
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
}

namespace {

/// stderr as it was, put back when this goes. A ModelHost sends stderr to its
/// log for good, and in a test that would take every later crash report with
/// it.
class StderrKept {
public:
    StderrKept() : saved_(dup_fd(stderr_fd())) {}
    ~StderrKept() {
        if (saved_ >= 0) {
            std::fflush(stderr);
            dup2_fd(saved_, stderr_fd());
            close_fd(saved_);
        }
    }
    StderrKept(const StderrKept&)            = delete;
    StderrKept& operator=(const StderrKept&) = delete;

private:
#if defined(_WIN32)
    static int  stderr_fd() { return ::_fileno(stderr); }
    static int  dup_fd(int fd) { return ::_dup(fd); }
    static void dup2_fd(int from, int to) { ::_dup2(from, to); }
    static void close_fd(int fd) { ::_close(fd); }
#else
    static int  stderr_fd() { return fileno(stderr); }
    static int  dup_fd(int fd) { return ::dup(fd); }
    static void dup2_fd(int from, int to) { ::dup2(from, to); }
    static void close_fd(int fd) { ::close(fd); }
#endif
    int saved_;
};

}  // namespace

TEST(a_gguf_waits_for_an_mlx_model_in_use_that_leaves_it_no_room) {
    // An MLX model runs in a process of its own, so the host holds nothing of
    // it, and with nothing of its own resident it loaded a GGUF beside one
    // in use without asking whether both fit. Told the MLX model is there,
    // it asks, and a GGUF that does not fit waits, as it would for an expert.
    TempDir temp;
    const ScopedDataHome scoped(temp.path());   // no runtimes, so nothing loads
    // A header asking for a billion tokens of context: 128 TiB of cache, which
    // fits beside nothing on any machine there is.
    const std::filesystem::path file = temp.path() / "big.gguf";
    write_test_gguf(file, /*layers=*/32, /*embd=*/4096, /*heads=*/32,
                    /*kv_heads=*/{8}, /*key_len=*/128, /*vocab=*/32000);
    ModelParams params;
    params.model = file.string();
    params.path  = file.string();
    params.n_ctx = 1 << 30;

    {
        const StderrKept kept;
        ModelHost host(temp.path() / "llama.log");
        std::string error;
        bool crowded = false;
        CHECK(!host.fits_beside(params, /*beside_served=*/true));
        CHECK(host.acquire_expert("coder", params, {}, {}, error, {}, &crowded, /*beside_served=*/true)
              == nullptr);
        CHECK(crowded);

        // With nothing beside it, there is nothing to fit beside: the load is
        // tried, and fails for want of a runtime, which is not a crowd.
        CHECK(host.fits_beside(params));
        CHECK(host.acquire_expert("coder", params, {}, {}, error, {}, &crowded) == nullptr);
        CHECK(!crowded);
    }
    llama_log_set(nullptr, nullptr);
}

TEST(the_log_keeps_what_stderr_wrote_into_it_beside_what_llama_cpp_reported) {
    // The log is written two ways: what llama.cpp reports, through a stream,
    // and stderr, reopened onto the same file for what ggml and mtmd print
    // there. The stream wrote from an offset of its own and wrote over
    // whatever stderr had added; both go at the end now.
    TempDir temp;
    const ScopedDataHome scoped(temp.path());   // no runtimes, so nothing loads
    const std::filesystem::path log = temp.path() / "llama.log";
    {
        const StderrKept kept;
        const ModelHost  host(log);
        std::fputs("a line written to stderr\n", stderr);
        std::fflush(stderr);
        // A load with no runtime, which llama.cpp refuses through the log.
        CHECK(llama_model_load_from_file((temp.path() / "missing.gguf").string().c_str(),
                                         llama_model_default_params()) == nullptr);
    }
    llama_log_set(nullptr, nullptr);
    std::ifstream in(log);
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    CHECK(text.find("a line written to stderr") != std::string::npos);
    CHECK(text.find("error |") != std::string::npos);
}

TEST(the_delegator_waits_for_an_mlx_model_in_use_that_leaves_it_no_room) {
    // The same for the delegator, which was loaded beside an MLX model in use
    // without the question an expert's load asks. Told the MLX model is
    // there, it asks it, and a delegator that does not fit is crowded out, as
    // it is by experts in use: nothing is loaded, and routing goes on
    // keywords until the MLX model is let go.
    TempDir temp;
    const ScopedDataHome scoped(temp.path());   // no runtimes, so nothing loads
    const std::filesystem::path file = temp.path() / "big.gguf";
    write_test_gguf(file, /*layers=*/32, /*embd=*/4096, /*heads=*/32,
                    /*kv_heads=*/{8}, /*key_len=*/128, /*vocab=*/32000);
    ModelParams params;
    params.model = file.string();
    params.path  = file.string();
    params.n_ctx = 1 << 30;   // 128 TiB of cache, as above

    {
        const StderrKept kept;
        ModelHost host(temp.path() / "llama.log");
        std::string error;
        bool crowded = false;
        CHECK(host.acquire_router(params, {}, {}, error, {}, &crowded, /*beside_served=*/true) == nullptr);
        CHECK(crowded);
        CHECK(host.router() == nullptr);

        // With no MLX model in use there is nothing to fit beside: the load
        // is tried, and fails for want of a runtime, which is not a crowd.
        CHECK(host.acquire_router(params, {}, {}, error, {}, &crowded) == nullptr);
        CHECK(!crowded);
    }
    llama_log_set(nullptr, nullptr);
}

TEST(an_mlx_model_nobody_is_using_is_let_go_when_the_delegator_needs_its_room) {
    // Beside an MLX model nobody was using, the delegator was loaded whether
    // the two fit or not. It is asked now, as it is beside experts nobody is
    // using, and the MLX model is let go when the delegator needs its room:
    // here the letting go is a count rather than a server stopped. One the
    // delegator fits beside is left where it is.
    TempDir temp;
    const ScopedDataHome scoped(temp.path());   // no runtimes, so nothing loads
    const std::filesystem::path file = temp.path() / "big.gguf";
    write_test_gguf(file, /*layers=*/32, /*embd=*/4096, /*heads=*/32,
                    /*kv_heads=*/{8}, /*key_len=*/128, /*vocab=*/32000);
    ModelParams params;
    params.model = file.string();
    params.path  = file.string();
    params.n_ctx = 1 << 30;   // 128 TiB of cache, as above

    {
        const StderrKept kept;
        ModelHost host(temp.path() / "llama.log");
        std::string error;
        bool crowded = false;
        int  let_go  = 0;
        const std::function<void()> stop = [&let_go] { ++let_go; };

        // No room beside it: let go, once, and the load is tried, failing
        // for want of a runtime, which is not a crowd.
        CHECK(host.acquire_router(params, {}, {}, error, {}, &crowded, /*beside_served=*/false, stop) == nullptr);
        CHECK_EQ(let_go, 1);
        CHECK(!crowded);
        CHECK(host.router() == nullptr);

        // A delegator of a few megabytes has room beside it, on a machine
        // with that much to spare, and leaves it be.
        ModelParams small = params;
        small.n_ctx       = 256;
        std::uint64_t used  = 0;
        std::uint64_t total = 0;
        if (util::system_memory(used, total)
            && memory_has_room(ModelHost::estimate_bytes(small), 0, 0, used, total)) {
            CHECK(host.acquire_router(small, {}, {}, error, {}, &crowded, /*beside_served=*/false, stop) == nullptr);
            CHECK_EQ(let_go, 1);
            CHECK(!crowded);
        }
    }
    llama_log_set(nullptr, nullptr);
}

// ---------------------------------------------------------------------------
// The verbs beyond the folder
// ---------------------------------------------------------------------------

TEST(a_run_may_name_its_shell_and_a_run_followed_by_prose_is_prose) {
    const std::optional<tools::ToolCall> zsh = tools::parse_tool_call("RUN zsh: ls -la", "");
    CHECK(zsh.has_value());
    if (zsh) {
        CHECK(zsh->kind == tools::ToolKind::Run);
        CHECK_EQ(zsh->shell, std::string("zsh"));
        CHECK_EQ(zsh->argument, std::string("ls -la"));
    }
    const std::optional<tools::ToolCall> ps = tools::parse_tool_call("RUN powershell: Get-ChildItem", "");
    CHECK(ps.has_value() && ps->shell == "powershell");
    // "RUN the tests first" was a sentence before and still is.
    CHECK(!tools::parse_tool_call("RUN the tests first: they matter", "").has_value());

    // One of the verbs handed to RUN is the verb, not a shell command.
    const std::optional<tools::ToolCall> render = tools::parse_tool_call("RUN: RENDER: index.html to out.png", "");
    CHECK(render.has_value() && render->kind == tools::ToolKind::Render);
    CHECK(render.has_value() && render->argument == "index.html to out.png");
    const std::optional<tools::ToolCall> plain = tools::parse_tool_call("RUN: npm test", "");
    CHECK(plain.has_value() && plain->kind == tools::ToolKind::Run);
    CHECK(tools::known_shell("bash"));
    CHECK(!tools::known_shell("python"));
    const std::vector<std::string> cmd  = tools::shell_argv("cmd", "dir");
    const std::vector<std::string> pwsh = tools::shell_argv("pwsh", "ls");
    CHECK_EQ(cmd.size(), std::size_t{3});
    CHECK_EQ(cmd.front(), std::string("cmd"));
    CHECK_EQ(pwsh.size(), std::size_t{5});
    CHECK(tools::shell_argv("python", "x").empty());
}

TEST(python_and_a_fenced_type_take_a_block_and_git_keeps_its_quotes) {
    const std::optional<tools::ToolCall> py =
        tools::parse_tool_call("PYTHON:\n```python\nprint(1 + 1)\n```\n", "");
    CHECK(py.has_value());
    if (py) {
        CHECK(py->kind == tools::ToolKind::Python);
        CHECK_EQ(py->content, std::string("print(1 + 1)"));
    }
    const std::optional<tools::ToolCall> typed = tools::parse_tool_call("TYPE:\n```\nhello\nworld\n```", "");
    CHECK(typed.has_value() && typed->content == "hello\nworld");
    const std::optional<tools::ToolCall> inline_typed = tools::parse_tool_call("TYPE: hello there", "");
    CHECK(inline_typed.has_value() && inline_typed->argument == "hello there" && inline_typed->content.empty());
    const std::optional<tools::ToolCall> git = tools::parse_tool_call("GIT: commit -m \"add the parser\"", "");
    CHECK(git.has_value());
    if (git) {
        CHECK(git->kind == tools::ToolKind::Git);
        // Kept as written: the quotes mean something to the argument split.
        CHECK_EQ(git->argument, std::string("commit -m \"add the parser\""));
    }
    const std::vector<std::string> args = tools::git::split_arguments("commit -m \"add the parser\" --no-verify");
    CHECK_EQ(args.size(), std::size_t{4});
    CHECK_EQ(args[2], std::string("add the parser"));
#if defined(_WIN32)
    // A backslash is a path's on Windows, so it escapes nothing.
    CHECK_EQ(tools::git::split_arguments("log 'a b' c\\ d").size(), std::size_t{4});
#else
    CHECK_EQ(tools::git::split_arguments("log 'a b' c\\ d").size(), std::size_t{3});
#endif
}

TEST(the_screen_verbs_parse_and_a_word_that_starts_with_a_verb_is_not_one) {
    const std::optional<tools::ToolCall> shot = tools::parse_tool_call("SCREENSHOT:", "");
    CHECK(shot.has_value() && shot->kind == tools::ToolKind::Screenshot);
    const std::optional<tools::ToolCall> look = tools::parse_tool_call("LOOK:", "");
    CHECK(look.has_value() && look->kind == tools::ToolKind::Screenshot);
    const std::optional<tools::ToolCall> click = tools::parse_tool_call("CLICK: 120 340 right", "");
    CHECK(click.has_value() && click->kind == tools::ToolKind::Click && click->argument == "120 340 right");
    CHECK(tools::parse_tool_call("SCROLL: down 5", "")->kind == tools::ToolKind::Scroll);
    CHECK(tools::parse_tool_call("KEY: ctrl+shift+s", "")->kind == tools::ToolKind::Key);
    CHECK(tools::parse_tool_call("LOGS:", "")->kind == tools::ToolKind::Logs);
    // "GHOST:" is not a GH call, and "STOPPING the server" is prose.
    CHECK(!tools::parse_tool_call("GHOST: in the machine", "").has_value());
    CHECK(tools::attempted_tool_call("STOPPING the server now", "") == tools::ToolKind::None);
    CHECK(tools::attempted_tool_call("SCREENSHOT", "") == tools::ToolKind::Screenshot);
}

// LFM2 and LFM2.5 call a tool as a Python list of calls whatever they are
// told. An LFM2.5 2.6B given a build wrote its page this way, then READ the
// same way eight times, and the task stopped with nothing written.
TEST(a_call_written_the_way_lfm2_writes_one_is_the_call_it_stands_for) {
    // Its contents with escaped line breaks, as it writes a short file.
    const std::optional<tools::ToolCall> write = tools::parse_tool_call(
        "[WRITE(path='index.html', content='<!doctype html>\\n<p class=\"x\">it\\'s here</p>\\n')]", "");
    CHECK(write.has_value());
    if (write) {
        CHECK(write->kind == tools::ToolKind::Write);
        CHECK_EQ(write->argument, std::string("index.html"));
        CHECK_EQ(write->content, std::string("<!doctype html>\n<p class=\"x\">it's here</p>\n"));
    }
    // And with real ones, as it writes a long one, so the call runs over lines.
    const std::optional<tools::ToolCall> long_write = tools::parse_tool_call(
        "[WRITE(path='/home/me/code/todo/app.js', content='const items = [];\nfunction add(x) {\n  items.push(x);\n}\n')]\n",
        "");
    CHECK(long_write.has_value());
    if (long_write) {
        CHECK(long_write->kind == tools::ToolKind::Write);
        CHECK_EQ(long_write->argument, std::string("/home/me/code/todo/app.js"));
        CHECK_EQ(long_write->content, std::string("const items = [];\nfunction add(x) {\n  items.push(x);\n}\n"));
    }
    // Lower case, double quotes, the names it gives the arguments, and in order.
    const std::optional<tools::ToolCall> read = tools::parse_tool_call("[read(file=\"notes/plan.md\")]", "");
    CHECK(read.has_value() && read->kind == tools::ToolKind::Read && read->argument == "notes/plan.md");
    const std::optional<tools::ToolCall> listed = tools::parse_tool_call("[LIST('src')]", "");
    CHECK(listed.has_value() && listed->kind == tools::ToolKind::List && listed->argument == "src");
    // The template's own markers, when they come through.
    const std::optional<tools::ToolCall> run =
        tools::parse_tool_call("<|tool_call_start|>[RUN(command=\"npm test -- --watch=false\")]<|tool_call_end|>", "");
    CHECK(run.has_value() && run->kind == tools::ToolKind::Run && run->argument == "npm test -- --watch=false");
    const std::optional<tools::ToolCall> done =
        tools::parse_tool_call("Finished.\n[DONE(summary='Made index.html with a list and a form.')]", "");
    CHECK(done.has_value() && done->kind == tools::ToolKind::Done
          && done->argument == "Made index.html with a list and a form.");
    // An edit's two halves become the blocks EDIT takes.
    const std::optional<tools::ToolCall> edit = tools::parse_tool_call(
        "[EDIT(path='style.css', search='h1 { font-size: 32px; }', replace='h1 { font-size: 28px; }')]", "");
    CHECK(edit.has_value() && edit->kind == tools::ToolKind::Edit && edit->argument == "style.css");
    if (edit) {
        std::string error;
        const std::vector<tools::EditBlock> blocks = tools::parse_edit_blocks(edit->content, error);
        CHECK_EQ(blocks.size(), std::size_t{1});
        if (blocks.size() == 1) {
            CHECK_EQ(blocks[0].search, std::string("h1 { font-size: 32px; }"));
            CHECK_EQ(blocks[0].replace, std::string("h1 { font-size: 28px; }"));
        }
    }
    // A second call in the list is named, not run.
    const std::optional<tools::ToolCall> two =
        tools::parse_tool_call("[READ(path='a.js'), READ(path='b.js')]", "");
    CHECK(two.has_value() && two->argument == "a.js" && two->unrun == "READ(path='b.js')");
    // A NOTE before it gives way to it, as a NOTE line does.
    const std::optional<tools::ToolCall> noted =
        tools::parse_tool_call("[NOTE(text='starting')]\n[READ(path='index.html')]", "");
    CHECK(noted.has_value() && noted->kind == tools::ToolKind::Read);

    // Numbers are taken as they are written.
    const std::optional<tools::ToolCall> click = tools::parse_tool_call("[CLICK(120, 340)]", "");
    CHECK(click.has_value() && click->kind == tools::ToolKind::Click && click->argument == "120 340");

    // Not calls. A link, a checkbox, a function that is no verb, a call in
    // the middle of a sentence, one never closed, and Python that happens to
    // call a function named like a verb.
    CHECK(!tools::parse_tool_call("[READ](https://example.com/read)", "").has_value());
    CHECK(!tools::parse_tool_call("```python\n[list(range(10))]\n[find(x)]\n```", "").has_value());
    CHECK(!tools::parse_tool_call("[x] READ the docs first", "").has_value());
    CHECK(!tools::parse_tool_call("[get_weather(city='Paris')]", "").has_value());
    CHECK(!tools::parse_tool_call("Then it calls [READ(path='a.js')] to look.", "").has_value());
    CHECK(!tools::parse_tool_call("[WRITE(path='a.js', content='never closed)]", "").has_value());
}

TEST(the_instructions_offer_each_group_only_when_its_switch_is_on) {
    tools::WorkshopSettings settings;
    settings.enabled = true;
    const std::string plain = tools::workshop_instructions(settings);
    CHECK(plain.find("GIT:") != std::string::npos);
    CHECK(plain.find("PYTHON:") != std::string::npos);
    CHECK(plain.find("FETCH:") == std::string::npos);
    CHECK(plain.find("SCREENSHOT:") == std::string::npos);
    CHECK(plain.find("START:") == std::string::npos);   // nowhere to keep a process
    // gpt-oss reaches for its own apply_patch, in a here-document RUN cannot carry.
    CHECK(plain.find("There is no apply_patch here") != std::string::npos);

    settings.web = true;
    settings.computer_control = true;
    tools::Processes processes;
    settings.processes = &processes;
    const std::string all = tools::workshop_instructions(settings);
    CHECK(all.find("FETCH:") != std::string::npos);
    CHECK(all.find("SEARCH:") != std::string::npos);
    CHECK(all.find("SCREENSHOT:") != std::string::npos);
    CHECK(all.find("CLICK:") != std::string::npos);
    CHECK(all.find("START:") != std::string::npos);

    settings.allow_run = false;
    const std::string no_run = tools::workshop_instructions(settings);
    CHECK(no_run.find("GIT:") == std::string::npos);
    CHECK(no_run.find("PYTHON:") == std::string::npos);
    CHECK(no_run.find("START:") == std::string::npos);
}

TEST(each_switched_off_verb_refuses_in_words_rather_than_doing_nothing) {
    TempDir dir;
    tools::WorkshopSettings settings;
    settings.enabled = true;
    settings.root    = dir.path();
    const auto refused = [&](tools::ToolKind kind, const char* argument) {
        tools::ToolCall call;
        call.kind     = kind;
        call.argument = argument;
        return tools::run_tool(call, settings, tools::SearchSettings{}, {});
    };
    CHECK(!refused(tools::ToolKind::Fetch, "https://example.com").ok);
    CHECK(refused(tools::ToolKind::Fetch, "https://example.com").summary.find("web") != std::string::npos);
    CHECK(!refused(tools::ToolKind::Screenshot, "").ok);
    CHECK(refused(tools::ToolKind::Screenshot, "").summary.find("switched off") != std::string::npos);
    CHECK(!refused(tools::ToolKind::Start, "sleep 100").ok);   // no process table
    settings.web = true;
    CHECK(refused(tools::ToolKind::Fetch, "file:///etc/passwd").summary.find("http") != std::string::npos);
}

TEST(a_python_snippet_runs_in_the_project_on_the_named_interpreter) {
    const std::string python = [] {
        if (const char* chosen = std::getenv("CRUCIBLE_PYTHON"); chosen != nullptr && *chosen != '\0') {
            return std::string(chosen);
        }
        for (const char* name : {"python3", "python"}) {
            if (util::on_path(name)) {
                return std::string(name);
            }
        }
        return std::string();
    }();
    if (python.empty()) {
        std::printf("      (no Python on PATH; skipped)\n");
        return;
    }
    TempDir dir;
    { std::ofstream(dir.path() / "marker.txt") << "here"; }
    tools::WorkshopSettings settings = everything_on(dir.path());
    settings.python  = python;
    settings.scratch = dir.path() / "scratch";
    tools::ToolCall call;
    call.kind    = tools::ToolKind::Python;
    call.content = "import os\nprint(sorted(os.listdir('.')))";
    const tools::ToolResult result = tools::run_tool(call, settings, tools::SearchSettings{}, {});
    CHECK(result.ok);
    CHECK(result.output.find("marker.txt") != std::string::npos);
    CHECK(result.summary.rfind("python: ", 0) == 0);
}

TEST(a_started_program_keeps_running_and_its_output_can_be_read_and_stopped) {
    const bool have_python = util::on_path("python3") || util::on_path("python");
    if (!have_python) {
        std::printf("      (no Python on PATH; skipped)\n");
        return;
    }
    const std::string python = util::on_path("python3") ? "python3" : "python";
    TempDir dir;
    tools::Processes processes;
    tools::WorkshopSettings settings = everything_on(dir.path());
    settings.processes = &processes;
    tools::ToolCall start;
    start.kind     = tools::ToolKind::Start;
    start.argument = python + " -c \"import sys, time; print('serving'); sys.stdout.flush(); time.sleep(30)\"";
    const tools::ToolResult started = tools::run_tool(start, settings, tools::SearchSettings{}, {});
    CHECK(started.ok);
    CHECK(started.output.find("p1") != std::string::npos);

    tools::ToolCall logs;
    logs.kind     = tools::ToolKind::Logs;
    logs.argument = "p1";
    const tools::ToolResult read = tools::run_tool(logs, settings, tools::SearchSettings{}, {});
    CHECK(read.ok);
    CHECK(read.output.find("serving") != std::string::npos);
    CHECK(read.output.find("is running") != std::string::npos);

    CHECK_EQ(processes.list().size(), std::size_t{1});
    tools::ToolCall stop;
    stop.kind     = tools::ToolKind::Stop;
    stop.argument = "p1";
    CHECK(tools::run_tool(stop, settings, tools::SearchSettings{}, {}).ok);
    CHECK(processes.list().empty());
    CHECK(!tools::run_tool(stop, settings, tools::SearchSettings{}, {}).ok);   // gone
}

TEST(read_hands_a_picture_on_and_a_document_as_its_text) {
    TempDir dir;
    // The smallest PNG there is: a 1x1 pixel.
    const unsigned char png[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 0x0D, 'I', 'H', 'D', 'R',
                                 0, 0, 0, 1, 0, 0, 0, 1, 8, 6, 0, 0, 0, 0x1F, 0x15, 0xC4, 0x89, 0, 0, 0, 0x0A,
                                 'I', 'D', 'A', 'T', 0x78, 0x9C, 0x63, 0, 1, 0, 0, 5, 0, 1, 0x0D, 0x0A, 0x2D,
                                 0xB4, 0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
    {
        std::ofstream out(dir.path() / "dot.png", std::ios::binary);
        out.write(reinterpret_cast<const char*>(png), sizeof(png));
    }
    { std::ofstream(dir.path() / "page.html") << "<html><body><h1>Hello</h1><p>there</p></body></html>"; }
    tools::WorkshopSettings settings = everything_on(dir.path());

    tools::ToolCall read;
    read.kind     = tools::ToolKind::Read;
    read.argument = "dot.png";
    const tools::ToolResult picture = tools::run_tool(read, settings, tools::SearchSettings{}, {});
    CHECK(picture.ok);
    CHECK_EQ(picture.pictures.size(), std::size_t{1});
    CHECK_EQ(picture.pictures[0].mime, std::string("image/png"));
    CHECK(picture.output.find("[picture: dot.png") != std::string::npos);
    CHECK(!picture.picture_path.empty());

    // A web page is source to the expert that is making it: the tags stay.
    // What an attachment does with the same file -- take the words out -- is
    // right for a prompt and wrong for a WRITE that is about to follow.
    read.argument = "page.html";
    const tools::ToolResult page = tools::run_tool(read, settings, tools::SearchSettings{}, {});
    CHECK(page.ok);
    CHECK(page.output.find("<h1>Hello</h1>") != std::string::npos);
    CHECK(attach::is_markup_source("site/index.htm"));
    CHECK(!attach::is_markup_source("notes.docx"));
}

// ---------------------------------------------------------------------------
// Under the screen and the web
// ---------------------------------------------------------------------------

TEST(key_combinations_are_read_the_way_people_write_them) {
    const tools::computer::detail::Keys combo = tools::computer::detail::parse_keys("Ctrl+Shift+S");
    CHECK(combo.ctrl && combo.shift && !combo.alt && !combo.cmd);
    CHECK_EQ(combo.key, std::string("s"));
    CHECK_EQ(tools::computer::detail::parse_keys("Return").key, std::string("enter"));
    CHECK_EQ(tools::computer::detail::parse_keys("cmd+esc").key, std::string("escape"));
    CHECK(tools::computer::detail::parse_keys("option+f4").alt);
    CHECK_EQ(tools::computer::detail::parse_keys("ctrl++").key, std::string("+"));

    CHECK_EQ(tools::computer::detail::xdotool_key(combo), std::string("ctrl+shift+s"));
    CHECK_EQ(tools::computer::detail::xdotool_key(tools::computer::detail::parse_keys("enter")), std::string("Return"));
    CHECK_EQ(tools::computer::detail::xdotool_key(tools::computer::detail::parse_keys("f5")), std::string("F5"));
    CHECK_EQ(tools::computer::detail::sendkeys(combo), std::string("^+s"));
    CHECK_EQ(tools::computer::detail::sendkeys(tools::computer::detail::parse_keys("alt+f4")), std::string("%{F4}"));
    CHECK_EQ(tools::computer::detail::sendkeys(tools::computer::detail::parse_keys("enter")), std::string("{ENTER}"));
    CHECK_EQ(tools::computer::detail::sendkeys(tools::computer::detail::parse_keys("+")), std::string("{+}"));
    CHECK_EQ(tools::computer::detail::mac_key_code("enter"), 36);
    CHECK_EQ(tools::computer::detail::mac_key_code("c"), 8);
    CHECK_EQ(tools::computer::detail::mac_key_code("euro"), -1);
}

TEST(only_web_addresses_are_fetched_and_a_title_is_one_line) {
    CHECK(tools::detail::fetchable("https://example.com/a"));
    CHECK(tools::detail::fetchable("HTTP://example.com"));
    CHECK(!tools::detail::fetchable("file:///etc/passwd"));
    CHECK(!tools::detail::fetchable("ftp://x"));
    CHECK(!tools::detail::fetchable("example.com"));
    CHECK_EQ(tools::detail::title_of("<html><head><TITLE>\n  Hello &amp;\n  world </TITLE></head>"),
             std::string("Hello & world"));
    CHECK(tools::detail::title_of("<html><body>no title</body>").empty());
}

TEST(duckduckgo_results_are_read_off_its_page) {
    const std::string page =
        "<div class=\"result\"><h2 class=\"result__title\">"
        "<a rel=\"nofollow\" class=\"result__a\" href=\"//duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.com%2Fpage&amp;rut=abc\">"
        "Example <b>Page</b></a></h2>"
        "<a class=\"result__snippet\" href=\"//duckduckgo.com/l/?uddg=x\">A snippet about <b>things</b>.</a></div>"
        "<div class=\"result\"><a class=\"result__a\" href=\"https://second.example/\">Second</a>"
        "<div class=\"result__snippet\">Two.</div></div>";
    const std::vector<tools::SearchResult> results = tools::parse_results("duckduckgo", page, 5);
    CHECK_EQ(results.size(), std::size_t{2});
    if (results.size() == 2) {
        CHECK_EQ(results[0].url, std::string("https://example.com/page"));
        CHECK_EQ(results[0].title, std::string("Example Page"));
        CHECK_EQ(results[0].snippet, std::string("A snippet about things."));
        CHECK_EQ(results[1].url, std::string("https://second.example/"));
        CHECK_EQ(results[1].snippet, std::string("Two."));
    }
    CHECK_EQ(tools::parse_results("duckduckgo", page, 1).size(), std::size_t{1});
    tools::SearchSettings settings;
    settings.provider = "duckduckgo";
    CHECK_EQ(tools::request_url("a b", settings), std::string("https://html.duckduckgo.com/html/?q=a%20b"));
}

// ---------------------------------------------------------------------------
// EDIT and FIND: part of a file, and where in the project something is
// ---------------------------------------------------------------------------

TEST(an_edit_is_read_from_its_blocks_with_or_without_a_fence) {
    const std::optional<tools::ToolCall> call = tools::parse_tool_call(
        "I will make it blue.\nEDIT: style.css\n```css\n<<<<<<< SEARCH\n  color: red;\n=======\n"
        "  color: blue;\n>>>>>>> REPLACE\n```\n", "");
    CHECK(call.has_value() && call->kind == tools::ToolKind::Edit);
    CHECK_EQ(call->argument, std::string("style.css"));
    std::string error;
    const std::vector<tools::EditBlock> blocks = tools::parse_edit_blocks(call->content, error);
    CHECK_EQ(blocks.size(), std::size_t{1});
    CHECK_EQ(blocks[0].search, std::string("  color: red;"));
    CHECK_EQ(blocks[0].replace, std::string("  color: blue;"));

    // Two blocks, markers of another length, and an unclosed one refused.
    const std::vector<tools::EditBlock> two = tools::parse_edit_blocks(
        "<<<<< SEARCH\na\n=====\nb\n>>>>> REPLACE\n<<<<<<<<< search\nc\n=========\nd\n>>>>>>>>> replace\n", error);
    CHECK_EQ(two.size(), std::size_t{2});
    CHECK(tools::parse_edit_blocks("<<<<<<< SEARCH\na\n=======\nb\n", error).empty());
    CHECK(error.find("REPLACE") != std::string::npos);
    // Straight from SEARCH to REPLACE is the lines taken out.
    const std::vector<tools::EditBlock> cut =
        tools::parse_edit_blocks("<<<<<<< SEARCH\n32\t<script src=\"chart.js\"></script>\n>>>>>>> REPLACE\n", error);
    CHECK_EQ(cut.size(), std::size_t{1});
    const std::optional<std::string> gone =
        tools::apply_edit_blocks("<p>a</p>\n<script src=\"chart.js\"></script>\n<p>b</p>\n", cut, error);
    CHECK(gone.has_value() && *gone == "<p>a</p>\n<p>b</p>\n");
    CHECK(tools::parse_edit_blocks("just some prose", error).empty());

    // REPLACE used as the divider, as a 14B model wrote it: the lines after
    // the marker are the new ones, not a deletion and something to drop.
    const std::vector<tools::EditBlock> swapped = tools::parse_edit_blocks(
        "<<<<<<< SEARCH\nheader {\n    background-color: #4CAF50;\n}\n>>>>>>> REPLACE\n"
        "header {\n    background-color: #371a94;\n}\n\n"
        "<<<<<<< SEARCH\nsection {\n    padding: 1.5em;\n}\n>>>>>>> REPLACE\n"
        "section {\n    padding: 48px;\n}\n```\n", error);
    CHECK_EQ(swapped.size(), std::size_t{2});
    const std::optional<std::string> styled = tools::apply_edit_blocks(
        "body {\n    margin: 0;\n}\n\nheader {\n    background-color: #4CAF50;\n}\n\n"
        "section {\n    padding: 1.5em;\n}\n", swapped, error);
    CHECK(styled.has_value()
          && *styled == "body {\n    margin: 0;\n}\n\nheader {\n    background-color: #371a94;\n}\n\n"
                        "section {\n    padding: 48px;\n}\n");
    // A sentence after it is neither: refused, with the shape to use.
    CHECK(tools::parse_edit_blocks(
              "<<<<<<< SEARCH\n<script src=\"chart.js\"></script>\n>>>>>>> REPLACE\nThat takes it out.\n", error)
              .empty());
    CHECK(error.find("=======") != std::string::npos);
}

TEST(a_second_call_in_a_reply_is_named_and_not_run) {
    // gpt-oss-20b's shape: two EDITs in one reply, the second's blocks for
    // another file. They stay out of the first, and the result says so.
    const std::optional<tools::ToolCall> call = tools::parse_tool_call(
        "EDIT: app.js\n<<<<<<< SEARCH\na\n=======\nb\n>>>>>>> REPLACE\nEND EDIT\n\nEDIT: index.html\n"
        "<<<<<<< SEARCH\n50\t<script src=\"app.js\"></script>\n=======\n<script src=\"app.js\"></script>\n"
        ">>>>>>> REPLACE\n", "");
    CHECK(call.has_value() && call->argument == "app.js");
    std::string error;
    CHECK_EQ(tools::parse_edit_blocks(call->content, error).size(), std::size_t{1});
    CHECK_EQ(call->unrun, std::string("EDIT: index.html"));

    // A verb inside a block is the file's text, not a call.
    const std::optional<tools::ToolCall> doc = tools::parse_tool_call(
        "EDIT: README.md\n<<<<<<< SEARCH\nRUN: make\n=======\nRUN: make test\n>>>>>>> REPLACE\n", "");
    CHECK(doc.has_value() && doc->unrun.empty());
    CHECK_EQ(tools::parse_edit_blocks(doc->content, error).size(), std::size_t{1});

    TempDir dir;
    { std::ofstream(dir.path() / "app.js") << "let a = 1;\n"; }
    tools::WorkshopSettings settings;
    settings.enabled = true;
    settings.root    = dir.path();
    const std::optional<tools::ToolCall> reads =
        tools::parse_tool_call("READ: app.js\nREAD: index.html\n", "");
    CHECK(reads.has_value() && reads->unrun == "READ: index.html");
    const tools::ToolResult read = tools::run_tool(*reads, settings, tools::SearchSettings{}, {});
    CHECK(read.ok && read.output.find("\"READ: index.html\" after it was not run") != std::string::npos);
}

TEST(an_edit_keeps_the_file_as_it_was_around_the_change) {
    std::string error;
    // Windows line ends stay Windows line ends, the changed line too.
    const std::string crlf = "body {\r\n  margin: 0;\r\n}\r\n";
    std::optional<std::string> out = tools::apply_edit_blocks(crlf, {{"  margin: 0;", "  margin: 4px;"}}, error);
    CHECK(out.has_value() && *out == "body {\r\n  margin: 4px;\r\n}\r\n");
    out = tools::apply_edit_blocks(crlf, {{"margin: 0;", "margin: 8px;"}}, error);   // line by line
    CHECK(out.has_value() && *out == "body {\r\n  margin: 8px;\r\n}\r\n");

    // A blank last line is a line of the file.
    out = tools::apply_edit_blocks("a = 1\nb = 2\n\n", {{"b = 2", "b = 3"}}, error);
    CHECK(out.has_value() && *out == "a = 1\nb = 3\n\n");
    out = tools::apply_edit_blocks("    a = 1\n    b = 2\n\n", {{"b = 2", "b = 3"}}, error);
    CHECK(out.has_value() && *out == "    a = 1\n    b = 3\n\n");

    // Numbered SEARCH lines, and REPLACE numbered the same way: the numbers
    // are the listing's, not the file's.
    const std::string py = "def f():\n    return 1\n";
    out = tools::apply_edit_blocks(py, {{"1  def f():\n2      return 1", "1  def f():\n2      return 2"}}, error);
    CHECK(out.has_value() && *out == "def f():\n    return 2\n");
}

TEST(an_edit_applies_exactly_or_line_by_line_and_refuses_to_guess) {
    const std::string css = "body {\n  margin: 0;\n}\n.button {\n  color: red;\n  margin-left: 8px;\n}\n";
    std::string error;
    // As written.
    std::optional<std::string> out =
        tools::apply_edit_blocks(css, {{"  color: red;", "  color: blue;"}}, error);
    CHECK(out.has_value() && out->find("color: blue;") != std::string::npos);
    CHECK(out->find("color: red") == std::string::npos);

    // Copied without its indentation, as a model reading numbered lines does:
    // found line by line, and the replacement put at the file's indentation.
    out = tools::apply_edit_blocks(css, {{"margin-left: 8px;", "margin-left: 32px;"}}, error);
    CHECK(out.has_value());
    CHECK(out->find("\n  margin-left: 32px;\n") != std::string::npos);

    // Twice in the file is refused, with what to do instead.
    const std::string twice = ".a { color: red; }\n.b { color: red; }\n";
    CHECK(!tools::apply_edit_blocks(twice, {{"color: red;", "color: blue;"}}, error).has_value());
    CHECK(error.find("2 times") != std::string::npos);

    // Not there at all says to read the file again -- or, for a short one,
    // to write it whole.
    CHECK(!tools::apply_edit_blocks(css, {{"color: green;", "color: blue;"}}, error).has_value());
    CHECK(error.find("READ it again") != std::string::npos);
    CHECK(error.find("WRITE the whole file") != std::string::npos);

    // An empty SEARCH makes a file that is not there yet, and only then.
    out = tools::apply_edit_blocks("", {{"", "print('hi')"}}, error);
    CHECK(out.has_value() && *out == "print('hi')\n");
    CHECK(!tools::apply_edit_blocks(css, {{"", "x"}}, error).has_value());
}

TEST(an_edit_forgives_what_a_small_model_copies_wrong) {
    const std::string page = "<body>\n  <h1>Budget</h1>\n\n  <button id=\"add\">Add</button>\n</body>\n";
    std::string error;
    // READ's line numbers, copied with the lines.
    std::optional<std::string> out =
        tools::apply_edit_blocks(page, {{"2\t  <h1>Budget</h1>", "  <h1>My budget</h1>"}}, error);
    CHECK(out.has_value() && out->find("<h1>My budget</h1>") != std::string::npos);
    out = tools::apply_edit_blocks(page, {{"2 | <h1>Budget</h1>\n3 |\n4 | <button id=\"add\">Add</button>",
                                           "<h1>B</h1>\n<button id=\"add\" class=\"wide\">Add</button>"}}, error);
    CHECK(out.has_value() && out->find("class=\"wide\"") != std::string::npos);
    // And the numbers it copied into the lines it wrote come off them too,
    // rather than landing in the file as text.
    out = tools::apply_edit_blocks(page, {{"5\t</body>", "5\t  <p>total</p>\n6\t</body>"}}, error);
    CHECK(out.has_value() && out->find("  <p>total</p>\n</body>") != std::string::npos);
    CHECK(out.has_value() && out->find("6\t") == std::string::npos);
    // A blank line the model left out.
    out = tools::apply_edit_blocks(page, {{"<h1>Budget</h1>\n<button id=\"add\">Add</button>",
                                           "<h1>Budget</h1>\n<button id=\"add\">Plus</button>"}}, error);
    CHECK(out.has_value() && out->find(">Plus<") != std::string::npos);
    CHECK(out.has_value() && out->find("<body>") == 0);
    // A number that is the file's own is left alone: these do not count up.
    const std::string data = "10 apples\n20 pears\n";
    out = tools::apply_edit_blocks(data, {{"20 pears", "30 pears"}}, error);
    CHECK(out.has_value() && *out == "10 apples\n30 pears\n");
    out = tools::apply_edit_blocks(data, {{"  10 apples\n  20 pears", "10 apples\n25 pears"}}, error);
    CHECK(out.has_value() && *out == "10 apples\n25 pears\n");
    // Nothing matching: the nearest lines in the file are said back, numbered,
    // for the next try to copy.
    CHECK(!tools::apply_edit_blocks(page, {{"<h1>Budget</h1>\n<button id=\"plus\">Add</button>", "x"}}, error)
               .has_value());
    CHECK(error.find("nearest lines") != std::string::npos);
    CHECK(error.find("2\t  <h1>Budget</h1>") != std::string::npos);
}

TEST(an_edit_changes_the_file_on_disk_and_says_what_moved) {
    TempDir dir;
    tools::WorkshopSettings settings = everything_on(dir.path());
    std::ofstream(dir.path() / "style.css") << ".button {\n  color: red;\n}\n";
    tools::ToolCall call;
    call.kind     = tools::ToolKind::Edit;
    call.argument = "style.css";
    call.content  = "<<<<<<< SEARCH\n  color: red;\n=======\n  color: blue;\n>>>>>>> REPLACE\n";
    std::string error;
    const std::optional<std::string> preview = tools::edited_contents(call, settings, error);
    CHECK(preview.has_value() && preview->find("blue") != std::string::npos);
    const tools::ToolResult result = tools::run_tool(call, settings, {}, {});
    CHECK(result.ok);
    CHECK(result.summary.rfind("edited style.css", 0) == 0);
    CHECK(result.changed == std::vector<std::string>{"style.css"});
    std::ifstream in(dir.path() / "style.css");
    const std::string now((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK_EQ(now, std::string(".button {\n  color: blue;\n}\n"));

    // A refused edit keeps what the model wrote, for whoever reads the step.
    call.content = "<<<<<<< SEARCH\n  background: green;\n=======\n  color: blue;\n>>>>>>> REPLACE\n";
    const tools::ToolResult refused = tools::run_tool(call, settings, {}, {});
    CHECK(!refused.ok);
    CHECK(refused.detail.find("background: green;") != std::string::npos);

    // Outside the folder is refused like a WRITE is.
    call.argument = "../elsewhere.css";
    CHECK(!tools::run_tool(call, settings, {}, {}).ok);
}

TEST(find_searches_the_project_and_not_what_it_depends_on) {
    TempDir dir;
    tools::WorkshopSettings settings = everything_on(dir.path());
    std::filesystem::create_directories(dir.path() / "src");
    std::filesystem::create_directories(dir.path() / "node_modules" / "lib");
    std::ofstream(dir.path() / "style.css") << "a { color: red; }\n";
    std::ofstream(dir.path() / "src" / "app.js") << "const red = 'Color: Red';\nconsole.log(red);\n";
    std::ofstream(dir.path() / "node_modules" / "lib" / "x.css") << "b { color: red; }\n";

    tools::ToolCall call;
    call.kind     = tools::ToolKind::Find;
    call.argument = "color: red";
    tools::ToolResult result = tools::run_tool(call, settings, {}, {});
    CHECK(result.ok);
    CHECK(result.output.find("style.css:1:") != std::string::npos);
    CHECK(result.output.find("src/app.js:1:") != std::string::npos);   // whatever its case
    CHECK(result.output.find("node_modules") == std::string::npos);

    call.argument = "color: red in *.css";
    result = tools::run_tool(call, settings, {}, {});
    CHECK(result.output.find("app.js") == std::string::npos);
    CHECK(result.summary.find("1 line in 1 file") != std::string::npos);

    call.argument = "/console\\.log\\(/";
    result = tools::run_tool(call, settings, {}, {});
    CHECK(result.output.find("src/app.js:2:") != std::string::npos);

    call.argument = "nothing like this";
    CHECK(tools::run_tool(call, settings, {}, {}).output.find("Nothing in the project") != std::string::npos);
}

TEST(a_search_looks_where_it_was_told_to_and_says_what_is_not_there) {
    TempDir dir;
    std::filesystem::create_directories(dir.path() / "src" / "deep");
    { std::ofstream(dir.path() / "notes.txt") << "The meeting is on Thursday.\n"; }
    { std::ofstream(dir.path() / "src" / "app.js") << "// the meeting room\n"; }
    { std::ofstream(dir.path() / "src" / "deep" / "low.js") << "meeting();\n"; }
    { std::ofstream(dir.path() / "app.css") << "a { color: red; }\n"; }
    std::filesystem::create_directories(dir.path() / "node_modules" / "x");
    { std::ofstream(dir.path() / "node_modules" / "x" / "index.js") << "meeting\n"; }
    tools::WorkshopSettings settings;
    settings.enabled = true;
    settings.root    = dir.path();
    const auto find = [&](const std::string& argument) {
        tools::ToolCall call;
        call.kind     = tools::ToolKind::Find;
        call.argument = argument;
        return tools::run_tool(call, settings, tools::SearchSettings{}, {});
    };
    const std::string notes = "notes.txt:1: The meeting is on Thursday.\n";
    const std::string app   = "src/app.js:1: // the meeting room\n";
    const std::string low   = "src/deep/low.js:1: meeting();\n";
    // One file, however it is written.
    for (const std::string& file : {std::string("notes.txt"), std::string("./notes.txt"),
                                    (dir.path() / "notes.txt").generic_string()}) {
        CHECK_EQ(find("meeting in " + file).output, notes);
    }
    // A file is found by its name wherever it is, and a folder is all that is in it.
    CHECK_EQ(find("meeting in low.js").output, low);
    for (const std::string& folder : {std::string("src"), std::string("src/"), std::string("./src"),
                                      (dir.path() / "src").generic_string()}) {
        const std::string found = find("meeting in " + folder).output;
        CHECK(found.find(app) != std::string::npos && found.find(low) != std::string::npos);
        CHECK(found.find("notes.txt") == std::string::npos);
    }
    CHECK_EQ(find("meeting in ./src/*.js").output, app);
    // The whole project, by its own name.
    CHECK(find("meeting in ./").output.find(notes) != std::string::npos);

    // Told that nothing matches in a file that is not there, an expert says
    // that the file has nothing about it.
    const tools::ToolResult gone = find("meeting in plans.txt");
    CHECK(!gone.ok);
    CHECK_EQ(gone.summary, std::string("plans.txt does not exist"));
    CHECK_EQ(find("meeting in docs/plans.txt").summary, std::string("docs/plans.txt does not exist"));
    const tools::ToolResult none = find("meeting in *.md");
    CHECK(none.ok && none.output.find("(no file in the project matches *.md)") != std::string::npos);
    // Several at once, with commas or without, and what became of each.
    for (const std::string& list : {std::string("*.txt, *.js"), std::string("*.txt *.js"), std::string("*.{txt,js}"),
                                    std::string("notes.txt src"), std::string("`notes.txt`, src/app.js, src/deep/low.js")}) {
        const tools::ToolResult found = find("meeting in " + list);
        CHECK(found.summary.find(": 3 lines in 3 files") != std::string::npos);
        CHECK(found.output.find(" does not exist") == std::string::npos);
    }
    const tools::ToolResult some = find("meeting in notes.txt, plans.txt, *.md");
    CHECK(some.ok);
    CHECK_EQ(some.output, notes + "(plans.txt does not exist)\n(no file in the project matches *.md)\n");
    CHECK_EQ(find("meeting in plans.txt, tasks.txt").summary, std::string("plans.txt, tasks.txt do not exist"));
    // The same file fits twice and is counted once.
    CHECK_EQ(find("meeting in *.txt, notes.txt, ./notes.txt").output, notes);
    // A file with a space or a comma in its name is one file.
    { std::ofstream(dir.path() / "to do, now.txt") << "plan the meeting\n"; }
    CHECK_EQ(find("meeting in to do, now.txt").output, std::string("to do, now.txt:1: plan the meeting\n"));
    // An "in" that is the text's own.
    { std::ofstream(dir.path() / "loop.py") << "for x in items:\n"; }
    CHECK_EQ(find("for x in items").output, std::string("loop.py:1: for x in items:\n"));
    CHECK_EQ(find("for x in items in loop.py").output, std::string("loop.py:1: for x in items:\n"));
    // Too large to look in is said, and is not nothing.
    { std::ofstream(dir.path() / "big.log") << std::string(3U << 20, 'x') << " meeting\n"; }
    const tools::ToolResult big = find("meeting in big.log");
    CHECK(big.ok && big.output.find("(big.log was not looked in, being larger than 2 MB)") != std::string::npos);
    // One that is there and has no such line is told as before, and so is one
    // that is not looked in: it exists.
    const tools::ToolResult dry = find("meeting in app.css");
    CHECK(dry.ok && dry.output.find("Nothing in the project's files matches \"meeting\" in app.css") == 0);
    CHECK(find("meeting in node_modules/x/index.js").summary.find("does not exist") == std::string::npos);
    CHECK(find("meeting in node_modules").summary.find("does not exist") == std::string::npos);
}

TEST(a_glob_matches_names_anywhere_or_paths_from_the_root) {
    CHECK(tools::glob_matches("*.css", "styles/site.css"));
    CHECK(!tools::glob_matches("*.css", "styles/site.scss"));
    CHECK(tools::glob_matches("src/*.py", "src/app.py"));
    CHECK(!tools::glob_matches("src/*.py", "src/deep/app.py"));
    CHECK(tools::glob_matches("src/**/*.py", "src/deep/app.py"));
    CHECK(tools::glob_matches("src/**/*.py", "src/app.py"));
    CHECK(tools::glob_matches("README.?d", "README.md"));
    // Braces are either of what is in them; without a comma, just braces.
    CHECK(tools::glob_matches("*.{ts,tsx}", "app/page.tsx"));
    CHECK(tools::glob_matches("src/**/*.{ts,tsx}", "src/a/b.ts"));
    CHECK(!tools::glob_matches("*.{ts,tsx}", "app/page.js"));
    CHECK(tools::glob_matches("{x}.txt", "{x}.txt"));
    CHECK(tools::glob_matches("app/[id]/*.tsx", "app/[id]/page.tsx"));
}

TEST(the_instructions_teach_edit_and_find_and_the_example_parses) {
    TempDir dir;
    const std::string text = tools::workshop_instructions(everything_on(dir.path()));
    CHECK(text.find("EDIT: <file>") != std::string::npos);
    CHECK(text.find("FIND: <text>") != std::string::npos);
    // The worked example is itself a call the parser reads.
    const std::size_t at = text.find("EDIT: style.css");
    CHECK(at != std::string::npos);
    const std::optional<tools::ToolCall> example = tools::parse_tool_call(text.substr(at), "");
    CHECK(example.has_value() && example->kind == tools::ToolKind::Edit);
    std::string error;
    CHECK_EQ(tools::parse_edit_blocks(example->content, error).size(), std::size_t{1});
}

TEST(the_instructions_say_a_write_line_holds_the_path_alone_and_the_example_parses) {
    TempDir dir;
    const std::string text = tools::workshop_instructions(everything_on(dir.path()));
    CHECK(text.find("WRITE: <path>") != std::string::npos);
    CHECK(text.find("the file's path and nothing else") != std::string::npos);
    const std::size_t at = text.find("WRITE: src/calc.py");
    CHECK(at != std::string::npos);
    const std::optional<tools::ToolCall> example = tools::parse_tool_call(text.substr(at), "");
    CHECK(example.has_value() && example->kind == tools::ToolKind::Write);
    CHECK(example.has_value() && example->argument == "src/calc.py");
}

TEST(render_draws_a_page_into_a_pdf_and_a_picture) {
    if (tools::browser_here().empty()) {
        std::printf("      (no browser on this machine; skipped)\n");
        return;
    }
    TempDir dir;
    tools::WorkshopSettings settings = everything_on(dir.path());
    std::ofstream(dir.path() / "report.html")
        << "<html><body style='font:32px sans-serif'><h1>Net revenue</h1><p>3,150</p></body></html>";
    tools::ToolCall call;
    call.kind     = tools::ToolKind::Render;
    call.argument = "report.html to out/report.pdf";
    tools::ToolResult result = tools::run_tool(call, settings, {}, {});
    CHECK(result.ok);
    if (!result.ok) {
        std::printf("      %s\n", result.output.c_str());
    }
    std::ifstream pdf(dir.path() / "out" / "report.pdf", std::ios::binary);
    std::string head(5, '\0');
    pdf.read(head.data(), 5);
    CHECK_EQ(head, std::string("%PDF-"));

    call.argument = "report.html -> shot.png at 640x360";
    result = tools::run_tool(call, settings, {}, {});
    CHECK(result.ok);
    CHECK(result.changed == std::vector<std::string>{"shot.png"});
    CHECK(!result.pictures.empty());

    // Several at once, as agents of a build or runs of these tests on one
    // machine draw: each browser has a profile of its own. They shared one,
    // and a browser that met another's lock on it aborted, having drawn
    // nothing ("the browser drew nothing"). Three at once lost one of them
    // in 10 of 10 tries with the shared folder; two in 9 of 10.
    const std::vector<std::string> outputs{"many/one.pdf", "many/two.png at 640x360", "many/three.png at 320x200"};
    std::vector<tools::ToolResult> drawn(outputs.size());
    std::vector<std::thread> drawing;
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        drawing.emplace_back([&, i] {
            tools::ToolCall again = call;
            again.argument = "report.html to " + outputs[i];
            drawn[i] = tools::run_tool(again, settings, {}, {});
        });
    }
    for (std::thread& one : drawing) {
        one.join();
    }
    for (const tools::ToolResult& one : drawn) {
        CHECK(one.ok);
        if (!one.ok) {
            std::printf("      %s\n", one.output.c_str());
        }
    }

    // Where it goes and what it is are checked before the browser starts.
    call.argument = "report.html to ../away.pdf";
    CHECK(!tools::run_tool(call, settings, {}, {}).ok);
    call.argument = "report.html to report.docx";
    CHECK(!tools::run_tool(call, settings, {}, {}).ok);
}

TEST(an_action_after_a_note_is_the_call_and_a_note_alone_is_a_note) {
    const std::optional<tools::ToolCall> both = tools::parse_tool_call(
        "NOTE: starting task 1\nWRITE: index.html\n```\n<p>hi</p>\n```", "");
    CHECK(both.has_value() && both->kind == tools::ToolKind::Write);
    CHECK_EQ(both->argument, std::string("index.html"));
    CHECK_EQ(both->content, std::string("<p>hi</p>"));
    const std::optional<tools::ToolCall> alone = tools::parse_tool_call("NOTE: thinking it over", "");
    CHECK(alone.has_value() && alone->kind == tools::ToolKind::Note);
}
