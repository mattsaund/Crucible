// SPDX-License-Identifier: MIT
//
// The workshop: what an expert can do to a project rather than say about it.
//
// Reading a file, writing one, listing a directory, running a command, looking
// something up, and asking the user a question -- and, beyond the folder, the
// things a person at this machine can do that an expert building software
// needs too: read a page off the web, use git and GitHub, run Python, leave a
// server running, and see and work the screen. Together with the loop a prompt
// is worked in, these are what make Crucible able to work on a project over an
// hour instead of answering one question about it.
//
// Three things are load-bearing here and none of them is the tool list.
//
// The first is that every path LIST, READ and WRITE are given is resolved
// inside one root and anything that escapes it is refused. An expert that can
// write outside the project is not a coding assistant, it is a remote shell,
// and the difference has to be structural rather than a matter of the model
// behaving.
//
// RUN is the exception, and it is worth being exact about rather than
// comfortable. The command starts with the project root as its working
// directory, and that is the whole of the containment: a shell can `cd`
// anywhere, read anything the user can read, and reach the network. This was
// observed rather than reasoned about -- an expert given a cook wrote
// `RUN: cd /tmp/... && grep -r add src/` and it ran, exactly as a shell should.
//
// That is not a hole to be plugged with a blocklist. `cd`, `..`, `$(...)`, an
// absolute path and `find /` are five ways to do the same thing and there are
// fifty more; refusing a subset while claiming confinement would be worse than
// saying plainly what this is. Real confinement means a sandbox -- bubblewrap,
// Landlock, seatbelt -- which is per-platform and is not here yet. So RUN is a
// second switch, off-able on its own, and the interface says what it does:
// letting a model edit a project you already trusted and letting it run
// commands as you are different decisions, and only one of them is bounded by
// a directory. GIT, GH, PYTHON and START are RUN by other names, bounded the
// same way, and are offered under the same switch; FETCH leaves the machine
// and is under the web switch; the screen verbs are under a switch of their
// own, because they are bounded by nothing at all.
//
// The second is that all of this is off until it is switched on, and the folder
// has to have been trusted. `crucible` is meant to be run by cd-ing into a
// project, and the trust gate has always said it would eventually read and
// write files there. This is that.
//
// The third is that the protocol is text. llama.cpp applies a chat template, it
// does not negotiate a tool schema, and Crucible cannot know which model is in
// the seat -- a convention every model can follow beats one that only the
// tool-trained ones can. This is the same reasoning, and the same shape, as the
// `SEARCH:` line in web_search.hpp.
#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

#include "crucible/llm/model_host.hpp"
#include "crucible/tools/attachments.hpp"
#include "crucible/tools/mcp.hpp"
#include "crucible/tools/processes.hpp"
#include "crucible/tools/web_search.hpp"

namespace crucible::tools {

/// What an expert asked to do.
enum class ToolKind {
    None,
    List,    ///< LIST: <dir>
    Read,    ///< READ: <file>   -- text, a document's text, or a picture
    Write,   ///< WRITE: <file>, followed by a block
    Edit,    ///< EDIT: <file>, followed by SEARCH/REPLACE blocks: part of a file
    Find,    ///< FIND: <text or /pattern/> [in <glob>] -- the lines that have it
    Render,  ///< RENDER: <page> to <out.pdf|out.png> [at WxH] -- drawn by the browser
    Mcp,     ///< TOOL: <server>/<tool>, then its arguments as JSON -- an MCP server's tool
    Run,     ///< RUN: <command>, in the project root but not confined to it;
             ///< RUN bash: / RUN powershell: and so on name the shell
    Search,  ///< SEARCH: <query>
    Ask,     ///< ASK: <question>   -- a question for the person, not run
    Note,    ///< NOTE: <what it is doing>, shown, no effect
    Done,    ///< DONE: <summary>   -- this piece of work is finished
    /// HANDOFF: <the next step> -- sends that line through the delegator,
    /// which may put a different expert in the seat to carry on with it. How a
    /// programming expert that has finished the code says the next thing
    /// needed is documentation.
    Handoff,

    Fetch,      ///< FETCH: <url>        -- a page off the web, as its text
    Git,        ///< GIT: <arguments>    -- git, in the project
    Gh,         ///< GH: <arguments>     -- GitHub's command line, in the project
    Python,     ///< PYTHON:  then a fenced block, run on Crucible's own Python
    Start,      ///< START: <command>    -- run it and leave it running
    Stop,       ///< STOP: <name>        -- a process START began
    Logs,       ///< LOGS: <name>        -- what it has printed; no name lists them

    Screenshot, ///< SCREENSHOT:         -- a picture of the screen
    Click,      ///< CLICK: <x> <y> [right|middle] [double]
    Move,       ///< MOVE: <x> <y>
    Type,       ///< TYPE: <text>, or a fenced block of it
    Key,        ///< KEY: <combination>  -- enter, ctrl+c, cmd+shift+s
    Scroll,     ///< SCROLL: up|down|left|right [notches]
};

std::string_view tool_kind_name(ToolKind kind);

struct ToolCall {
    ToolKind    kind = ToolKind::None;
    /// The path, command, query, question or summary on the verb's line.
    std::string argument;
    /// The body of a WRITE, an EDIT, a PYTHON or a fenced TYPE. Empty for
    /// every other verb.
    std::string content;
    /// The shell a RUN named -- "bash", "powershell" -- or empty for the
    /// platform's own.
    std::string shell;
    /// The line of a second call in the same answer, which is not run: the
    /// result says so, and the model sends it again.
    std::string unrun;
};

/// What happened, in the two registers it has to be reported in: `output` goes
/// back to the model, `summary` goes on screen and into the journal.
struct ToolResult {
    bool        ok = false;
    std::string output;
    std::string summary;

    /// The long form, for a reader rather than for the model: a diff for a
    /// WRITE, the captured output for a RUN. Kept apart from `summary` because
    /// a journal has to stay scannable -- this is what a step expands into,
    /// not what it says at rest.
    std::string detail;

    /// Paths this call changed, relative to the root. The record of what a
    /// prompt actually did to the project.
    std::vector<std::string> changed;

    /// Pictures the call produced -- a screenshot, a READ of a picture -- for
    /// a model that can see one. `output` carries the words read off each for
    /// a model that cannot, when tesseract is here to read them.
    std::vector<attach::Image> pictures;

    /// Where the picture was written, when it was: what a journal keeps of a
    /// screenshot, so the window can show it without the journal carrying
    /// the bytes.
    std::string picture_path;
};

struct WorkshopSettings {
    /// Off until switched on, like web search and for the same reason.
    bool enabled = false;

    /// Every path is resolved inside this and anything that escapes is refused.
    /// Normally the project directory the user started Crucible in.
    std::filesystem::path root;

    /// Whether RUN is available -- and with it GIT, GH, PYTHON, START, STOP and
    /// LOGS, which are commands by other names.
    ///
    /// Reading and writing a project you already trusted is one decision;
    /// executing arbitrary commands as you is another, and some people will
    /// want the first without the second. It is a separate switch because a
    /// command is not bounded by the root the way a path is -- see the note at
    /// the top of this file.
    bool allow_run = true;

    /// Whether FETCH is available. The same switch as web search: both leave
    /// the machine.
    bool web = false;

    /// Whether the screen verbs are available. See tools/computer.hpp, and
    /// ToolsConfig::computer_control for why this is a switch of its own.
    bool computer_control = false;

    /// The model a result goes back to sees pictures: a screenshot or a
    /// picture READ is handed over as one, without its words read off it
    /// first, which takes seconds a picture at a time.
    bool sees_pictures = false;

    /// Crucible's own Python, for PYTHON. Empty when it is not installed,
    /// which the verb then says.
    std::filesystem::path python;

    /// Where a screenshot or a snippet is written. paths::scratch_dir().
    std::filesystem::path scratch;

    /// The session's running programs, for START, STOP and LOGS. Null refuses
    /// them -- a workshop with nowhere to keep a process.
    Processes* processes = nullptr;

    /// The MCP servers, whose tools TOOL calls. Owned by the engine; null
    /// offers none. See mcp.hpp.
    mcp::Hub* mcp = nullptr;

    /// How long a single command may take before it is killed. A build of a
    /// project is minutes; a command that has not finished in this long is
    /// stuck, and a prompt that waits forever on it has stopped working.
    int run_timeout_seconds = 120;

    /// Each line a command prints, as it prints it, for whoever is watching
    /// the turn: RUN and PYTHON say what they are doing while they do it, not
    /// only once they are done. Called on a thread of the command's own, and
    /// left empty by everything that is not watched.
    std::function<void(std::string_view)> on_output;

    /// How much of a command's output comes back to the model.
    ///
    /// A test suite can print a megabyte, and feeding that to an expert with an
    /// 8k context does not fail loudly -- it silently pushes the actual task out
    /// of the window. Truncation keeps the head and the tail, because a
    /// compiler puts the first error at the top and the summary at the bottom.
    std::size_t max_output_bytes = 6000;

    /// How much of a file a READ returns, for the same reason.
    std::size_t max_read_bytes = 32000;

    /// How much of a page a FETCH returns.
    std::size_t max_fetch_chars = 12000;

    /// How many entries a LIST returns.
    std::size_t max_entries = 200;
};

/// The first tool call in a reply, or nothing when the expert is just talking.
///
/// `reasoning` is consulted only when `answer` has none, which is the same rule
/// web_search follows: a model that has written something for the user is
/// answering, not calling a tool, and a programming expert's reply about a
/// shell command is not a request to run it.
std::optional<ToolCall> parse_tool_call(std::string_view answer, std::string_view reasoning);

/// Where a reply being written starts to make up what it has just asked for,
/// or npos: a READ, a LIST or a FIND, and then its answer, in a fence or with
/// READ's own numbers. A small model that starts on one can go on with it,
/// file after file, until its context is full, and is shown it again beside
/// the real one. The call is all of it that is wanted. `from` is where the
/// piece that has just been added begins: only its lines are looked at, each
/// with what is above it.
std::size_t makes_up_what_it_asked_for(std::string_view answer, std::size_t from = 0);

/// What a RENDER asks for: a page, the file it is drawn into and how large.
struct Drawing {
    std::string page;
    std::string file;
    int         width  = 1280;
    int         height = 800;
};

/// A RENDER's words, "index.html to page.png at 1280x800", and what small
/// models write for them: an arrow for "to", a size in parentheses or after a
/// comma, a command's options, or a page and nothing else, which is then
/// drawn into a picture beside it. No page when only the file is named.
Drawing read_render(std::string_view words);

/// The verb a reply was reaching for but wrote wrongly, or None.
///
/// A line that opens with WRITE, RUN, ASK or DONE and no colon is a tool call
/// with a typo in it, not prose -- but it cannot be executed, because the
/// argument is not reliably an argument. `WRITE /path "fixed the bug"` means
/// the quoted text as a description, and obeying it would put the description
/// into the file instead of the code.
///
/// So it is detected rather than guessed at, and the caller answers with the
/// syntax. Returns None for a reply that was not trying to call anything.
ToolKind attempted_tool_call(std::string_view answer, std::string_view reasoning);

/// A WRITE or an EDIT written after a sentence on its line, "Here it is.
/// WRITE: style.css", with what goes with it (a fence, an edit's block) on the
/// lines after. A call starts a line, so this is prose to parse_tool_call,
/// and running it could run a command an answer only mentions. With its body
/// after it, though, it was meant, and the caller says where it goes. None
/// for anything else, a RUN in a sentence included.
ToolKind call_inside_a_line(std::string_view answer, std::string_view reasoning);

/// Resolve `relative` inside `root`.
///
/// Returns nothing when the result would be outside it -- an absolute path, a
/// `..` that climbs past the top, or a symlink pointing away. Symlinks are
/// resolved before the check rather than after, because a link is exactly how
/// you would get out of a directory that only compared strings.
///
/// The path does not have to exist: this is also how a WRITE decides where a
/// new file may go.
std::optional<std::filesystem::path> resolve_in_root(const std::filesystem::path& root,
                                                     std::string_view relative);

/// Whether `target` could be a file's path rather than a sentence: what a
/// WRITE or an EDIT is refused for failing. Asked before an edit is put to the
/// person too, so nobody is asked to approve a file named after a sentence.
bool plausible_path(std::string_view target);

/// Keep the head and the tail of `text`, with a line in the middle saying what
/// was dropped. Returns `text` unchanged when it already fits.
std::string clamp_output(std::string_view text, std::size_t limit);

/// One change an EDIT asks for: the lines as they are, and what they become.
struct EditBlock {
    std::string search;
    std::string replace;
    /// The line the text starts on, from 1, for text the file has more than
    /// once. Zero when the block does not say.
    std::size_t line = 0;
};

/// The SEARCH/REPLACE blocks in an EDIT's body. Empty, with `error` saying
/// why, when there are none or one is not closed.
///
/// The shape is the one many code models were taught on -- seven angle
/// brackets, SEARCH, the old lines, seven equals signs, the new lines, seven
/// angle brackets, REPLACE -- and it is read forgivingly: five to nine of
/// each marker, any case, with or without a fence around the blocks. The
/// opening marker may name a line, "<<<<<<< SEARCH line 52": see EditBlock.
std::vector<EditBlock> parse_edit_blocks(std::string_view body, std::string& error);

/// `text` with `blocks` applied in order, or nothing with `error` saying
/// which block did not apply and why.
///
/// Each SEARCH must be found exactly once. When it is not found as written it
/// is looked for line by line with the indentation and trailing spaces set
/// aside -- a model copying lines out of a numbered READ gets those wrong
/// more often than anything else -- and the replacement is indented as the
/// lines it replaces were. Found more than once is refused rather than
/// guessed at, with the lines it is on, unless the block names one of them
/// (within a line or two: it was read a step ago). Changing the wrong one of
/// two identical lines is worse than being asked which. An empty SEARCH on an
/// empty or missing file is the whole of it.
std::optional<std::string> apply_edit_blocks(const std::string& text, const std::vector<EditBlock>& blocks,
                                             std::string& error);

/// What an EDIT would leave the file as, without writing it: the question an
/// approval puts to the person. Nothing, with `error`, when it would not
/// apply -- the EDIT then fails with that same reason.
std::optional<std::string> edited_contents(const ToolCall& call, const WorkshopSettings& settings,
                                           std::string& error);

/// A WRITE as what it means, whichever way a small model put it. With
/// SEARCH/REPLACE blocks for its contents it is an EDIT of the file, or the new
/// lines themselves when there is no such file yet: one in seven of theirs is
/// like that, and each went into the file with its markers. And the line numbers
/// READ shows are no part of the file. Any other call comes back as it is.
ToolCall as_meant(const ToolCall& call, const WorkshopSettings& settings);

/// Whether `path` -- relative, with forward slashes -- matches `glob`. `*`
/// is any run within a name, `**` any run of names, `?` one character,
/// `{ts,tsx}` either; a glob with no slash is matched against the file's
/// name alone, so `*.css` finds every stylesheet wherever it is.
bool glob_matches(std::string_view glob, std::string_view path);

/// A glob made ready once, for matching many paths against it.
class Glob {
public:
    explicit Glob(std::string_view glob);
    bool matches(std::string_view path) const;

private:
    bool       whole_path_ = false;   ///< it has a slash, so it is about the whole path
    bool       valid_      = false;
    std::regex pattern_;
};

/// Do it.
///
/// Blocking -- a RUN can take the whole timeout -- so call it from the engine
/// thread. `cancel` is checked while a command runs, which is what makes Stop
/// during a prompt stop the command rather than wait for it.
///
/// ToolKind::Ask, ToolKind::Done and ToolKind::Handoff are not executed here:
/// they are answers to the loop rather than actions.
ToolResult run_tool(const ToolCall& call, const WorkshopSettings& settings,
                    const SearchSettings& search, const CancelCallback& cancel);

/// What to add to an expert's system prompt so it knows the workshop is there.
/// Lists only the verbs the settings actually allow.
///
/// A turn ends when the expert stops calling tools and writes something for
/// the person who asked, so DONE is not offered: it would invite a reply that
/// ends in a status line instead of an answer. HANDOFF is, since the next step
/// can go to another expert mid-prompt.
std::string workshop_instructions(const WorkshopSettings& settings);

/// The shells RUN may name, and the argv that runs `command` in `shell`.
/// Empty when `shell` is not one of them.
bool known_shell(std::string_view shell);
std::vector<std::string> shell_argv(std::string_view shell, const std::string& command);

}  // namespace crucible::tools
