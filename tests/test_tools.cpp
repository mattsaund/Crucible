// SPDX-License-Identifier: MIT
//
// The tools an expert can reach: the workshop sandbox, web search, and the
// subprocess primitive underneath both.
#include "test_helpers.hpp"

#include <atomic>
#include <chrono>
#include <system_error>

#include "crucible/tools/native_tools.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/platform.hpp"

// ---------------------------------------------------------------------------
// The workshop
// ---------------------------------------------------------------------------

namespace {

tools::WorkshopSettings workshop_at(const std::filesystem::path& root) {
    tools::WorkshopSettings settings;
    settings.enabled = true;
    settings.root    = root;
    return settings;
}

tools::ToolResult do_call(const tools::ToolCall& call, const tools::WorkshopSettings& settings) {
    return tools::run_tool(call, settings, tools::SearchSettings{}, {});
}

}  // namespace

TEST(a_tool_call_is_a_verb_at_the_start_of_a_line) {
    const std::optional<tools::ToolCall> call =
        tools::parse_tool_call("Let me look.\nREAD: src/main.cpp\n", "");
    CHECK(call.has_value());
    if (!call) {
        return;
    }
    CHECK(call->kind == tools::ToolKind::Read);
    CHECK_EQ(call->argument, std::string("src/main.cpp"));
}

TEST(a_verb_in_the_middle_of_a_sentence_is_prose_not_a_call) {
    // An expert explaining a command must not thereby execute it. This is the
    // difference between a coding assistant and a program that runs whatever
    // appears in its own output.
    CHECK(!tools::parse_tool_call("You could just RUN: make clean here.", "").has_value());
    CHECK(!tools::parse_tool_call("The output said ERROR: RUN: failed", "").has_value());
}

TEST(a_write_body_is_taken_from_a_fence_a_sentinel_or_the_rest) {
    const auto body = [](const char* reply) {
        const std::optional<tools::ToolCall> call = tools::parse_tool_call(reply, "");
        return call ? call->content : std::string("<none>");
    };

    // A fence is what a model reaches for by reflex, whatever it was told.
    CHECK_EQ(body("WRITE: a.py\n```python\nprint(1)\nprint(2)\n```\n"),
             std::string("print(1)\nprint(2)"));
    // The explicit sentinel, for a model that followed the letter of it.
    CHECK_EQ(body("WRITE: a.py\n<<<\nprint(1)\n>>>\n"), std::string("print(1)"));
    // And neither: everything up to the next verb.
    CHECK_EQ(body("WRITE: a.py\nprint(1)\nDONE: wrote it\n"), std::string("print(1)"));

    // A file with fences of its own: the body ended at the README's ```bash
    // and half the file was written, as if that were all of it.
    CHECK_EQ(body("WRITE: README.md\n```\n# Todo\n```bash\nnpm install\n```\nMore.\n```\n"),
             std::string("# Todo\n```bash\nnpm install\n```\nMore."));
    CHECK_EQ(body("WRITE: README.md\n````markdown\nA\n```\nB\n```\n````\nafter"),
             std::string("A\n```\nB\n```"));
    CHECK_EQ(body("WRITE: a.md\n~~~\n```js\nx\n```\n~~~\n"), std::string("```js\nx\n```"));

    // A block of its own with no language named, a haiku shown in a README:
    // its bare opening fence reads as the body's end. The reply ends on the
    // body's own closing fence, and that is the end, whatever came between.
    CHECK_EQ(body("WRITE: README.md\n```\n# Haiku\n\n## The Haiku\n\n```\nRed leaves fall,\n```\n\n"
                  "## Imagery\nWarm.\n```\n"),
             std::string("# Haiku\n\n## The Haiku\n\n```\nRed leaves fall,\n```\n\n## Imagery\nWarm."));
    CHECK_EQ(body("WRITE: a.md\nText\n"), std::string("Text"));
    CHECK_EQ(body("WRITE: a.md\n```\nText\n```\ncode\n```\n```\n"), std::string("Text\n```\ncode\n```"));
    // The same with the body's own last fence left off, as GPT OSS leaves it:
    // the block's two fences are a pair, and the body runs to the end.
    CHECK_EQ(body("WRITE: README.md\n```\n# Haiku\nThe haiku is:\n\n```\nRed leaves\n```\n\nWarm."),
             std::string("# Haiku\nThe haiku is:\n\n```\nRed leaves\n```\n\nWarm."));
    CHECK_EQ(body("WRITE: a.txt\n```\nabc\ndef"), std::string("abc\ndef"));
    // Words after the body's end, and a block of a named language after
    // them, are not the file's.
    CHECK_EQ(body("WRITE: a.txt\n```\nabc\n```\nThen run it:\n```bash\nnode a.js\n```\n"), std::string("abc"));
}

TEST(a_file_made_on_windows_keeps_its_line_ends_when_it_is_written_again) {
    const TempDir dir;
    tools::WorkshopSettings settings;
    settings.enabled = true;
    settings.root    = dir.path();
    const auto holds = [&dir](const char* name) {
        std::ifstream in(dir.path() / name, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    { std::ofstream(dir.path() / "a.txt", std::ios::binary) << "one\r\ntwo\r\n"; }
    tools::ToolCall call;
    call.kind     = tools::ToolKind::Write;
    call.argument = "a.txt";
    call.content  = "one\ntwo";
    CHECK_EQ(tools::run_tool(call, settings, {}, {}).summary, std::string("a.txt  unchanged"));

    // One line of it changed is one line changed.
    call.content = "one\nthree";
    CHECK_EQ(tools::run_tool(call, settings, {}, {}).summary, std::string("updated a.txt  +1 -1"));
    CHECK_EQ(holds("a.txt"), std::string("one\r\nthree\r\n"));

    // And written with Windows' own ends it is not given them twice.
    call.content = "one\r\nfour\r\n";
    CHECK(tools::run_tool(call, settings, {}, {}).ok);
    CHECK_EQ(holds("a.txt"), std::string("one\r\nfour\r\n"));

    // A file with the usual ones keeps those, and a new one has them.
    { std::ofstream(dir.path() / "b.txt", std::ios::binary) << "one\n"; }
    call.argument = "b.txt";
    call.content  = "two";
    CHECK(tools::run_tool(call, settings, {}, {}).ok);
    CHECK_EQ(holds("b.txt"), std::string("two\n"));
    call.argument = "c.txt";
    CHECK(tools::run_tool(call, settings, {}, {}).ok);
    CHECK_EQ(holds("c.txt"), std::string("two\n"));
}

TEST(a_file_written_as_it_already_is_was_not_changed) {
    const TempDir dir;
    tools::WorkshopSettings settings;
    settings.enabled = true;
    settings.root    = dir.path();
    { std::ofstream(dir.path() / "a.txt", std::ios::binary) << "one\ntwo\n"; }
    const auto written = std::filesystem::last_write_time(dir.path() / "a.txt");
    tools::ToolCall call;
    call.kind     = tools::ToolKind::Write;
    call.argument = "a.txt";
    call.content  = "one\ntwo";
    tools::ToolResult result = tools::run_tool(call, settings, {}, {});
    CHECK(result.ok);
    CHECK(result.changed.empty());
    CHECK_EQ(result.summary, std::string("a.txt  unchanged"));
    CHECK(result.output.find("nothing was changed") != std::string::npos);

    // Nor by an edit that puts back what it takes out, which is told so with
    // what the file still says. "It has that already" was read as put right.
    call.kind    = tools::ToolKind::Edit;
    call.content = "<<<<<<< SEARCH\ntwo\n=======\ntwo\n>>>>>>> REPLACE\n";
    result = tools::run_tool(call, settings, {}, {});
    CHECK(result.ok);
    CHECK(result.changed.empty());
    CHECK_EQ(result.summary, std::string("a.txt  unchanged"));
    CHECK(result.output.find("a.txt still says:\n2\ttwo\nIf that is not what was asked for") != std::string::npos);
    CHECK(std::filesystem::last_write_time(dir.path() / "a.txt") == written);

    // Nor by one that takes out all it says and puts nothing in its place,
    // which is how a small model spoiled a file it was asked to look over.
    for (const char* nothing : {"", "  \n"}) {
        call.content = std::string("<<<<<<< SEARCH\none\ntwo\n=======\n") + nothing + "\n>>>>>>> REPLACE\n";
        result = tools::run_tool(call, settings, {}, {});
        CHECK(!result.ok);
        CHECK(result.changed.empty());
        CHECK_EQ(result.summary, std::string("that edit would leave a.txt with nothing in it, so it was not made"));
        CHECK(result.output.find("a.txt still says:\n1\tone\n2\ttwo\nIf that is what was asked for, leave it") != std::string::npos);
    }
    CHECK(std::filesystem::last_write_time(dir.path() / "a.txt") == written);
    // A line of it may go, and an empty file may be filled.
    std::ofstream(dir.path() / "c.txt") << "one\ntwo\n";
    call.argument = "c.txt";
    call.content  = "<<<<<<< SEARCH\ntwo\n=======\n>>>>>>> REPLACE\n";
    CHECK_EQ(tools::run_tool(call, settings, {}, {}).changed.size(), std::size_t{1});
    call.argument = "a.txt";

    // One letter off is a change, and so is a file that was not there.
    call.kind    = tools::ToolKind::Write;
    call.content = "one\nTwo";
    CHECK_EQ(tools::run_tool(call, settings, {}, {}).changed.size(), std::size_t{1});
    call.argument = "b.txt";
    CHECK_EQ(tools::run_tool(call, settings, {}, {}).changed.size(), std::size_t{1});
}

TEST(a_write_that_holds_an_edits_blocks_is_an_edit) {
    const TempDir dir;
    tools::WorkshopSettings settings;
    settings.enabled = true;
    settings.root    = dir.path();
    const auto put = [&dir](const char* name, const char* text) { std::ofstream(dir.path() / name) << text; };
    const auto holds = [&dir](const char* name) {
        std::ifstream in(dir.path() / name);
        std::ostringstream text;
        text << in.rdbuf();
        return text.str();
    };
    const auto run = [&settings](const std::string& reply) {
        const std::optional<tools::ToolCall> call = tools::parse_tool_call(reply, "");
        return call ? tools::run_tool(*call, settings, {}, {}) : tools::ToolResult{};
    };

    // As the smaller LFM2 writes one in seven of its files. Each used to go in
    // whole, markers and all.
    put("style.css", "body {}\nh1 { color: #333; }\n");
    tools::ToolResult result = run("WRITE: style.css  \n<<<<<<< SEARCH  \nh1 { color: #333; }  \n=======\n"
                                   "h1 { color: blue; }\n>>>>>>> REPLACE\n");
    CHECK(result.ok);
    CHECK_EQ(result.summary.substr(0, 16), std::string("edited style.css"));
    CHECK_EQ(holds("style.css"), std::string("body {}\nh1 { color: blue; }\n"));
    // In a fence, with the last marker as the divider, and with git's own.
    CHECK(run("WRITE: style.css\n```css\n<<<<<<< SEARCH\nbody {}\nh1 { color: blue; }\n>>>>>>> REPLACE\n"
              "body {}\nh1 { color: navy; }\n```\n").ok);
    CHECK_EQ(holds("style.css"), std::string("body {}\nh1 { color: navy; }\n"));
    CHECK(run("WRITE: style.css\n<<<<<<< HEAD\nh1 { color: navy; }\n=======\nh1 { color: red; }\n>>>>>>>\n").ok);
    CHECK_EQ(holds("style.css"), std::string("body {}\nh1 { color: red; }\n"));
    // Lines that are not in it change nothing, and it is said.
    result = run("WRITE: style.css\n<<<<<<< SEARCH\nh2 {}\n=======\nh2 { color: red; }\n>>>>>>> REPLACE\n");
    CHECK(!result.ok);
    CHECK(result.output.find("not in the file") != std::string::npos);
    CHECK_EQ(holds("style.css"), std::string("body {}\nh1 { color: red; }\n"));

    // With no such file, or an empty one, it is what the lines were to become,
    // or the lines when that is all there is.
    CHECK(run("WRITE: poem.txt\n<<<<<<< SEARCH\nLeaves fall.\n=======\nLeaves fall slowly.\n>>>>>>> REPLACE\n").ok);
    CHECK_EQ(holds("poem.txt"), std::string("Leaves fall slowly.\n"));
    put("note.txt", "\n");
    CHECK(run("WRITE: note.txt\n<<<<<<< SEARCH\nIt says hi.\n>>>>>>> REPLACE\n").ok);
    CHECK_EQ(holds("note.txt"), std::string("It says hi.\n"));

    // A model that calls tools in its own format does it as well.
    std::string why;
    const std::optional<tools::ToolCall> native = tools::call_from_native(
        "write_file", R"({"path": "style.css", "content": "<<<<<<< SEARCH\nbody {}\n=======\nbody { margin: 0; }\n>>>>>>> REPLACE"})", why);
    CHECK(native.has_value() && tools::run_tool(*native, settings, {}, {}).ok);
    CHECK_EQ(holds("style.css"), std::string("body { margin: 0; }\nh1 { color: red; }\n"));

    // Only the file's name over the blocks, as other tools have it.
    const std::optional<tools::ToolCall> named = tools::parse_tool_call(
        "I will make it blue.\n\n**style.css**\n```\n<<<<<<< SEARCH\na\n=======\nb\n>>>>>>> REPLACE\n```\n", "");
    CHECK(named.has_value());
    CHECK(named->kind == tools::ToolKind::Edit);
    CHECK_EQ(named->argument, std::string("style.css"));
    // And over anything else it is a name.
    CHECK(!tools::parse_tool_call("**style.css**\n```\nbody {}\n```\n", "").has_value());
}

TEST(a_merge_conflict_can_be_taken_out_with_an_edit) {
    std::string error;
    const std::string file = "a = 0\n<<<<<<< HEAD\nx = 1\n=======\nx = 2\n>>>>>>> feature\nb = 0\n";
    const std::vector<tools::EditBlock> blocks = tools::parse_edit_blocks(
        "<<<<<<< SEARCH\n<<<<<<< HEAD\nx = 1\n=======\nx = 2\n>>>>>>> feature\n=======\nx = 2\n>>>>>>> REPLACE\n", error);
    CHECK_EQ(error, std::string());
    CHECK_EQ(blocks.size(), std::size_t{1});
    const std::optional<std::string> after = tools::apply_edit_blocks(file, blocks, error);
    CHECK(after.has_value());
    CHECK_EQ(after.value_or(""), std::string("a = 0\nx = 2\nb = 0\n"));
}

TEST(line_numbers_read_shows_do_not_go_into_the_file) {
    const TempDir dir;
    tools::WorkshopSettings settings;
    settings.enabled = true;
    settings.root    = dir.path();
    { std::ofstream(dir.path() / "README.md") << "# Budget\n\nFor income.\n"; }
    const auto meant = [&settings](const char* name, const char* content) {
        tools::ToolCall call;
        call.kind     = tools::ToolKind::Write;
        call.argument = name;
        call.content  = content;
        return tools::as_meant(call, settings).content;
    };
    // The line it added counts on from the ones that were there.
    CHECK_EQ(meant("README.md", "1\t# Budget  \n2\t\n3\tFor income.\n4\thello.txt says hi."),
             std::string("# Budget  \n\nFor income.\nhello.txt says hi."));
    // The first one changed, and only one of them with its number.
    CHECK_EQ(meant("README.md", "1\t# Money\n2\t\n3\tFor income.\n"), std::string("# Money\n\nFor income.\n"));
    CHECK_EQ(meant("README.md", "# Budget\n3\tFor income.\n"), std::string("# Budget\nFor income.\n"));
    // Under the line READ starts with, whatever has become of the lines, and
    // that line goes with them. Llama 3.1 8B did it to a file it had changed.
    CHECK_EQ(meant("README.md", "README.md:\n1\t# Budget\n2\t\n3\tFor income."), std::string("# Budget\n\nFor income."));
    CHECK_EQ(meant("README.md", "README.md:\n1\t# Money\n2\tOut\n"), std::string("# Money\nOut\n"));
    CHECK_EQ(meant("README.md", "README.md:\n1\tREADME.md:\n2\t# Money\n"), std::string("README.md:\n# Money\n"));
    for (const char* const own : {"README.md:\nFor income.\n", "Notes.md:\n1\tpear\n", "README.md:\n"}) {
        CHECK_EQ(meant("README.md", own), std::string(own));
    }
    // A table of its own numbers, in that file or in a new one, is left alone.
    for (const char* name : {"README.md", "data.tsv"}) {
        CHECK_EQ(meant(name, "1\tpear\n2\tplum\n"), std::string("1\tpear\n2\tplum\n"));
    }
}

TEST(a_render_is_read_the_way_small_models_write_one) {
    const auto reads = [](std::string_view words, std::string_view page, std::string_view file, int width = 1280,
                          int height = 800) {
        const tools::Drawing drawing = tools::read_render(words);
        CHECK_EQ(drawing.page, std::string(page));
        CHECK_EQ(drawing.file, std::string(file));
        CHECK_EQ(drawing.width, width);
        CHECK_EQ(drawing.height, height);
    };
    reads("index.html to page.png", "index.html", "page.png");
    reads("index.html to page.png at 640x480", "index.html", "page.png", 640, 480);
    reads("docs/a b.html -> out/a b.pdf", "docs/a b.html", "out/a b.pdf");
    // All of these are lines LFM2 and Granite wrote.
    reads("index.html \xE2\x86\x92 budget.pdf", "index.html", "budget.pdf");
    reads("preview.html to preview.html.png (1280x720)", "preview.html", "preview.html.png", 1280, 720);
    reads("index.html --pdf -o net_total.pdf", "index.html", "net_total.pdf");
    reads("index.html -- 1024x768", "index.html", "index.html.png", 1024, 768);
    reads("p1,1024x768", "p1", "p1.png", 1024, 768);
    reads("poem.html 1280x800", "poem.html", "poem.html.png");
    reads("src/index.html", "src/index.html", "src/index.html.png");
    reads("https://example.com/a", "https://example.com/a", "page.png");
    // Only the file, so which page is still to be said.
    reads("report.pdf", "", "report.pdf");
    reads("", "", "");
    const TempDir           dir;
    tools::WorkshopSettings settings;
    settings.enabled = true;
    settings.root    = dir.path();
    tools::ToolCall call;
    call.kind     = tools::ToolKind::Render;
    call.argument = "report.pdf";
    const tools::ToolResult told = tools::run_tool(call, settings, {}, {});
    CHECK(!told.ok);
    CHECK(told.summary.find("<page> to report.pdf") != std::string::npos);
    call.argument = "summary.html";
    CHECK_EQ(tools::run_tool(call, settings, {}, {}).summary, std::string("summary.html is not a file in the project"));
}

TEST(what_a_reply_writes_out_after_asking_for_it_is_made_up) {
    // Where the reply ends: at the call, whatever is between the two.
    const auto call = [](std::string_view answer) {
        const std::size_t at = tools::makes_up_what_it_asked_for(answer);
        return at == std::string_view::npos ? std::string("no") : std::string(answer.substr(0, at));
    };
    // With READ's own numbers, as it was shown a file before.
    CHECK_EQ(call("READ: app.js\n1\t"), std::string("READ: app.js"));
    CHECK_EQ(call("Let me look.\nREAD: app.js 20-40\n\n20\tfunction"), std::string("Let me look.\nREAD: app.js 20-40"));
    // In a fence, which is how Phi 4 Mini follows every call it makes.
    CHECK_EQ(call("READ: app.js\n```\nlet gross = 1000;\n```"), std::string("READ: app.js"));
    CHECK_EQ(call("READ: app.js\n```js\n   1\tconst a = 1;"), std::string("READ: app.js"));
    CHECK_EQ(call("FIND: Total in app.js\n\n```\ngross: 7650\n"), std::string("FIND: Total in app.js"));
    CHECK_EQ(call("LIST: .\n```\napp.js"), std::string("LIST: ."));
    CHECK_EQ(call("READ: notes.md\n```\n`net` is"), std::string("READ: notes.md"));
    // Not before there is any of it, nor past the line after the call.
    for (const char* not_yet : {"READ: app.js", "READ: app.js\n", "READ: app.js\n1", "READ: app.js\n```", "READ: app.js\n```js\n",
                                "READ: app.js\nIt has:\n1\tpear", "READ: app.js\n\nThen the fix:\n```js\nlet a;"}) {
        CHECK_EQ(call(not_yet), std::string("no"));
    }
    // A call in a fence of its own, whose end is what follows it.
    CHECK_EQ(call("```\nREAD: app.js\n```\nThat shows where it is."), std::string("no"));
    CHECK_EQ(call("```\nREAD: app.js\nREAD: b.js\n```"), std::string("no"));
    // A listing that is the answer, a file's own contents, a command's lines.
    for (const char* other : {"1\tpear", "The rows are:\n1\tpear", "WRITE: rows.tsv\n```\n1\tpear", "WRITE: a.js\n```\nlet a;",
                              "PYTHON:\n```python\nprint(1)", "RUN: node a.js\n```\n3\n```"}) {
        CHECK_EQ(call(other), std::string("no"));
    }
    // The whole of it in one piece, and only what a piece added.
    const std::string whole = "READ: app.js\n1\tconst a = 1;\n2\tconst b = 2;\n";
    CHECK_EQ(call(whole), std::string("READ: app.js"));
    CHECK(tools::makes_up_what_it_asked_for(whole, whole.size() - 4) == std::string_view::npos);
    CHECK(tools::makes_up_what_it_asked_for(whole, std::string_view("READ: app.js\n1").size()) != std::string_view::npos);
}

TEST(a_sentence_after_a_verb_with_nothing_to_act_on_is_an_answer) {
    const auto kind = [](const char* reply) {
        const std::optional<tools::ToolCall> call = tools::parse_tool_call(reply, "");
        return call ? std::string(tools::tool_kind_name(call->kind)) : std::string("none");
    };
    // How LFM2 reports the edit it has just made, and says it is finished.
    CHECK_EQ(kind("EDIT: Added a short note about the budget summary to README.md."), std::string("none"));
    CHECK_EQ(kind("EDIT: Added the note.\n"), std::string("none"));
    CHECK_EQ(kind("WRITE: I have updated the file and checked it.\n\nOpen index.html to see it."), std::string("none"));
    CHECK_EQ(kind("STOP: No further action needed, the request is complete."), std::string("none"));
    CHECK_EQ(kind("LOGS: style.css successfully replaced with the new one."), std::string("none"));
    // What it says next may be a call all the same.
    CHECK_EQ(kind("LOGS: style.css was written with the new rules.\nREAD: app.js"), std::string("read"));
    // A path that went wrong, with what goes in the file, is a call to be told about.
    CHECK_EQ(kind("EDIT: the heading in style.css is made blue\n<<<<<<< SEARCH\na\n=======\nb\n>>>>>>> REPLACE"),
             std::string("edit"));
    CHECK_EQ(kind("WRITE: a page for the tips you asked about.\n```\n<h1>Tips</h1>\n```"), std::string("write"));
    CHECK_EQ(kind("WRITE: the file index.html\n<h1>Tips</h1>"), std::string("write"));
    CHECK_EQ(kind("STOP: p1"), std::string("stop"));
    CHECK_EQ(kind("LOGS: p1"), std::string("logs"));
}

TEST(a_file_that_is_listed_is_read) {
    const TempDir dir;
    tools::WorkshopSettings settings;
    settings.enabled = true;
    settings.root    = dir.path();
    { std::ofstream(dir.path() / "app.js") << "let a = 1;\n"; }
    tools::ToolCall call;
    call.kind     = tools::ToolKind::List;
    call.argument = "app.js";
    const tools::ToolResult result = tools::run_tool(call, settings, {}, {});
    CHECK(result.ok);
    CHECK_EQ(result.summary, std::string("read app.js"));
    CHECK(result.output.find("let a = 1;") != std::string::npos);
    call.argument = "app.ts";
    const tools::ToolResult missing = tools::run_tool(call, settings, {}, {});
    CHECK(!missing.ok);
    CHECK(missing.output.find("does not exist") != std::string::npos);
}

TEST(an_edit_that_is_the_whole_file_again_is_taken_as_one) {
    const TempDir dir;
    tools::WorkshopSettings settings;
    settings.enabled = true;
    settings.root    = dir.path();
    const std::string page = "<h1>Budget</h1>\n<form></form>\n<table></table>\n<p>One</p>\n";
    { std::ofstream(dir.path() / "index.html") << page; }
    tools::ToolCall call;
    call.kind     = tools::ToolKind::Edit;
    call.argument = "index.html";

    // Most of the file is there, with the change in it.
    std::string error;
    call.content = "```html\n<h1 class=\"blue\">Budget</h1>\n<form></form>\n<table></table>\n<p>One</p>\n```\n";
    std::optional<std::string> after = tools::edited_contents(call, settings, error);
    CHECK(after.has_value());
    CHECK_EQ(after.value_or(""), std::string("<h1 class=\"blue\">Budget</h1>\n<form></form>\n<table></table>\n<p>One</p>\n"));
    CHECK_EQ(error, std::string());

    // A part of one says nothing about where it goes, and two blocks nothing
    // about which of them it is.
    for (const char* body : {"```html\n<h1 class=\"blue\">Budget</h1>\n```\n",
                             "```html\n<h1>Budget</h1>\n<form></form>\n<table></table>\n```\nor\n```\n<p>One</p>\n```\n",
                             "<h1>Budget</h1>\n<form></form>\n<table></table>\n<p>One</p>\n"}) {
        call.content = body;
        CHECK(!tools::edited_contents(call, settings, error).has_value());
        CHECK(error.find("SEARCH/REPLACE") != std::string::npos);
    }

    // A page from its first tag to its last is all of one, however little it
    // has in common with the page that is there. Over anything but a page it
    // says nothing about where it goes.
    const std::string whole = "<!DOCTYPE html>\n<html>\n<body>Another one</body>\n</html>\n";
    call.content = "```html\n" + whole + "```\n";
    { std::ofstream(dir.path() / "index.html") << "<!doctype html>\n<html lang=\"en\">\n" + page; }
    CHECK_EQ(tools::edited_contents(call, settings, error).value_or(""), whole);
    call.content = "```html\n<!DOCTYPE html>\n<html>\n<body>And the rest as it was\n```\n";
    CHECK(!tools::edited_contents(call, settings, error).has_value());
    call.content = "```html\n" + whole + "```\n";
    { std::ofstream(dir.path() / "app.js") << "let a = 1;\nlet b = 2;\n"; }
    call.argument = "app.js";
    CHECK(!tools::edited_contents(call, settings, error).has_value());

    // A file that is not there yet is made of it.
    call.argument = "new.css";
    call.content  = "```css\nh1 { color: blue; }\n```\n";
    CHECK_EQ(tools::edited_contents(call, settings, error).value_or(""), std::string("h1 { color: blue; }\n"));
}

TEST(an_edit_with_its_markers_a_little_off_is_still_read) {
    std::string error;
    // "<<<<<<< REPLACE" where the ======= goes, and the block's fence closing it.
    std::vector<tools::EditBlock> blocks = tools::parse_edit_blocks(
        "<<<<<<< SEARCH  \n<b>1</b>\n<<<<<<< REPLACE  \n<b>2</b>\n```  \nADD: a class to it.\n", error);
    CHECK_EQ(error, std::string());
    CHECK_EQ(blocks.size(), std::size_t{1});
    CHECK_EQ(blocks[0].search, std::string("<b>1</b>"));
    CHECK_EQ(blocks[0].replace, std::string("<b>2</b>"));

    // With the last marker there, the same.
    blocks = tools::parse_edit_blocks("<<<<<<< SEARCH\na\n<<<<<<< REPLACE\nb\n>>>>>>> REPLACE\n", error);
    CHECK_EQ(blocks.size(), std::size_t{1});
    CHECK_EQ(blocks[0].replace, std::string("b"));

    // Nothing says where the new lines end: refused, not guessed at. Nor is it
    // when a fence is the start of one, or there are more than one.
    for (const char* body : {"<<<<<<< SEARCH\na\n=======\nb\nThat makes it b.\n",
                             "<<<<<<< SEARCH\na\n=======\nb\n```js\nc\n",
                             "<<<<<<< SEARCH\na\n=======\n```\nb\n```\nThat makes it b.\n"}) {
        CHECK(tools::parse_edit_blocks(body, error).empty());
        CHECK(error.find(">>>>>>> REPLACE") != std::string::npos);
    }
}

TEST(two_files_in_one_reply_are_not_written_into_the_first) {
    const auto read = [](const char* reply) {
        const std::optional<tools::ToolCall> call = tools::parse_tool_call(reply, "");
        return call ? call->argument + "|" + call->content + "|" + call->unrun : std::string("<none>");
    };
    // As LFM2 writes them when it is asked for two: the first file held the
    // second one's call and all of it, since the fences pair up just as well.
    CHECK_EQ(read("WRITE: a.py\n```\nx = 1\n```\n\nWRITE: poem.md\n```\nRoses\n```\n"),
             std::string("a.py|x = 1|WRITE: poem.md"));
    CHECK_EQ(read("WRITE: a.py\n```\nx = 1\n```\nAnd the poem:\n\nWRITE: poem.md\n```markdown\nRoses\n```\n"),
             std::string("a.py|x = 1|WRITE: poem.md"));
    // With only its name over the second, which is no call until it has a verb.
    CHECK_EQ(read("WRITE: a.py\n```\nx = 1\n```\n\nREADME.md\n```\nIt is x.\n```\n"),
             std::string("a.py|x = 1|WRITE: README.md"));
    CHECK_EQ(read("WRITE: a.py\n```\nx = 1\n```\n\n**README.md**:\n\n```\nIt is x.\n```\n"),
             std::string("a.py|x = 1|WRITE: README.md"));
    // With nothing over the second at all, and with a block in the code's own
    // comment, which is the code's.
    CHECK_EQ(read("WRITE: a.py\n```python\nx = 1\n```\n\n```\nRoses\n```\n"), std::string("a.py|x = 1|"));
    CHECK_EQ(read("WRITE: a.py\n```\ndef f():\n    \"\"\"Use:\n\n    ```\n    f()\n    ```\n    \"\"\"\n```\nDone.\n"),
             std::string("a.py|def f():\n    \"\"\"Use:\n\n    ```\n    f()\n    ```\n    \"\"\"|"));
    // A command to try it with, and what it should print.
    CHECK_EQ(read("WRITE: a.py\n```\nprint(1)\n```\nRUN: python a.py\n```\n1\n```\n"),
             std::string("a.py|print(1)|RUN: python a.py"));
    // The first a file with a block of its own in it, all of which is its.
    CHECK_EQ(read("WRITE: README.md\n```\n# Haiku\n```\nRed leaves\n```\nWarm.\n```\nWRITE: a.py\n```\nx\n```\n"),
             std::string("README.md|# Haiku\n```\nRed leaves\n```\nWarm.|WRITE: a.py"));
    // The first one's last fence left off.
    CHECK_EQ(read("WRITE: a.py\n```\nx = 1\n\nWRITE: b.py\n```\ny = 2\n```\n"),
             std::string("a.py|x = 1\n|WRITE: b.py"));

    // Still one file: a README that shows a file's name in a block of its own,
    // or heads a block with one, and a note among its lines.
    CHECK_EQ(read("WRITE: README.md\n```\nIt writes:\n```\nout.txt\n```\nThat is all.\n```\n"),
             std::string("README.md|It writes:\n```\nout.txt\n```\nThat is all.|"));
    CHECK_EQ(read("WRITE: README.md\n```\n# Use\n```\nnpm start\n```\nNOTE: needs Node.\n```\n"),
             std::string("README.md|# Use\n```\nnpm start\n```\nNOTE: needs Node.|"));
}

TEST(a_reply_that_says_something_is_answering_not_calling_a_tool) {
    // Same rule the search tool follows. The reasoning channel is only read
    // when there is nothing for the user, or a programming expert showing you
    // a shell command would run it.
    CHECK(!tools::parse_tool_call("Here is what I would do.", "RUN: rm -rf /").has_value());

    const std::optional<tools::ToolCall> call = tools::parse_tool_call("", "RUN: ls");
    CHECK(call.has_value());
    if (call) {
        CHECK(call->kind == tools::ToolKind::Run);
    }
}

TEST(a_path_cannot_leave_the_project) {
    TempDir dir;
    const auto root = dir.path() / "project";
    std::filesystem::create_directories(root / "src");
    { std::ofstream(root / "src" / "main.cpp") << "int main() {}\n"; }
    { std::ofstream(dir.path() / "secret.txt") << "not yours\n"; }

    CHECK(tools::resolve_in_root(root, "src/main.cpp").has_value());
    CHECK(tools::resolve_in_root(root, "./src/../src/main.cpp").has_value());
    CHECK(tools::resolve_in_root(root, (root / "src" / "main.cpp").string()).has_value());

    // The three ways out, all refused.
    CHECK(!tools::resolve_in_root(root, "../secret.txt").has_value());
    CHECK(!tools::resolve_in_root(root, "src/../../secret.txt").has_value());
    CHECK(!tools::resolve_in_root(root, "/etc/passwd").has_value());
}

TEST(a_symlink_out_of_the_project_is_refused) {
    TempDir dir;
    const auto root = dir.path() / "project";
    std::filesystem::create_directories(root);
    { std::ofstream(dir.path() / "secret.txt") << "not yours\n"; }

    std::error_code ec;
    std::filesystem::create_symlink(dir.path() / "secret.txt", root / "escape.txt", ec);
    if (ec) {
        return;  // a filesystem without symlinks has nothing to test here
    }

    // Resolved before the check, not after. A string comparison would see
    // "project/escape.txt", say it was inside, and then open the file outside.
    CHECK(!tools::resolve_in_root(root, "escape.txt").has_value());

    // And a link to something that is not there yet: there was nothing for
    // weakly_canonical to resolve, so it passed, and a WRITE through it
    // created its target outside the project.
    std::filesystem::create_symlink(dir.path() / "planted.txt", root / "notes.txt", ec);
    CHECK(!tools::resolve_in_root(root, "notes.txt").has_value());
    // A link that stays inside is still a path like any other.
    std::filesystem::create_symlink(root / "real.txt", root / "alias.txt", ec);
    CHECK(tools::resolve_in_root(root, "alias.txt").has_value());
}

TEST(a_sibling_directory_with_a_shared_prefix_is_outside) {
    TempDir dir;
    const auto root = dir.path() / "proj";
    std::filesystem::create_directories(root);
    std::filesystem::create_directories(dir.path() / "project-two");
    { std::ofstream(dir.path() / "project-two" / "x.txt") << "x\n"; }

    // "/tmp/x/proj" is a text prefix of "/tmp/x/project-two" and is not a
    // parent of it. Comparing strings rather than path components is the exact
    // bug this guards.
    CHECK(!tools::resolve_in_root(root, "../project-two/x.txt").has_value());
}

TEST(reading_and_writing_a_file_works_and_says_what_it_did) {
    TempDir dir;
    const auto root = dir.path();
    const tools::WorkshopSettings settings = workshop_at(root);

    tools::ToolCall write;
    write.kind     = tools::ToolKind::Write;
    write.argument = "src/hello.py";
    write.content  = "print('hi')";
    const tools::ToolResult wrote = do_call(write, settings);
    CHECK(wrote.ok);
    CHECK(wrote.summary.find("created") != std::string::npos);
    CHECK_EQ(wrote.changed.size(), std::size_t{1});
    CHECK(std::filesystem::exists(root / "src" / "hello.py"));

    tools::ToolCall read;
    read.kind     = tools::ToolKind::Read;
    read.argument = "src/hello.py";
    const tools::ToolResult got = do_call(read, settings);
    CHECK(got.ok);
    // Numbered, because the next thing an expert wants to say about a file is
    // which line to change.
    CHECK(got.output.find("1\tprint('hi')") != std::string::npos);

    // Writing again reports an update rather than a creation.
    write.content = "print('bye')";
    CHECK(do_call(write, settings).summary.find("updated") != std::string::npos);
}

TEST(a_long_file_is_read_at_both_ends_numbered_where_its_lines_are) {
    TempDir dir;
    tools::WorkshopSettings settings = workshop_at(dir.path());
    settings.max_read_bytes = 2000;
    {
        std::ofstream out(dir.path() / "big.txt", std::ios::binary);
        for (int i = 1; i <= 10000; ++i) {
            out << "line " << i << "\r\n";
        }
    }
    tools::ToolCall read;
    read.kind     = tools::ToolKind::Read;
    read.argument = "big.txt";
    const tools::ToolResult whole = do_call(read, settings);
    CHECK(whole.ok);
    CHECK(whole.output.find("1\tline 1\n") != std::string::npos);
    // The end is numbered as the end, not as if it followed the start.
    CHECK(whole.output.find("10000\tline 10000\n") != std::string::npos);
    CHECK(whole.output.find("not shown; READ: big.txt ") != std::string::npos);
    CHECK(whole.output.size() < 2600);

    // And the middle can be asked for.
    read.argument = "big.txt 5000-5002";
    const tools::ToolResult middle = do_call(read, settings);
    CHECK(middle.ok);
    CHECK(middle.output.find("5000\tline 5000\n5001\tline 5001\n5002\tline 5002\n") != std::string::npos);
    CHECK(middle.output.find("4999\t") == std::string::npos);
    CHECK(middle.output.find("5003\t") == std::string::npos);

    // A file that is not text is said to be, not shown.
    { std::ofstream out(dir.path() / "blob.bin", std::ios::binary); out << std::string("\x7f" "ELF\0\0\x01", 7); }
    read.argument = "blob.bin";
    const tools::ToolResult blob = do_call(read, settings);
    CHECK(blob.ok);
    CHECK(blob.output.find("not text") != std::string::npos);
}

TEST(a_write_target_that_is_a_sentence_is_refused) {
    TempDir dir;
    const tools::WorkshopSettings settings = workshop_at(dir.path());

    // Every one of these is a real WRITE target a small expert produced during
    // a cook, and every one of them created a file with that name.
    for (const char* junk : {"Run python src/calc.py",
                             "The fix is complete and verified.",
                             "src/calc.py:2: return a + b",
                             "python -c \"import os\" && python src/calc.py"}) {
        tools::ToolCall write;
        write.kind     = tools::ToolKind::Write;
        write.argument = junk;
        write.content  = "x = 1";
        const tools::ToolResult result = do_call(write, settings);
        CHECK(!result.ok);
        // The message has to say what a path looks like, or the model tries the
        // same thing again with different words.
        CHECK(result.output.find("relative to the project root") != std::string::npos);
    }

    // Nothing was created. A project that comes back from a cook with a file
    // called "The fix is complete and verified." in it is worse than one where
    // the write was refused.
    int entries = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir.path())) {
        (void)entry;
        ++entries;
    }
    CHECK_EQ(entries, 0);
}

TEST(a_sentence_where_the_path_goes_is_shown_the_line_it_should_have_been) {
    TempDir dir;
    const tools::WorkshopSettings settings = workshop_at(dir.path());
    tools::ToolCall write;
    write.kind    = tools::ToolKind::Write;
    write.content = "header { color: blue; }";

    // The account of the change where the path goes, with the file in it: the
    // correction is one line, and its WRITE line names that file.
    write.argument = "Change the header color to blue in style.css";
    const tools::ToolResult named = do_call(write, settings);
    CHECK(!named.ok);
    CHECK(named.output.find("is a sentence, not a path") != std::string::npos);
    CHECK(named.output.find("WRITE: style.css,") != std::string::npos);
    CHECK(named.output.find('\n') == std::string::npos);
    write.argument = "Use e.g. a darker blue in style.css.";
    CHECK(do_call(write, settings).output.find("WRITE: style.css,") != std::string::npos);

    // No file in it, or two of them: none is guessed at.
    for (const char* sentence : {"The fix is complete and verified.", "Move the rules from style.css into theme.css"}) {
        write.argument = sentence;
        CHECK(do_call(write, settings).output.find("WRITE: and the file's path") != std::string::npos);
    }

    // A name with a space in it is not a sentence, and is told what a path is.
    write.argument = "my notes.md";
    CHECK(do_call(write, settings).output.find("is not a file name") != std::string::npos);

    // The same test keeps a sentence from being put to the person as an edit.
    CHECK(!tools::plausible_path("Change the header color to blue in style.css"));
    CHECK(tools::plausible_path("src/app.js"));
    std::string why;
    tools::ToolCall edit;
    edit.kind     = tools::ToolKind::Edit;
    edit.argument = "Make the header blue in style.css";
    CHECK(!tools::edited_contents(edit, settings, why).has_value());
    CHECK(why.find("EDIT: style.css,") != std::string::npos);
}

TEST(an_ordinary_path_is_still_written) {
    TempDir dir;
    const tools::WorkshopSettings settings = workshop_at(dir.path());

    for (const char* path : {"calc.py", "src/calc.py", "a/b/c/deep-file.txt",
                             "./relative.md", "with_underscores.and.dots",
                             "app/[id]/page.tsx", "app/(shop)/[...slug]/page.tsx", "app/routes/$id.tsx"}) {
        tools::ToolCall write;
        write.kind     = tools::ToolKind::Write;
        write.argument = path;
        write.content  = "x = 1";
        CHECK(do_call(write, settings).ok);
    }
}

TEST(a_write_with_no_body_is_refused_rather_than_emptying_the_file) {
    TempDir dir;
    const auto root = dir.path();
    { std::ofstream(root / "keep.txt") << "important\n"; }

    tools::ToolCall write;
    write.kind     = tools::ToolKind::Write;
    write.argument = "keep.txt";
    // A WRITE whose body failed to parse looks exactly like a WRITE of an empty
    // file, and one of those two destroys the file the expert was working on.
    const tools::ToolResult result = do_call(write, workshop_at(root));
    CHECK(!result.ok);

    std::ifstream in(root / "keep.txt");
    std::string   line;
    std::getline(in, line);
    CHECK_EQ(line, std::string("important"));
}

TEST(writing_outside_the_project_is_refused) {
    TempDir dir;
    const auto root = dir.path() / "project";
    std::filesystem::create_directories(root);

    tools::ToolCall write;
    write.kind     = tools::ToolKind::Write;
    write.argument = "../escaped.txt";
    write.content  = "should not exist";
    CHECK(!do_call(write, workshop_at(root)).ok);
    CHECK(!std::filesystem::exists(dir.path() / "escaped.txt"));
}

TEST(a_listing_skips_the_directories_nobody_wants_read) {
    TempDir dir;
    const auto root = dir.path();
    std::filesystem::create_directories(root / ".git" / "objects");
    std::filesystem::create_directories(root / "node_modules");
    std::filesystem::create_directories(root / "src");
    { std::ofstream(root / "README.md") << "hi\n"; }

    tools::ToolCall list;
    list.kind     = tools::ToolKind::List;
    list.argument = ".";
    const tools::ToolResult result = do_call(list, workshop_at(root));
    CHECK(result.ok);
    CHECK(result.output.find("README.md") != std::string::npos);
    CHECK(result.output.find("src/") != std::string::npos);
    // A project's .git is thousands of files, and listing it is the fastest way
    // to fill a context window with nothing.
    CHECK(result.output.find(".git") == std::string::npos);
    CHECK(result.output.find("node_modules") == std::string::npos);
}

TEST(a_quoted_path_is_the_same_path) {
    // Measured, not guessed: a small expert wrote LIST: `calc.py` forty times
    // and was told forty times that the backticked name was not a directory.
    const auto arg = [](const char* reply) {
        const std::optional<tools::ToolCall> call = tools::parse_tool_call(reply, "");
        return call ? call->argument : std::string("<none>");
    };
    CHECK_EQ(arg("READ: `src/main.cpp`"),  std::string("src/main.cpp"));
    CHECK_EQ(arg("READ: \"src/main.cpp\""), std::string("src/main.cpp"));
    CHECK_EQ(arg("READ: 'src/main.cpp'"),  std::string("src/main.cpp"));
    CHECK_EQ(arg("LIST: `.`"),             std::string("."));

    // RUN keeps its argument verbatim, because quoting means something to a
    // shell and stripping it would change the command.
    CHECK_EQ(arg("RUN: echo \"hello world\""), std::string("echo \"hello world\""));
}

TEST(a_read_only_verb_still_works_without_its_colon) {
    // Models drop it. Measured: an expert spent a whole cook writing
    // `READ /path` and `WRITE /path "text"`, and every one was read as prose
    // over one character.
    const auto call = [](const char* reply) { return tools::parse_tool_call(reply, ""); };

    const std::optional<tools::ToolCall> read = call("READ src/main.cpp");
    CHECK(read.has_value());
    if (read) {
        CHECK(read->kind == tools::ToolKind::Read);
        CHECK_EQ(read->argument, std::string("src/main.cpp"));
    }
    const std::optional<tools::ToolCall> list = call("LIST .");
    CHECK(list.has_value());
    if (list) {
        CHECK(list->kind == tools::ToolKind::List);
    }
}

TEST(a_colon_is_still_required_where_being_wrong_costs_something) {
    // `RUN the tests first` is a sentence, and running it because the line
    // opens with a verb would be far worse than not running it. `WRITE /path
    // "fixed the bug"` is worse still: the quoted text is a description of the
    // change, and obeying it would put the description into the file in place
    // of the code.
    CHECK(!tools::parse_tool_call("RUN the tests first", "").has_value());
    CHECK(!tools::parse_tool_call("WRITE calc.py \"Fixed add function\"", "").has_value());
    CHECK(!tools::parse_tool_call("DONE", "").has_value());
}

TEST(a_near_miss_is_recognized_so_it_can_be_corrected) {
    // Not executed -- named, so the loop can answer with the syntax instead
    // of a generic "take an action", which is how a whole prompt goes by with
    // nothing written.
    CHECK(tools::attempted_tool_call("WRITE calc.py \"Fixed it\"", "")
          == tools::ToolKind::Write);
    CHECK(tools::attempted_tool_call("RUN ./calc.py", "") == tools::ToolKind::Run);
    CHECK(tools::attempted_tool_call("DONE", "") == tools::ToolKind::Done);

    // A correct call is not a near miss, and neither is ordinary prose.
    CHECK(tools::attempted_tool_call("WRITE: calc.py", "") == tools::ToolKind::None);
    CHECK(tools::attempted_tool_call("I will fix the add function.", "")
          == tools::ToolKind::None);
}

TEST(a_write_or_an_edit_after_a_sentence_on_its_line_is_a_near_miss_and_runs_nothing) {
    // LFM2.5 wrote its call at the end of a sentence, with the body after it,
    // and the call itself became the answer. It is not run (a call starts a
    // line), but it is named, so the loop can say where it goes.
    const char* const write = "Here is the page. WRITE: index.html\n```\n<h1>Hi</h1>\n```\n";
    CHECK(!tools::parse_tool_call(write, "").has_value());
    CHECK(tools::call_inside_a_line(write, "") == tools::ToolKind::Write);
    const char* const edit = "I'll make the header blue: EDIT: style.css\n<<<<<<< SEARCH\nh1 { }\n"
                             "=======\nh1 { color: blue; }\n>>>>>>> REPLACE\n";
    CHECK(!tools::parse_tool_call(edit, "").has_value());
    CHECK(tools::call_inside_a_line(edit, "") == tools::ToolKind::Edit);

    // A sentence about one, with nothing to write after it, is prose. So is a
    // RUN in a sentence, whatever follows, and a word that ends in a verb.
    CHECK(tools::call_inside_a_line("Use WRITE: path when you want a file.", "") == tools::ToolKind::None);
    CHECK(tools::call_inside_a_line("You can RUN: npm start\n```\nnpm start\n```", "")
          == tools::ToolKind::None);
    CHECK(tools::call_inside_a_line("Then REWRITE: a.txt\n```\nx\n```", "") == tools::ToolKind::None);
    // A call on a line of its own is a call, not this.
    CHECK(tools::call_inside_a_line("WRITE: a.txt\n```\nx\n```", "") == tools::ToolKind::None);
}

TEST(a_call_in_square_brackets_on_a_line_of_its_own_is_the_call) {
    // "[EDIT: style.css]" above its blocks, as LFM2.5 wrote one: the brackets
    // are set aside, and the edit is the edit.
    const auto edit = tools::parse_tool_call("[EDIT: style.css]\n<<<<<<< SEARCH\nh1 { }\n=======\n"
                                             "h1 { color: blue; }\n>>>>>>> REPLACE\n", "");
    CHECK(edit.has_value());
    if (edit) {
        CHECK(edit->kind == tools::ToolKind::Edit);
        CHECK_EQ(edit->argument, std::string("style.css"));
        CHECK(edit->content.find("h1 { color: blue; }") != std::string::npos);
    }
    const auto write = tools::parse_tool_call("[WRITE: a.txt]\n```\nhello\n```\n", "");
    CHECK(write.has_value());
    if (write) {
        CHECK(write->kind == tools::ToolKind::Write);
        CHECK_EQ(write->argument, std::string("a.txt"));
        CHECK_EQ(write->content, std::string("hello"));
    }
    // A link, a ticked box and a bracket inside are prose.
    CHECK(!tools::parse_tool_call("[READ: the guide](https://example.com/guide)", "").has_value());
    CHECK(!tools::parse_tool_call("[x] READ: done", "").has_value());
    CHECK(!tools::parse_tool_call("[READ: a] and [READ: b]", "").has_value());
}

TEST(a_tool_a_model_calls_in_its_own_format_is_the_call_the_workshop_runs) {
    using tools::ToolKind;
    using tools::call_from_native;
    std::string why;
    const auto check = [&](const char* name, const char* arguments, ToolKind kind, const std::string& argument,
                           const std::string& content = {}) {
        const auto call = call_from_native(name, arguments, why);
        CHECK(call.has_value());
        if (call) {
            CHECK(call->kind == kind);
            CHECK_EQ(call->argument, argument);
            CHECK_EQ(call->content, content);
        }
    };
    check("list_files", "{}", ToolKind::List, ".");
    check("list_files", R"({"path":"src"})", ToolKind::List, "src");
    check("read_file", R"({"path":"app.js"})", ToolKind::Read, "app.js");
    check("read_file", R"({"path":"app.js","start_line":10,"end_line":20})", ToolKind::Read, "app.js 10-20");
    // A number written as a string, and a start with no end.
    check("read_file", R"({"path":"app.js","start_line":"10"})", ToolKind::Read, "app.js 10-409");
    check("find_in_files", R"({"text":"color","files":"*.css"})", ToolKind::Find, "color in *.css");
    check("write_file", R"({"path":"a.txt","content":"hello\nworld\n"})", ToolKind::Write, "a.txt", "hello\nworld\n");
    // An empty file is a file.
    check("write_file", R"({"path":"a.txt","content":""})", ToolKind::Write, "a.txt", "");
    check("edit_file", R"({"path":"a.css","search":"color: red;","replace":"color: blue;"})", ToolKind::Edit, "a.css",
          "<<<<<<< SEARCH\ncolor: red;\n=======\ncolor: blue;\n>>>>>>> REPLACE\n");
    // Deleting text is replacing it with nothing.
    check("edit_file", R"({"path":"a.css","search":"x","replace":""})", ToolKind::Edit, "a.css",
          "<<<<<<< SEARCH\nx\n=======\n\n>>>>>>> REPLACE\n");
    check("render_page", R"({"page":"index.html","output":"p.png","size":"1280x800"})", ToolKind::Render,
          "index.html to p.png at 1280x800");
    check("run_command", R"({"command":"npm test"})", ToolKind::Run, "npm test");
    check("run_python", R"j({"code":"print(1)"})j", ToolKind::Python, "", "print(1)");
    check("git", R"({"arguments":"status"})", ToolKind::Git, "status");
    check("hand_off", R"({"next_step":"write the README"})", ToolKind::Handoff, "write the README");
    check("web_search", R"({"query":"llama"})", ToolKind::Search, "llama");
    check("click", R"({"x":10,"y":"20","button":"right","double":true})", ToolKind::Click, "10 20 right double");
    check("use_tool", R"({"tool":"github/create_issue","arguments":{"title":"x"}})", ToolKind::Mcp,
          "github/create_issue", R"({"title":"x"})");
    // The names other people's tools use for the same things.
    check("read_file", R"({"file_path":"a.txt"})", ToolKind::Read, "a.txt");
    check("edit_file", R"({"file_path":"a","old_string":"x","new_string":"y"})", ToolKind::Edit, "a",
          "<<<<<<< SEARCH\nx\n=======\ny\n>>>>>>> REPLACE\n");

    // What it left out, or made up, is said rather than run.
    const auto refused = [&](const char* name, const char* arguments, const std::string& says) {
        why.clear();
        CHECK(!call_from_native(name, arguments, why).has_value());
        CHECK(why.find(says) != std::string::npos);
    };
    refused("read_file", "{}", "needs a path");
    refused("write_file", R"({"path":"a.txt"})", "contents");
    refused("edit_file", R"({"path":"a.txt","search":"","replace":"x"})", "text to replace");
    refused("edit_file", R"({"path":"a.txt","search":"x"})", "what it becomes");
    refused("run_command", "{}", "a command");
    refused("read_file", "not json", "not a JSON object");
    refused("read_file", "[1]", "not a JSON object");
    refused("delete_everything", "{}", "no tool called delete_everything");
}

TEST(a_path_written_from_the_top_of_the_project_is_in_the_project) {
    TempDir dir;
    const std::filesystem::path root = std::filesystem::weakly_canonical(dir.path()) / "budget";
    std::filesystem::create_directories(root / "src");
    std::ofstream(root / "README.md") << "x";
    const auto at = [&](const char* written) { return tools::resolve_in_root(root, written); };
    // One name, from a folder it has, from its own name, or a file it has with
    // a home folder made up around it.
    CHECK(at("/no-such-page.html") == root / "no-such-page.html");
    CHECK(at("/src/no-such.js") == root / "src" / "no-such.js");
    CHECK(at("/budget/no-such.html") == root / "no-such.html");
    CHECK(at("/home/nobody-here/project/README.md") == root / "README.md");
    // What is really on the disk outside it stays outside, and what is a
    // system's is not the project's, whichever system this is.
    for (const char* const theirs : {"/etc/hosts", "/tmp/a.txt", "/Library/a.txt", "/Volumes/usb/a.txt", "/Windows/a.txt"}) {
        CHECK(!at(theirs).has_value());
    }
#if !defined(_WIN32)
    CHECK(!at("/usr").has_value());   // a folder here, and no such thing on Windows
#endif
    // And a made-up place for the project is the project, not a folder in it.
    CHECK(at("/home/nobody-here/project/new.txt") == root / "new.txt");
    CHECK(at("/home/nobody-here/new.txt") == root / "new.txt");
    CHECK(at("/path/to/project/src/new.txt") == root / "src" / "new.txt");
    CHECK(at("/no-such-folder/new.txt") == root / "no-such-folder" / "new.txt");
    CHECK(at("/home/nobody-here/project") == root);
    // One that is really there is not.
    const std::string real = root.parent_path().generic_string();
    CHECK(!at((real + "/new.txt").c_str()).has_value());
    CHECK(!at((real + "/no-such-folder/new.txt").c_str()).has_value());
    // The whole path of a new file is that file, also when there is another of
    // its name at the top of the project.
    CHECK(at((real + "/budget/notes/README.md").c_str()) == root / "notes" / "README.md");
    // Climbing out is climbing out, however it is written.
    CHECK(!at("/src/../../outside.txt").has_value());
    CHECK(!at("../outside.txt").has_value());
}

TEST(a_path_outside_the_project_is_answered_with_the_one_inside_it_that_may_be_meant) {
    TempDir                 dir;
    tools::WorkshopSettings settings;
    const std::string       real = std::filesystem::weakly_canonical(dir.path()).generic_string();
    settings.enabled = true;
    settings.root    = std::filesystem::path(real) / "budget";
    std::filesystem::create_directories(settings.root / "src");
    const auto told = [&settings](tools::ToolKind kind, const std::string& path) {
        tools::ToolCall call;
        call.kind     = kind;
        call.argument = path;
        call.content  = "text\n";
        const tools::ToolResult result = tools::run_tool(call, settings, {}, {});
        CHECK(!result.ok);
        const std::string outside = path + " is outside the project";
        CHECK_EQ(result.summary.substr(0, outside.size()), outside);
        const std::size_t at = result.summary.find("write ");
        return at == std::string::npos ? std::string() : result.summary.substr(at + 6, result.summary.rfind(", not ") - at - 6);
    };
    using tools::ToolKind;
    CHECK_EQ(told(ToolKind::Write, real + "/facts.txt"), std::string("facts.txt"));
    CHECK_EQ(told(ToolKind::Read, real + "/other/facts.txt"), std::string("facts.txt"));
    CHECK_EQ(told(ToolKind::List, real + "/other"), std::string("."));
    CHECK_EQ(told(ToolKind::List, "/"), std::string("."));
    // What is there, or climbs out, was not meant to be in the project.
    CHECK_EQ(told(ToolKind::Write, "../facts.txt"), std::string());
    CHECK_EQ(told(ToolKind::List, real), std::string());
}

TEST(a_call_a_model_spelled_out_in_its_own_format_is_still_the_call) {
    using tools::ToolKind;
    using tools::call_in_text;
    const auto is = [](std::string_view text, ToolKind kind, const std::string& argument, const std::string& content,
                       const std::string& prose) {
        const auto found = call_in_text(text);
        CHECK(found.has_value());
        if (found) {
            CHECK(found->call.kind == kind);
            CHECK_EQ(found->call.argument, argument);
            CHECK_EQ(found->call.content, content);
            CHECK_EQ(found->prose, prose);
        }
    };
    // LFM, after a sentence on the same line, as LFM2.5 2.6B wrote it.
    is("Now the README.<|tool_call_start|>[read_file(path='app.js')]<|tool_call_end|>", ToolKind::Read, "app.js", "",
       "Now the README.");
    is("<|tool_call_start|>[write_file(path='a.html', content='<b class=\"x\">it\\'s</b>\\n')]<|tool_call_end|>\n",
       ToolKind::Write, "a.html", "<b class=\"x\">it's</b>\n", "");
    // Qwen.
    is("Writing it.\n\n<tool_call>\n<function=write_file>\n<parameter=path>\na.txt\n</parameter>\n"
       "<parameter=content>\nline one\nline two\n</parameter>\n</function>\n</tool_call>",
       ToolKind::Write, "a.txt", "line one\nline two", "Writing it.");
    // flint.
    is("<tool_call>edit_file<arg_key>path</arg_key><arg_value>a.css</arg_value><arg_key>search</arg_key>"
       "<arg_value>red</arg_value><arg_key>replace</arg_key><arg_value>blue</arg_value></tool_call>",
       ToolKind::Edit, "a.css", "<<<<<<< SEARCH\nred\n=======\nblue\n>>>>>>> REPLACE\n", "");
    is("<tool_call>list_files</tool_call>", ToolKind::List, ".", "", "");
    // Hermes.
    is(R"(<tool_call>{"name": "run_command", "arguments": {"command": "npm test"}}</tool_call>)", ToolKind::Run,
       "npm test", "", "");
    // Qwen without the tag it goes in, as its coders write one now and then,
    // with only the one that closes it or with none.
    for (const char* const close : {"", "\n", "\n</tool_call>", "</tool_call>\n"}) {
        is(std::string("Writing it.\n\n<function=write_file>\n<parameter=path>\na.txt\n</parameter>\n"
                       "<parameter=content>\nline one\n<function=not_this>\n</function>\n</parameter>\n</function>") + close,
           ToolKind::Write, "a.txt", "line one\n<function=not_this>\n</function>", "Writing it.");
    }
    // gpt-oss.
    is(R"(Next.<|start|>assistant<|channel|>commentary to=functions.read_file <|constrain|>json<|message|>{"path":"a.js"}<|call|>)",
       ToolKind::Read, "a.js", "", "Next.");

    // Not a whole call, not the end of the reply, or not a tool: it is words.
    CHECK(!call_in_text("").has_value());
    CHECK(!call_in_text("Just an answer.").has_value());
    CHECK(!call_in_text("<tool_call>").has_value());
    CHECK(!call_in_text("<tool_call>\n\n\n\n<tool_call>").has_value());
    CHECK(!call_in_text("<tool_call>delete_everything</tool_call>").has_value());
    CHECK(!call_in_text("<tool_call>read_file<arg_key>path</arg_key>").has_value());
    CHECK(!call_in_text("Models write <tool_call>read_file</tool_call> like this, in their own format.").has_value());
    CHECK(!call_in_text("<|tool_call_start|>[write_file(path='a.txt', content='never clo").has_value());
    const std::string bare = "<function=read_file>\n<parameter=path>\na.js\n</parameter>\n</function>";
    CHECK(!call_in_text(bare + "\nis how one is written.").has_value());
    CHECK(!call_in_text("It writes " + bare).has_value());
    CHECK(!call_in_text("```\n" + bare + "\n```").has_value());
    CHECK(!call_in_text("<function=read_file>\n<parameter=path>\na.js\n</parameter>").has_value());
    CHECK(!call_in_text("<function=delete_everything>\n</function>").has_value());
}

TEST(quotes_a_model_forgot_to_escape_in_a_call_are_read_where_there_is_one_way_to) {
    // Llama 3.1 8B wrote {"code": "print("Hello")"} three times in eight, on a
    // server that does not hold it to the form.
    std::string why;
    const auto  called = [&why](std::string_view name, std::string_view arguments) {
        return tools::call_from_native(name, arguments, why).value_or(tools::ToolCall{});
    };
    CHECK_EQ(called("run_python", R"~({"code": "print("Hello, world!")"})~").content, std::string(R"~(print("Hello, world!"))~"));
    CHECK_EQ(called("run_python", "{\n  \"code\" : \"print(\"a\\nb\", 'c')\"\n}").content, std::string("print(\"a\nb\", 'c')"));
    CHECK_EQ(called("run_command", R"({"command": "echo "hi""})").argument, std::string(R"(echo "hi")"));
    const tools::ToolCall page = called("write_file", R"({"path": "a.html", "content": "<p class="x">It is "{"a": 1}"</p>"})");
    CHECK_EQ(page.argument, std::string("a.html"));
    CHECK_EQ(page.content, std::string(R"(<p class="x">It is "{"a": 1}"</p>)"));
    CHECK_EQ(called("edit_file", R"({"path": "a.js", "at_line": 3, "search": "x", "replace": "y = "z";"})").content,
             std::string("<<<<<<< SEARCH line 3\nx\n=======\ny = \"z\";\n>>>>>>> REPLACE\n"));
    // Spelled out as text it is the same call.
    for (const char* const text : {R"~(<tool_call>{"name": "run_python", "arguments": {"code": "print("hi")"}}</tool_call>)~",
                                   R"~({"name": "run_python", "parameters": {"code": "print("hi")"}})~"}) {
        const auto found = tools::call_in_text(text);
        CHECK(found.has_value() && found->call.content == R"~(print("hi"))~");
    }
    // What may be another argument, or ends nowhere, is not guessed at.
    for (const char* const arguments :
         {R"({"path": "a.json", "content": "{"name": "x", "age": "5"}"})", R"({"content": "say "hi"", "path": "a.txt"})",
          R"({"path": "a.txt", "content": "say "hi)", R"({"path": "a.txt", "content": "say "hi""}})", R"({"path": "a.txt", "content": ["a "b""]})",
          R"({"path": "a.txt", "content": "a\qb"})", "{\"", "{", "[]", "{\"path\": ", "say \"hi\"", "{\"path\" \"a\"}"}) {
        CHECK(!tools::call_from_native("write_file", arguments, why).has_value());
        CHECK_EQ(why, std::string("the arguments of write_file were not a JSON object"));
    }
}

TEST(a_call_with_nothing_to_mark_it_is_the_call_where_a_reply_ends_on_it) {
    // Llama 3.2 1B and 3B on SmaLLM, KoboldCpp and llama-server, all of which
    // left these standing as the answer.
    using tools::ToolKind;
    using tools::call_in_text;
    using tools::start_of_a_call;
    const std::string edit = R"({"name": "edit_file", "parameters": {"path": "colors.txt", "search": "red", "replace": "blue", "at_line": "1"}})";
    const std::string open = "{\n    \"type\": \"function\",\n    \"function\": {\n        \"name\": \"write_file\",\n        ";
    const std::string whole = open + "\"parameters\": {\n            \"path\": \"a.css\",\n            \"content\": \"p {}\"\n        }\n    }\n}";
    for (const std::string& before : {std::string(), std::string("DONE\n\n\n"), std::string("The final answer is: \n"),
                                      std::string("p {\n  color: red;\n}\n  ")}) {
        const auto found = call_in_text(before + edit + "\n");
        CHECK(found.has_value());
        if (found) {
            CHECK(found->call.kind == ToolKind::Edit);
            CHECK_EQ(found->call.argument, std::string("colors.txt"));
            CHECK_EQ(found->call.content, std::string("<<<<<<< SEARCH line 1\nred\n=======\nblue\n>>>>>>> REPLACE\n"));
            CHECK_EQ(found->call.unrun, std::string());
            CHECK_EQ(found->prose, std::string(format::trim(before)));
        }
        const auto wrapped = call_in_text(before + whole);
        CHECK(wrapped.has_value() && wrapped->call.kind == ToolKind::Write && wrapped->call.content == "p {}");
    }
    // Of several, however they are kept apart, the first, and the next is named.
    for (const char* const between : {"; ", ";\n", "\n", ", ", ""}) {
        const auto found = call_in_text(R"({"name": "list_files", "parameters": {"path": "."}})" + std::string(between) + edit);
        CHECK(found.has_value() && found->call.kind == ToolKind::List && found->call.unrun == "EDIT: colors.txt");
    }
    CHECK(call_in_text(R"({"type": "function", "name": "read_file", "arguments": {"path": "a.js"}})").value().call.argument == "a.js");

    // Shown, or written about, or JSON of another kind: words, and a file's.
    for (const std::string& text :
         {"```json\n" + edit + "\n```", "This is how one is written: " + edit, std::string(R"({"name": "react-app", "version": "1.0.0"})"),
          std::string(R"({"name": "report", "parameters": {"text": "call"}})"), std::string("{\"name\": \"read_file\"}"),
          std::string(R"([{"name": "read_file", "description": "Read a file", "parameters": {"type": "object"}}])"),
          std::string(R"({"name": "read_file", "description": "Read a file", "parameters": {"type": "object"}})"),
          std::string("{"), std::string("{}"), std::string("int main()\n{\n    return 0;\n}")}) {
        CHECK(!call_in_text(text).has_value());
        CHECK(start_of_a_call(text) == std::string_view::npos);
    }
    // One that cannot be read, or is cut off, is never the answer.
    for (const std::string& text : {std::string(R"({"name": "write_file", "parameters": {"path": "a.txt", "content": "a\qb"}})"),
                                    edit.substr(0, 60), edit + "\n\nThis changes red to blue.",
                                    std::string(R"({"name": "write_file", "parameters": {"type": "object"}})"), open + "\"parameters\": {"}) {
        CHECK(!call_in_text("Hello.\n" + text).has_value());
        CHECK_EQ(start_of_a_call("Hello.\n" + text), std::size_t{7});
    }
}

TEST(a_call_written_as_a_tag_of_the_tools_name_is_the_call_or_is_said_to_be_none) {
    // Qwen3 0.6B on LMDeploy and on Transformers, with Qwen's own format in
    // front of it. The tag stood as its answer, and no file was made.
    using tools::ToolKind;
    using tools::call_in_text;
    using tools::start_of_a_call;
    for (const char* const close : {">", "/>", " />", "></write_file>", ">\n</write_file>\n"}) {
        const auto found = call_in_text(std::string("Writing it.\n<write_file path=\"facts.txt\" content=\"1. The Earth's <b>oceans</b>\n2. Fish\"") + close);
        CHECK(found.has_value());
        if (found) {
            CHECK(found->call.kind == ToolKind::Write);
            CHECK_EQ(found->call.argument, std::string("facts.txt"));
            CHECK_EQ(found->call.content, std::string("1. The Earth's <b>oceans</b>\n2. Fish"));
            CHECK_EQ(found->prose, std::string("Writing it."));
        }
    }
    const auto python = call_in_text(R"(<run_python code='print("hi")'/>)");
    CHECK(python.has_value() && python->call.kind == ToolKind::Python && python->call.content == R"(print("hi"))");
    CHECK(call_in_text("<list_files>").has_value());
    CHECK(call_in_text("<read_file\n  path=\"a.js\"\n  start_line=\"3\"\n/>").value().call.argument == "a.js 3-402");

    // One that may be meant in two ways, or has no end, is none, and the model
    // is told so.
    for (const char* const text :
         {R"(<write_file path="a.html" content="<meta name="viewport" content="width=device-width">">)",
          R"(<write_file path="a.py" content="s = 'a\nb'">)", R"(<write_file path="a.html" content="a &lt; b">)",
          R"(<write_file path="a.txt" path="b.txt" content="x">)", R"(<write_file path="a.txt" content="never clo)",
          "<write_file path=\"a.txt\" content=\"x\">\nI made the file.", "<write_file>\n<path>a.txt</path>\n</write_file>",
          "<write_file path=a.txt>", "<write_file", "<write_file path=\"a.txt\">", "<read_file path=\"\">"}) {
        CHECK(!call_in_text(text).has_value());
        CHECK(start_of_a_call(text) != std::string_view::npos);
    }
    // And these are words, or a page.
    for (const char* const text : {"", "Just an answer.", "A tag like <write_file path=\"a.txt\"> is what it writes.",
                                   "```\n<write_file path=\"a.txt\" content=\"x\">\n```", "<write_files path=\"a.txt\">",
                                   "<git status=\"x\">", "<click>", "<note>Buy milk</note>", "a < b"}) {
        CHECK(!call_in_text(text).has_value());
        CHECK(start_of_a_call(text) == std::string_view::npos);
    }
    for (const char* const text : {"<tool_call>", "<|tool_call_start|>[", "x <function=", "to=functions.read_file"}) {
        CHECK(start_of_a_call(text) != std::string_view::npos);
    }
    // What was said before it is what the expert said.
    CHECK_EQ(start_of_a_call("Here it is.\n<tool_call>\n<function=write_file>"), std::size_t{12});
    CHECK_EQ(start_of_a_call("Reading it.<|start|>assistant<|channel|>commentary to=functions.read_file<|message|>{\"pa"),
             std::size_t{11});
    CHECK_EQ(start_of_a_call("<|channel|>commentary to=functions.read_file"), std::size_t{0});
}

TEST(the_second_of_two_calls_a_model_spelled_out_keeps_its_arguments_to_itself) {
    using tools::ToolKind;
    using tools::call_in_text;
    const std::string first  = "<function=read_file>\n<parameter=path>\na.js\n</parameter>\n</function>";
    const std::string second = "<function=write_file>\n<parameter=path>\nb.js\n</parameter>\n<parameter=content>\nx\n</parameter>\n</function>";
    for (const std::string& text : {first + "\n" + second, first + "\n</tool_call>\n<tool_call>\n" + second + "\n</tool_call>",
                                    "<tool_call>\n" + first + "\n</tool_call>\n<tool_call>\n" + second + "\n</tool_call>",
                                    first + "\n</tool_call>\n" + second}) {
        const auto found = call_in_text(text);
        CHECK(found.has_value());
        if (found) {
            CHECK(found->call.kind == ToolKind::Read);
            CHECK_EQ(found->call.argument, std::string("a.js"));
            CHECK_EQ(found->call.unrun, std::string("WRITE: b.js"));
            CHECK_EQ(found->prose, std::string());
        }
    }
    // Both in one block: the first is the call.
    const auto found = call_in_text("<tool_call>\n" + first + "\n" + second + "\n</tool_call>");
    CHECK(found.has_value() && found->call.kind == ToolKind::Read && found->call.argument == "a.js");
}

TEST(a_line_of_the_workshops_inside_a_models_own_tags_is_the_call_it_is_without_them) {
    // flint wrote every call of a build as "<tool_call>READ: index.html
    // </arg_value>": its own tags round the line it had been told to write,
    // closed with the one it closes a value with. None was read, and each
    // turn ended with nothing done.
    using tools::ToolKind;
    using tools::call_in_text;
    struct Line {
        const char* text;
        ToolKind    kind;
        const char* argument;
    };
    const Line lines[] = {
        {"READ: index.html", ToolKind::Read, "index.html"},
        {"READ index.html", ToolKind::Read, "index.html"},
        {"LIST: .", ToolKind::List, "."},
        {"FIND: color in *.css", ToolKind::Find, "color in *.css"},
        {"RENDER: index.html to page.png", ToolKind::Render, "index.html to page.png"},
        {"RUN: npm test -- --watch=false", ToolKind::Run, "npm test -- --watch=false"},
        {"SEARCH: css grid gap", ToolKind::Search, "css grid gap"},
        {"ASK: which folder?", ToolKind::Ask, "which folder?"},
        {"NOTE: reading first", ToolKind::Note, "reading first"},
        {"DONE: the page is made", ToolKind::Done, "the page is made"},
        {"HANDOFF: write the README", ToolKind::Handoff, "write the README"},
        {"FETCH: https://example.com/a?b=1", ToolKind::Fetch, "https://example.com/a?b=1"},
        {"GIT: log -3", ToolKind::Git, "log -3"},
        {"GH: pr list", ToolKind::Gh, "pr list"},
        {"START: python3 -m http.server", ToolKind::Start, "python3 -m http.server"},
        {"STOP: server", ToolKind::Stop, "server"},
        {"LOGS: server", ToolKind::Logs, "server"},
        {"SCREENSHOT:", ToolKind::Screenshot, ""},
        {"CLICK: 10 20", ToolKind::Click, "10 20"},
        {"MOVE: 10 20", ToolKind::Move, "10 20"},
        {"TYPE: hello there", ToolKind::Type, "hello there"},
        {"KEY: ctrl+s", ToolKind::Key, "ctrl+s"},
        {"SCROLL: down 3", ToolKind::Scroll, "down 3"},
    };
    const char* const opens[]  = {"<tool_call>", "<tool_call>\n", "<tool_call>\n<tool_call>"};
    const char* const closes[] = {"</arg_value>", "</tool_call>", "", "\n", "</arg_value></tool_call>",
                                  "</arg_value>\n</tool_call>\n", "</tool_call></tool_call>", "\n</tool_call>",
                                  "</arg_key></arg_value>", "</function></tool_call>", "</arg_value>\n\nThat is first."};
    for (const Line& line : lines) {
        for (const char* const open : opens) {
            for (const char* const close : closes) {
                for (const char* const before : {"", "I will do that now.\n\n"}) {
                    const std::string text  = std::string(before) + open + line.text + close;
                    const auto        found = call_in_text(text);
                    if (!found || found->call.kind != line.kind || found->call.argument != line.argument) {
                        harness::report_failure(__FILE__, __LINE__, "not read: " + text);
                        continue;
                    }
                    CHECK_EQ(found->prose, std::string(before).substr(0, std::string(before).find('\n')));
                    CHECK_EQ(found->call.content, std::string());
                    CHECK_EQ(found->call.unrun, std::string());
                }
            }
        }
    }

    // What goes with the line is what goes with it without the tags, up to
    // the ones that close it.
    const auto is = [](std::string_view text, ToolKind kind, const std::string& argument, const std::string& content,
                       const std::string& unrun = {}) {
        const auto found = call_in_text(text);
        CHECK(found.has_value());
        if (found) {
            CHECK(found->call.kind == kind);
            CHECK_EQ(found->call.argument, argument);
            CHECK_EQ(found->call.content, content);
            CHECK_EQ(found->call.unrun, unrun);
        }
    };
    for (const char* const close : {"</tool_call>", "\n</arg_value>\n</tool_call>", "\n</tool_call>\nThe page is written.", ""}) {
        const std::string end = close;
        is("<tool_call>WRITE: a.html\n```html\n<p>hi</p>\n```" + end, ToolKind::Write, "a.html", "<p>hi</p>");
        is("<tool_call>WRITE: a.html</arg_value>\n```html\n<p>hi</p>\n```" + end, ToolKind::Write, "a.html", "<p>hi</p>");
        is("<tool_call>PYTHON:\n```\nprint(1)\n```" + end, ToolKind::Python, "", "print(1)");
        is("<tool_call>EDIT: a.css\n<<<<<<< SEARCH\nred\n=======\nblue\n>>>>>>> REPLACE" + (end.empty() ? "\n" : end),
           ToolKind::Edit, "a.css", "<<<<<<< SEARCH\nred\n=======\nblue\n>>>>>>> REPLACE\n");
    }
    is("<tool_call>WRITE: a.html\n<p>one</p>\n<p>two</p></arg_value></tool_call>\nThe page is written.", ToolKind::Write,
       "a.html", "<p>one</p>\n<p>two</p>");
    is("<tool_call>WRITE: a.html</arg_key><arg_value><p>one</p>\n<p>two</p>\n</arg_value></tool_call>", ToolKind::Write,
       "a.html", "<p>one</p>\n<p>two</p>");
    is("<tool_call>WRITE: a.html<arg_key>content</arg_key><arg_value><p>one</p>\n<p>two</p></arg_value></tool_call>",
       ToolKind::Write, "a.html", "<p>one</p>\n<p>two</p>");
    is("<tool_call>WRITE: a.html\n<arg_key>content</arg_key>\n<arg_value><p>one</p>\n<p>two</p>\n</arg_value>\n</tool_call>",
       ToolKind::Write, "a.html", "<p>one</p>\n<p>two</p>");
    is("<tool_call>READ: <arg_key>path</arg_key><arg_value>index.html</arg_value></tool_call>", ToolKind::Read, "index.html", "");
    is("<tool_call>TOOL: notes/add\n{\"text\": \"x\"}\n</tool_call>", ToolKind::Mcp, "notes/add", "{\"text\": \"x\"}");
    is("<tool_call>READ: <arg_value>index.html</arg_value></tool_call>", ToolKind::Read, "index.html", "");
    is("<tool_call>READ: index.html</arg_value> and then the script.", ToolKind::Read, "index.html", "");
    is("It is time.<tool_call>WRITE: a.js</arg_value>\n```js\nlet a;\n```", ToolKind::Write, "a.js", "let a;");
    // A tag of its own making. What the command itself closes stays.
    is("<tool_call>READ: index.html</READ>", ToolKind::Read, "index.html", "");
    is("<tool_call>RUN: npm test</command></tool_call>", ToolKind::Run, "npm test", "");
    is("<tool_call>RUN: echo <b>hi</b></tool_call>", ToolKind::Run, "echo <b>hi</b>", "");
    is("<tool_call>SEARCH: how to close </section></tool_call>", ToolKind::Search, "how to close </section>", "");
    // A fence left open ends where the call does, and a file of XML keeps the
    // tags that are its own.
    is("<tool_call>WRITE: a.html\n```html\n<p>hi</p>\n</tool_call>\nThe page is written.", ToolKind::Write, "a.html",
       "<p>hi</p>");
    for (const char* const close : {"", "\n</tool_call>", "\n</tool_call>\nIt is written."}) {
        is(std::string("<tool_call>WRITE: a.xml\n<all>\n<function>\n<parameter>x</parameter>\n</function>\n</all>") + close,
           ToolKind::Write, "a.xml", "<all>\n<function>\n<parameter>x</parameter>\n</function>\n</all>");
        is(std::string("<tool_call>WRITE: a.xml\n<function>\n<parameter>x</parameter>\n</function>") + close, ToolKind::Write,
           "a.xml", "<function>\n<parameter>x</parameter>\n</function>");
    }
    // A page about these tags keeps them.
    is("<tool_call>WRITE: calls.md\n```\nA model writes\n<tool_call>read_file</tool_call>\nor so.\n```\n</tool_call>",
       ToolKind::Write, "calls.md", "A model writes\n<tool_call>read_file</tool_call>\nor so.");
    is("<tool_call>WRITE: calls.md\n```\nA model writes\n<tool_call>read_file</tool_call>\n```", ToolKind::Write, "calls.md",
       "A model writes\n<tool_call>read_file</tool_call>");

    is("<tool_call>WRITE: calls.md\n<function=read_file><parameter=path>x</parameter></function>\n</tool_call>", ToolKind::Write,
       "calls.md", "<function=read_file><parameter=path>x</parameter></function>");

    // A verb where the function's name goes, with the model's own arguments.
    is("<tool_call>READ<arg_key>path</arg_key><arg_value>a.js</arg_value></tool_call>", ToolKind::Read, "a.js", "");
    is("<tool_call>READ:\n<arg_key>path</arg_key>\n<arg_value>a.js</arg_value>\n</tool_call>", ToolKind::Read, "a.js", "");
    is(R"(<tool_call>{"name": "RUN", "arguments": {"command": "npm test"}}</tool_call>)", ToolKind::Run, "npm test", "");
    is("<tool_call>LIST</arg_value>", ToolKind::List, ".", "");

    // Several in one reply: the first is run, and the next is named so the
    // model hears that it was not.
    is("<tool_call>READ: a.html</arg_value>\n<tool_call>READ: b.css</arg_value>\n<tool_call>READ: c.js</arg_value>",
       ToolKind::Read, "a.html", "", "READ: b.css");
    is("<tool_call>READ: a.html</arg_value><tool_call>RUN: npm test</arg_value>", ToolKind::Read, "a.html", "", "RUN: npm test");
    is("<tool_call>READ: a.html<tool_call>READ: b.css", ToolKind::Read, "a.html", "", "READ: b.css");
    is("<tool_call>WRITE: a.html\n<p>hi</p>\n</tool_call>\n<tool_call>READ: a.html</tool_call>", ToolKind::Write, "a.html",
       "<p>hi</p>", "READ: a.html");
    is("<tool_call>WRITE: a.html\n```html\n<p>hi</p>\n</tool_call>\n<tool_call>WRITE: b.html\n```html\n<b>\n```\n</tool_call>",
       ToolKind::Write, "a.html", "<p>hi</p>", "WRITE: b.html");
    is("<tool_call>NOTE: the page first</tool_call>\n<tool_call>READ: a.html</tool_call>", ToolKind::Read, "a.html", "");
    // Or on a line without the tags.
    is("<tool_call>READ: a.html</tool_call>\nREAD: b.css", ToolKind::Read, "a.html", "", "READ: b.css");
    is("<tool_call>\nREAD: a.html\n</tool_call>\nAnd then\nREAD: b.css", ToolKind::Read, "a.html", "", "READ: b.css");
    is("<tool_call>\nNOTE: the page first\n</tool_call>\nREAD: a.html", ToolKind::Read, "a.html", "");
    // Empty tags before one, and a mention of what it will not do.
    is("<tool_call></tool_call>\n<tool_call>\n<tool_call>READ: a.html</tool_call>", ToolKind::Read, "a.html", "");
    is("Not `<tool_call>RUN: rm -r build</tool_call>`, but this:\n<tool_call>RUN: ls build</tool_call>", ToolKind::Run,
       "ls build", "");
    is("<tool_call>read_file<arg_key>path</arg_key><arg_value>a.js</arg_value></tool_call>\n"
       "<tool_call>run_command<arg_key>command</arg_key><arg_value>npm test</arg_value></tool_call>",
       ToolKind::Read, "a.js", "", "RUN: npm test");
    is("<tool_call>read_file<arg_key>path</arg_key><arg_value>a.js</arg_value></tool_call>\nThen the tests.\n"
       R"(<tool_call>{"name": "run_command", "arguments": {"command": "npm test"}}</tool_call>)",
       ToolKind::Read, "a.js", "", "RUN: npm test");
    is(R"(<tool_call>{"name": "read_file", "arguments": {"path": "a.js"}}</tool_call> and then )"
       R"(<tool_call>{"name": "run_command", "arguments": {"command": "npm test"}}</tool_call>)",
       ToolKind::Read, "a.js", "", "RUN: npm test");

    // The model's own call, closed wrongly or not at all.
    for (const char* const close : {"", "</arg_value>", "</tool_call></tool_call>", "</function>", "\n"}) {
        is(std::string("<tool_call>read_file<arg_key>path</arg_key><arg_value>a.js</arg_value>") + close, ToolKind::Read, "a.js", "");
        is(std::string(R"(<tool_call>{"name": "read_file", "arguments": {"path": "a.js"}})") + close, ToolKind::Read, "a.js", "");
        is(std::string("<tool_call><function=read_file><parameter=path>a.js</parameter></function>") + close, ToolKind::Read,
           "a.js", "");
    }

    // Said about one rather than made: words.
    CHECK(!call_in_text("Write <tool_call>READ: a.txt</tool_call> to read a file.").has_value());
    CHECK(!call_in_text("The tag is `<tool_call>RUN: npm test</tool_call>`.").has_value());
    CHECK(!call_in_text("A model writes <tool_call>RUN: npm test and nothing else.").has_value());
    CHECK(!call_in_text("With <tool_call>READ: a.txt</tool_call> it reads, and\n<tool_call> alone is nothing.").has_value());
    CHECK(!call_in_text("<tool_call>WRITE a.html with the new header</tool_call>").has_value());
    CHECK(!call_in_text("<tool_call>READING the file first</tool_call>").has_value());
    CHECK(!call_in_text("<tool_call>read_file<arg_key>path</arg_key><arg_value>a.js</arg_value></tool_call>\n"
                        "is how it is written.").has_value());
    CHECK(!call_in_text("<tool_call>write_file<arg_key>path</arg_key><arg_value>a.html</arg_value>").has_value());
}

TEST(a_model_is_offered_the_tools_the_folder_allows_and_every_one_of_them_can_be_called) {
    TempDir dir;
    tools::WorkshopSettings settings;
    CHECK(tools::native_tools(settings, false).empty());
    CHECK(tools::native_instructions(settings).empty());

    settings.enabled = true;
    settings.root    = dir.path();
    const auto names = [](const nlohmann::ordered_json& list) {
        std::set<std::string> out;
        for (const nlohmann::ordered_json& one : list) {
            CHECK_EQ(one.value("type", std::string()), std::string("function"));
            const nlohmann::ordered_json& function = one["function"];
            CHECK(!function.value("description", std::string()).empty());
            CHECK_EQ(function["parameters"].value("type", std::string()), std::string("object"));
            CHECK(out.insert(function.value("name", std::string())).second);
        }
        return out;
    };
    const std::set<std::string> everything = names(tools::native_tools(settings, false));
    for (const char* const name : {"list_files", "read_file", "find_in_files", "write_file", "edit_file", "render_page",
                                   "run_command", "run_python", "git", "hand_off"}) {
        CHECK(everything.count(name) == 1);
    }
    CHECK(everything.count("web_search") == 0);
    CHECK(everything.count("screenshot") == 0);

    settings.allow_run = false;
    const std::set<std::string> no_commands = names(tools::native_tools(settings, false));
    for (const char* const name : {"run_command", "run_python", "git", "github", "start_process"}) {
        CHECK(no_commands.count(name) == 0);
    }
    CHECK(no_commands.count("write_file") == 1);
    settings.allow_run = true;

    settings.web              = true;
    settings.computer_control = true;
    const nlohmann::ordered_json all = tools::native_tools(settings, true);
    CHECK(names(all).count("fetch_url") == 1);
    CHECK(names(all).count("web_search") == 1);
    CHECK(names(all).count("screenshot") == 1);

    // Each one, called with what it says it requires, is a call the workshop
    // can run: the two lists cannot drift apart.
    for (const nlohmann::ordered_json& one : all) {
        const nlohmann::ordered_json& function = one["function"];
        nlohmann::json                arguments = nlohmann::json::object();
        for (const nlohmann::ordered_json& field : function["parameters"]["required"]) {
            const std::string type =
                function["parameters"]["properties"][field.get<std::string>()].value("type", std::string());
            arguments[field.get<std::string>()] = type == "integer" ? nlohmann::json(1) : nlohmann::json("x");
        }
        std::string why;
        const auto  call = tools::call_from_native(function.value("name", std::string()), arguments.dump(), why);
        CHECK(call.has_value());
        CHECK(why.empty());
    }

    // A file's path comes before its contents: llama.cpp's parsers hold a
    // model to this order, and sorted by name flint could not write a file.
    for (const nlohmann::ordered_json& one : all) {
        if (one["function"].value("name", std::string()) == "write_file") {
            CHECK_EQ(one["function"]["parameters"]["properties"].begin().key(), std::string("path"));
        }
    }

    // Told to do the work with them, and that a reply writes nothing.
    const std::string told = tools::native_instructions(settings);
    CHECK(told.find("showing its contents") != std::string::npos);
    CHECK(told.find("The project folder is empty") != std::string::npos);
    std::ofstream(dir.path() / "a.txt") << "x";
    CHECK(tools::native_instructions(settings).find("The project folder is empty") == std::string::npos);
}

TEST(an_expert_is_sent_to_the_web_only_when_it_has_one_and_never_told_not_to_use_it) {
    // Told that it answers a fact with no tool, an expert that may search
    // would not, and neither would one that sees the screen. An expert that
    // calls its tools is told of the function, any other of the line.
    tools::WorkshopSettings settings;
    settings.enabled = true;
    CHECK(tools::native_instructions(settings).find("with no tool") != std::string::npos);
    CHECK(tools::native_instructions(settings).find("web_search") == std::string::npos);
    settings.computer_control = true;
    CHECK(tools::native_instructions(settings).find("with no tool") == std::string::npos);
    settings.computer_control = false;
    settings.web              = true;
    CHECK(tools::native_instructions(settings).find("with no tool") == std::string::npos);
    CHECK(tools::native_instructions(settings).find("from what web_search finds") != std::string::npos);

    CHECK(tools::tool_instructions().find("\nSEARCH: <what to look up>\n") != std::string::npos);
    CHECK(tools::tool_instructions(true).find("call web_search.") != std::string::npos);
    CHECK(tools::tool_instructions(true).find("SEARCH:") == std::string::npos);
}

TEST(the_instructions_show_the_write_shape_rather_than_only_describing_it) {
    tools::WorkshopSettings settings;
    settings.enabled = true;
    const std::string text = tools::workshop_instructions(settings);

    // Told only the rules, models write `WRITE path "a description"` and expect
    // it to be applied. A worked example is the cheapest thing that stops that.
    CHECK(text.find("WRITE: src/calc.py") != std::string::npos);
    CHECK(text.find("```") != std::string::npos);
    CHECK(text.find("The colon is required") != std::string::npos);
}

TEST(a_handoff_names_the_next_piece_of_work) {
    const std::optional<tools::ToolCall> call =
        tools::parse_tool_call("HANDOFF: write the API documentation for the parser", "");
    CHECK(call.has_value());
    if (!call) {
        return;
    }
    // It is not executed like a file operation: the loop reads it, sends the
    // line through the delegator, and whoever wins takes the seat.
    CHECK(call->kind == tools::ToolKind::Handoff);
    CHECK_EQ(call->argument, std::string("write the API documentation for the parser"));

    tools::WorkshopSettings settings;
    settings.enabled = true;
    settings.root    = "/tmp";
    CHECK(!tools::run_tool(*call, settings, tools::SearchSettings{}, {}).ok);
}

TEST(the_instructions_offer_a_handoff_and_not_done) {
    tools::WorkshopSettings settings;
    settings.enabled = true;

    // A prompt is worked in one loop, and the next step can go to another
    // expert, so a turn may hand off: an expert that does not know it can
    // hand over will never do it, and the roster stays a list of seats only
    // one of which ever gets used. It is not told DONE: offered it, an expert
    // that has finished the work ends the turn with a status line, and the
    // person who asked gets "DONE: fixed it" instead of an answer.
    const std::string text = tools::workshop_instructions(settings);
    CHECK(text.find("HANDOFF: <the next step>") != std::string::npos);
    CHECK(text.find("DONE:") == std::string::npos);

    // Every verb that acts on the project is there, whoever asks: what a
    // prompt may touch is the folder's to say.
    CHECK(text.find("READ:") != std::string::npos);
    CHECK(text.find("WRITE:") != std::string::npos);
    CHECK(text.find("RUN:") != std::string::npos);
}

TEST(a_command_runs_in_the_project_and_reports_its_status) {
    TempDir dir;
    const tools::WorkshopSettings settings = workshop_at(dir.path());

    tools::ToolCall run;
    run.kind     = tools::ToolKind::Run;
#if defined(_WIN32)
    run.argument = "cd && echo hello";   // cmd has no pwd; a bare cd prints the directory
#else
    run.argument = "pwd && echo hello";
#endif
    const tools::ToolResult result = do_call(run, settings);
    CHECK(result.ok);
    CHECK(result.output.find("hello") != std::string::npos);
    CHECK(result.output.find("exit status 0") != std::string::npos);

    run.argument = "exit 3";
    const tools::ToolResult failed = do_call(run, settings);
    CHECK(!failed.ok);
    CHECK(failed.summary.find("exit 3") != std::string::npos);
}

TEST(a_file_named_two_ways_is_recorded_once) {
    TempDir dir;
    const tools::WorkshopSettings settings = workshop_at(dir.path());

    // An expert names the same file relatively once and absolutely the next
    // time, and both are accepted because both are inside the root. Recording
    // what it typed made "3 files changed" a number about the model's phrasing
    // rather than about the project.
    tools::ToolCall write;
    write.kind     = tools::ToolKind::Write;
    write.argument = "src/calc.py";
    write.content  = "x = 1";
    const tools::ToolResult first = do_call(write, settings);
    CHECK(first.ok);

    write.argument = (dir.path() / "src" / "calc.py").string();
    write.content  = "x = 2";
    const tools::ToolResult second = do_call(write, settings);
    CHECK(second.ok);

    CHECK_EQ(first.changed.size(), std::size_t{1});
    CHECK_EQ(second.changed.size(), std::size_t{1});
    if (first.changed.size() != 1 || second.changed.size() != 1) {
        return;  // reported above; indexing an empty list would crash the run
    }
    CHECK_EQ(first.changed[0], std::string("src/calc.py"));
    CHECK_EQ(second.changed[0], first.changed[0]);
}

TEST(a_command_starts_in_the_project_but_is_not_confined_to_it) {
    TempDir dir;
    const auto root = dir.path() / "project";
    std::filesystem::create_directories(root);
    { std::ofstream(dir.path() / "outside.txt") << "reachable\n"; }

    tools::ToolCall run;
    run.kind     = tools::ToolKind::Run;
#if defined(_WIN32)
    run.argument = "cd";   // cmd has no pwd; a bare cd prints the directory
#else
    run.argument = "pwd";
#endif
    const tools::ToolResult where =
        tools::run_tool(run, workshop_at(root), tools::SearchSettings{}, {});
    CHECK(where.ok);
    CHECK(where.output.find(root.filename().string()) != std::string::npos);

    // And the part worth stating out loud rather than discovering later: a
    // shell can leave. The file verbs are confined; this is not, which is why
    // it is a switch of its own and why the interface says so. Asserting the
    // real behavior here means a future sandbox has to update this test
    // deliberately rather than quietly appearing to have always worked.
#if defined(_WIN32)
    run.argument = "type ..\\outside.txt";
#else
    run.argument = "cat ../outside.txt";
#endif
    const tools::ToolResult escaped =
        tools::run_tool(run, workshop_at(root), tools::SearchSettings{}, {});
    CHECK(escaped.ok);
    CHECK(escaped.output.find("reachable") != std::string::npos);

    // Whereas the same reach through a file verb is refused.
    tools::ToolCall read;
    read.kind     = tools::ToolKind::Read;
    read.argument = "../outside.txt";
    CHECK(!tools::run_tool(read, workshop_at(root), tools::SearchSettings{}, {}).ok);
}

TEST(a_command_that_never_finishes_is_killed) {
    TempDir dir;
    tools::WorkshopSettings settings = workshop_at(dir.path());
    settings.run_timeout_seconds = 1;

    tools::ToolCall run;
    run.kind     = tools::ToolKind::Run;
#if defined(_WIN32)
    // cmd has no sleep, and timeout refuses to run without a console to read
    // from. ping waits a second between echoes.
    run.argument = "ping -n 30 127.0.0.1 > nul";
#else
    run.argument = "sleep 30";
#endif

    const auto start = std::chrono::steady_clock::now();
    const tools::ToolResult result = do_call(run, settings);
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - start);

    // A prompt that waits forever on a stuck command has stopped working.
    CHECK(!result.ok);
    CHECK(elapsed.count() < 10);
    CHECK(result.summary.find("timed out") != std::string::npos);
}

TEST(running_can_be_switched_off_on_its_own) {
    TempDir dir;
    tools::WorkshopSettings settings = workshop_at(dir.path());
    settings.allow_run = false;

    tools::ToolCall run;
    run.kind     = tools::ToolKind::Run;
    run.argument = "echo nope";
    const tools::ToolResult result = do_call(run, settings);
    CHECK(!result.ok);
    // Reading and writing a project you already trusted is one decision;
    // executing arbitrary commands in it is another.
    CHECK(result.output.find("switched off") != std::string::npos);
}

TEST(nothing_runs_while_the_workshop_is_off) {
    TempDir dir;
    tools::WorkshopSettings settings = workshop_at(dir.path());
    settings.enabled = false;

    tools::ToolCall write;
    write.kind     = tools::ToolKind::Write;
    write.argument = "made.txt";
    write.content  = "x";
    CHECK(!do_call(write, settings).ok);
    CHECK(!std::filesystem::exists(dir.path() / "made.txt"));
}

TEST(long_output_keeps_its_head_and_its_tail) {
    std::string log;
    for (int i = 0; i < 500; ++i) {
        log += "line " + std::to_string(i) + "\n";
    }
    const std::string clamped = tools::clamp_output(log, 400);

    CHECK(clamped.size() < log.size());
    // A compiler puts the first error at the top and the summary at the bottom,
    // and the middle of a long log is the part nobody reads.
    CHECK(clamped.find("line 0") != std::string::npos);
    CHECK(clamped.find("line 499") != std::string::npos);
    CHECK(clamped.find("not shown") != std::string::npos);
    CHECK(clamped.find("line 250") == std::string::npos);
}

TEST(the_instructions_only_offer_what_the_settings_allow) {
    tools::WorkshopSettings settings;
    // Off: say nothing. An untrusted folder produces exactly this.
    CHECK(tools::workshop_instructions(settings).empty());

    settings.enabled = true;
    const std::string on = tools::workshop_instructions(settings);
    CHECK(on.find("READ:") != std::string::npos);
    CHECK(on.find("RUN:") != std::string::npos);

    settings.allow_run = false;
    const std::string no_run = tools::workshop_instructions(settings);
    CHECK(no_run.find("READ:") != std::string::npos);
    // Offering a verb that will be refused wastes a whole round trip and
    // teaches the model the protocol is unreliable.
    CHECK(no_run.find("RUN:") == std::string::npos);
}

TEST(a_write_records_what_it_changed) {
    TempDir dir;
    const tools::WorkshopSettings settings = workshop_at(dir.path());
    { std::ofstream(dir.path() / "calc.py") << "def add(a, b):\n    return a - b\n"; }

    tools::ToolCall write;
    write.kind     = tools::ToolKind::Write;
    write.argument = "calc.py";
    write.content  = "def add(a, b):\n    return a + b\n";

    const tools::ToolResult result = do_call(write, settings);
    CHECK(result.ok);
    CHECK(result.summary.find("+1 -1") != std::string::npos);
    CHECK(result.detail.find("-    return a - b") != std::string::npos);
    CHECK(result.detail.find("+    return a + b") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Web search
// ---------------------------------------------------------------------------

TEST(a_query_is_encoded_before_it_becomes_a_url) {
    // The query is whatever the model wrote. An unencoded '&' turns one
    // parameter into two, and an unencoded newline splits the request.
    tools::SearchSettings settings;
    settings.provider = "wikipedia";

    const std::string url = tools::request_url("a&b c=d\ne", settings);
    CHECK(url.find("a%26b%20c%3Dd%0Ae") != std::string::npos);
    CHECK(url.find('\n') == std::string::npos);
    // And what is safe is left alone, so a URL stays readable.
    CHECK(tools::request_url("linux-kernel_v6.1~rc", settings).find(
              "linux-kernel_v6.1~rc") != std::string::npos);
}

TEST(each_provider_builds_the_url_it_needs) {
    tools::SearchSettings settings;

    settings.provider = "wikipedia";
    CHECK(tools::request_url("cats", settings).rfind("https://en.wikipedia.org/w/api.php", 0) == 0);

    // searxng is somebody's own instance, so without its address there is
    // nothing to ask -- and returning a half-built URL would send the query to
    // whatever happened to answer.
    settings.provider = "searxng";
    CHECK(tools::request_url("cats", settings).empty());
    settings.endpoint = "http://localhost:8888/";
    const std::string searx = tools::request_url("cats", settings);
    CHECK_EQ(searx, "http://localhost:8888/search?format=json&q=cats");  // no doubled slash

    settings.provider = "brave";
    CHECK(tools::request_url("cats", settings).rfind("https://api.search.brave.com", 0) == 0);

    // An unknown provider asks nobody.
    settings.provider = "altavista";
    CHECK(tools::request_url("cats", settings).empty());

    // And an empty query is not a search.
    settings.provider = "wikipedia";
    CHECK(tools::request_url("", settings).empty());
}

TEST(a_wikipedia_response_becomes_results) {
    // Trimmed from a real response. The snippet arrives with the matched words
    // wrapped in markup, which an expert should not have to read around.
    const std::string body = R"({"query":{"search":[
        {"title":"List of capitals of France","snippet":"The <span class=\"searchmatch\">capital</span>\n  of France has been Paris"},
        {"title":"Paris","snippet":"Paris is the capital of France"}]}})";

    const std::vector<tools::SearchResult> results = tools::parse_results("wikipedia", body, 5);
    CHECK_EQ(results.size(), std::size_t{2});
    CHECK_EQ(results[0].title, "List of capitals of France");
    CHECK_EQ(results[0].snippet, "The capital of France has been Paris");
    CHECK_EQ(results[0].url, "https://en.wikipedia.org/wiki/List%20of%20capitals%20of%20France");
    CHECK_EQ(results[1].title, "Paris");
}

TEST(the_result_limit_is_honored_whatever_the_provider_sent) {
    const std::string body =
        R"({"results":[{"url":"a","title":"A"},{"url":"b","title":"B"},{"url":"c","title":"C"}]})";
    CHECK_EQ(tools::parse_results("searxng", body, 2).size(), std::size_t{2});
    CHECK_EQ(tools::parse_results("searxng", body, 99).size(), std::size_t{3});
}

TEST(a_response_that_is_not_what_was_expected_yields_nothing) {
    // A rate-limit page, an error object, a truncated body. Every one of these
    // has to come back empty rather than throw out of the engine thread.
    CHECK(tools::parse_results("wikipedia", "<html>rate limited</html>", 5).empty());
    CHECK(tools::parse_results("wikipedia", R"({"error":{"code":"badvalue"}})", 5).empty());
    CHECK(tools::parse_results("searxng",   R"({"results":"not an array"})", 5).empty());
    CHECK(tools::parse_results("brave",     R"({"web":{}})", 5).empty());
    CHECK(tools::parse_results("wikipedia", "", 5).empty());
    CHECK(tools::parse_results("nobody",    R"({"query":{"search":[]}})", 5).empty());
}

TEST(an_expert_asks_to_search_on_a_line_of_its_own) {
    CHECK_EQ(tools::search_request("SEARCH: rust 1.90 release date", ""),
             "rust 1.90 release date");
    CHECK_EQ(tools::search_request("Let me look that up.\nSEARCH: tallest building 2026", ""),
             "tallest building 2026");
    // Models dress it up; the query is still the query.
    CHECK_EQ(tools::search_request("**SEARCH:** who won the 2025 world cup**", ""),
             "who won the 2025 world cup");
    CHECK_EQ(tools::search_request("  SEARCH:   spaced out  ", ""), "spaced out");
}

TEST(an_expert_talking_about_searching_is_not_searching) {
    // The failure that matters: an expert explaining the tool, or quoting the
    // instructions back, must not be taken as using it.
    CHECK(tools::search_request("You can write SEARCH: followed by a query.", "").empty());
    CHECK(tools::search_request("The answer is 42.", "").empty());
    CHECK(tools::search_request("", "").empty());
    // A marker with nothing after it is not a query either.
    CHECK(tools::search_request("SEARCH:", "").empty());
}

TEST(a_models_own_tool_call_is_recognized_as_a_search) {
    // What gpt-oss actually does when told it can search: it ignores the
    // convention it was given and writes a call in its own format, on the
    // channel meant for tool calls -- which arrives here as reasoning, with
    // nothing at all on the channel the user reads.
    CHECK_EQ(tools::search_request(
                 "", R"(We need to search.{"query": "JWST launch date", "topn": 5})"),
             "JWST launch date");

    // Nested objects must not end the scan early.
    CHECK_EQ(tools::search_request("", R"({"args": {"depth": 2}, "query": "nested"})"),
             "nested");
}

TEST(a_model_that_answered_is_not_also_asking_to_search) {
    // The reasoning is only read when nothing was said to the user. Otherwise a
    // programming expert showing you a JSON object with a "query" field would
    // send that field to a search engine.
    CHECK(tools::search_request(R"(Here is the payload: {"query": "select 1"})",
                                R"(I should show them {"query": "select 1"})")
              .empty());
    // Whitespace is not an answer, though.
    CHECK_EQ(tools::search_request("  \n ", R"({"query": "still asking"})"), "still asking");
}

TEST(search_results_are_handed_to_the_expert_as_readable_text) {
    const std::vector<tools::SearchResult> results{
        {"Paris", "https://example.org/paris", "The capital of France."}};
    const std::string text = tools::format_for_model("capital of france", results);
    CHECK(text.find("capital of france") != std::string::npos);
    CHECK(text.find("https://example.org/paris") != std::string::npos);
    CHECK(text.find("The capital of France.") != std::string::npos);

    // Nothing found is said plainly rather than as an empty list, so the expert
    // answers from what it knows instead of inventing a citation.
    const std::string nothing = tools::format_for_model("obscure thing", {});
    CHECK(nothing.find("returned nothing") != std::string::npos);
}

TEST(search_does_nothing_at_all_until_it_is_switched_on) {
    // The whole reason the setting exists: no request leaves the machine while
    // it is off, whatever a model asks for.
    tools::SearchSettings settings;
    CHECK(!settings.enabled);
    std::string error;
    CHECK(tools::search("anything", settings, error).empty());
    CHECK(error.find("off") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Subprocess
// ---------------------------------------------------------------------------

TEST(a_child_process_reports_its_output_and_status) {
    util::Subprocess child;
    std::string error;
#if defined(_WIN32)
    CHECK(child.start(util::shell_command("echo one& echo two 1>&2& exit 3"), {}, {}, error));
#else
    CHECK(child.start({"sh", "-c", "echo one; echo two >&2; exit 3"}, {}, {}, error));
#endif
    CHECK(error.empty());

    std::vector<std::string> lines;
    std::string line;
    while (child.read_line(line)) {
        lines.push_back(line);
    }
    // stdout and stderr are merged, so both appear.
    CHECK_EQ(lines.size(), std::size_t{2});
    CHECK_EQ(child.wait(), 3);
    // wait() is idempotent: the builder calls it from more than one place.
    CHECK_EQ(child.wait(), 3);
}

TEST(a_command_that_does_not_exist_fails_rather_than_hanging) {
    util::Subprocess child;
    std::string error;
#if defined(_WIN32)
    // CreateProcess looks the program up itself and fails on the spot, so on
    // Windows the failure arrives at start() rather than as an exit status.
    CHECK(!child.start({"crucible-no-such-program"}, {}, {}, error));
    CHECK(!error.empty());
#else
    CHECK(child.start({"crucible-no-such-program"}, {}, {}, error));

    std::string line;
    while (child.read_line(line)) {
        // drain
    }
    // execvp failed in the child, which exits 127 the way a shell would.
    CHECK_EQ(child.wait(), 127);
#endif
}

#if !defined(_WIN32)
TEST(a_child_that_ignores_being_asked_to_stop_is_made_to) {
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    // SIGTERM ignored: the deadline asks, and three seconds later insists.
    const util::Ran ran = util::run({"sh", "-c", "trap '' TERM; echo begun; sleep 60"}, {}, {}, 1);
    const double took = std::chrono::duration<double>(Clock::now() - started).count();
    CHECK(ran.started);
    CHECK(ran.timed_out);
    CHECK(ran.output.find("begun") != std::string::npos);
    CHECK(took < 10.0);
}

TEST(a_command_is_over_when_it_is_not_what_it_left_running) {
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    // The background sleep holds the output open long after the command is
    // done; what it printed is all there was.
    const util::Ran ran = util::run({"sh", "-c", "sleep 30 & echo done"}, {}, {}, 20);
    const double took = std::chrono::duration<double>(Clock::now() - started).count();
    CHECK(!ran.timed_out);
    CHECK_EQ(ran.status, 0);
    CHECK(ran.output.find("done") != std::string::npos);
    CHECK(took < 8.0);
}

TEST(output_without_end_is_kept_at_its_start_and_its_end) {
    const util::Ran ran = util::run({"sh", "-c", "echo first; yes 0123456789 | head -n 200000; echo last"},
                                    {}, {}, 20, {}, 64 * 1024);
    CHECK_EQ(ran.status, 0);
    CHECK(ran.output.size() < 70 * 1024);
    CHECK(ran.output.rfind("first\n", 0) == 0);
    CHECK(ran.output.find("bytes not kept") != std::string::npos);
    CHECK(ran.output.size() >= 5 && ran.output.compare(ran.output.size() - 5, 5, "last\n") == 0);
}

TEST(a_stop_ends_a_run) {
    std::atomic<int> asked{0};
    const util::Ran ran = util::run({"sh", "-c", "sleep 30"}, {}, {}, 60,
                                    [&asked] { return ++asked > 10; });
    CHECK(ran.stopped);
    CHECK(!ran.timed_out);
}
#endif

TEST(on_path_finds_real_programs_and_not_invented_ones) {
#if defined(_WIN32)
    CHECK(util::on_path("cmd"));
#else
    CHECK(util::on_path("sh"));
#endif
    CHECK(!util::on_path("crucible-definitely-not-a-program"));
    // An empty requirement means "nothing needed", which is how a backend with
    // no SDK says so.
    CHECK(util::on_path(""));
}

TEST(an_edit_can_say_which_of_two_identical_lines_it_means) {
    const std::string text = "a\nsame\nb\nc\nd\ne\nsame\nf\n";
    std::string error;
    // Not said: refused, with where they are, so nothing has to be read again.
    CHECK(!tools::apply_edit_blocks(text, {tools::EditBlock{"same", "new"}}, error));
    CHECK(error.find("2 times, at lines 2 and 7") != std::string::npos);
    CHECK(error.find("at_line") != std::string::npos);
    // Said, it changes that one and leaves the other.
    auto changed = tools::apply_edit_blocks(text, {tools::EditBlock{"same", "new", 7}}, error);
    CHECK(changed.has_value());
    CHECK_EQ(changed.value_or(""), std::string("a\nsame\nb\nc\nd\ne\nnew\nf\n"));
    // A line or two off, from a read a step ago, is still the nearest one.
    changed = tools::apply_edit_blocks(text, {tools::EditBlock{"same", "new", 3}}, error);
    CHECK_EQ(changed.value_or(""), std::string("a\nnew\nb\nc\nd\ne\nsame\nf\n"));
    // Near neither, or as near one as the other, is not a choice.
    CHECK(!tools::apply_edit_blocks(text, {tools::EditBlock{"same", "new", 40}}, error));
    const std::string close = "same\nx\nsame\n";
    CHECK(!tools::apply_edit_blocks(close, {tools::EditBlock{"same", "new", 2}}, error));
    // By its lines too, with the indentation set aside.
    const std::string indented = "  one\n  two\nmid\n  one\n  two\n";
    changed = tools::apply_edit_blocks(indented, {tools::EditBlock{"one\ntwo", "both", 4}}, error);
    CHECK_EQ(changed.value_or(""), std::string("  one\n  two\nmid\n  both\n"));

    // The native call says it as at_line, and the block keeps it.
    std::string why;
    const auto call = tools::call_from_native(
        "edit_file", R"({"path":"a.txt","search":"same","replace":"new","at_line":7})", why);
    CHECK(call.has_value());
    if (call) {
        const auto blocks = tools::parse_edit_blocks(call->content, error);
        CHECK_EQ(blocks.size(), std::size_t{1});
        if (!blocks.empty()) {
            CHECK_EQ(blocks[0].line, std::size_t{7});
            CHECK_EQ(blocks[0].search, std::string("same"));
        }
    }
    // Text that only looks like a marker with a line stays text.
    CHECK(tools::parse_edit_blocks("<<<<<<< SEARCH line x\na\n=======\nb\n>>>>>>> REPLACE\n", error).empty());
}

TEST(a_call_still_being_written_is_read_as_far_as_it_goes) {
    // A page's contents arrive a token at a time, and are shown as they do:
    // the arguments are not JSON until the call is finished.
    const std::string whole = R"({"path": "site/index.html", "content": "<h1>Hi</h1>\n<p>\"quoted\" \u00e9</p>"})";
    CHECK_EQ(tools::partial_argument(whole, "path").value_or("?"), std::string("site/index.html"));
    CHECK_EQ(tools::partial_argument(whole, "content").value_or("?"),
             std::string("<h1>Hi</h1>\n<p>\"quoted\" \xc3\xa9</p>"));
    // Cut off in the middle of the contents, and in the middle of an escape.
    CHECK_EQ(tools::partial_argument(R"({"path": "a.py", "content": "print(1)\nprin)", "content").value_or("?"),
             std::string("print(1)\nprin"));
    CHECK_EQ(tools::partial_argument(R"({"path": "a.py", "content": "x\)", "content").value_or("?"),
             std::string("x"));
    CHECK_EQ(tools::partial_argument(R"({"path": "a.py", "content": "x\u00)", "content").value_or("?"),
             std::string("x"));
    // A key not written yet, and one whose value has not started.
    CHECK(!tools::partial_argument(R"({"path": "a.py")", "content").has_value());
    CHECK_EQ(tools::partial_argument(R"({"path": "a.py", "content": )", "content").value_or("?"), std::string());
    CHECK(!tools::partial_argument(R"({"pa)", "path").has_value());
    // A number, and a key after an object.
    CHECK_EQ(tools::partial_argument(R"({"at_line": 12, "path": "b.css"})", "at_line").value_or("?"),
             std::string("12"));
    CHECK_EQ(tools::partial_argument(R"({"o": {"x": [1, "}"]}, "path": "c")", "path").value_or("?"),
             std::string("c"));
    CHECK(!tools::partial_argument("not json", "path").has_value());
}

TEST(a_file_being_written_in_the_lines_a_model_is_told_to_write_is_seen_as_it_is) {
    const auto writing = tools::writing_in_text("I will make it.\n\nWRITE: app.js\n```js\nconst a = 1;\nconst b");
    CHECK(writing.has_value());
    if (writing) {
        CHECK_EQ(writing->verb, std::string("write"));
        CHECK_EQ(writing->path, std::string("app.js"));
        CHECK_EQ(writing->text, std::string("const a = 1;\nconst b"));
    }
    CHECK(writing && !writing->done);
    // Finished, the fence is not part of it.
    const auto done = tools::writing_in_text("WRITE: a.txt\n```\nhello\n```\n");
    CHECK(done.has_value() && done->text == "hello\n" && done->done);
    // An EDIT's blocks, open and then closed.
    const auto edit = tools::writing_in_text("EDIT: style.css\n<<<<<<< SEARCH\na\n");
    CHECK(edit.has_value() && edit->verb == "edit" && edit->path == "style.css" && !edit->done);
    const auto edited = tools::writing_in_text("EDIT: style.css\n<<<<<<< SEARCH\na\n=======\nb\n>>>>>>> REPLACE\n");
    CHECK(edited.has_value() && edited->done);
    // In a model's own tags, which are no part of the file's name.
    const auto tagged = tools::writing_in_text("I will.<tool_call>WRITE: app.js</arg_value>\n```js\nconst a");
    CHECK(tagged.has_value() && tagged->path == "app.js" && tagged->text == "const a" && !tagged->done);
    // A mention in a sentence is not a write, and nor is a reply without one.
    CHECK(!tools::writing_in_text("Then I will WRITE: the file.").has_value());
    CHECK(!tools::writing_in_text("Nothing to write here.").has_value());
}
