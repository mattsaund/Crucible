// SPDX-License-Identifier: MIT
//
// Parsing the tool protocol, and carrying out what it asks for.
//
// workshop.hpp says what the tools are and why they are bounded the way they
// are; this is how a line of model output becomes an action. Three stages:
// verb_of finds the verb a line opens with, parse_tool_call turns the line and
// any fenced body into a ToolCall, and run_tool dispatches to the do_* that
// carries it out.
//
// The parsing is more defensive than it looks, and each guard is here because
// a cook was lost to what it prevents.
//
//   - A verb only counts at the start of a line. An expert explaining that you
//     should "RUN: make test" is writing prose, and running it is not what it
//     asked for.
//   - The colon is optional for LIST and READ and required for the rest, since
//     misreading a read costs a turn and misreading a write costs a file. See
//     colon_optional.
//   - A WRITE target that looks like a sentence is refused outright, because a
//     model that means its text as a description will otherwise get a file
//     named after it. See plausible_path.
//   - attempted_tool_call spots the near-misses -- the right verb in the wrong
//     shape -- so the loop can answer with the syntax instead of treating a
//     malformed call as an answer.
//
// The containment itself is resolve_in_root, and its order is the point:
// weakly_canonical runs first, so a symlink is followed before anything is
// compared, and the comparison is component by component rather than on the
// strings. Both matter, and neither is obvious from the outside.
#include "crucible/tools/workshop.hpp"
#include "crucible/util/text.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <exception>
#include <fstream>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <system_error>
#include <thread>
#include <iterator>
#include <limits>
#include <map>
#include <utility>

#include "crucible/tools/computer.hpp"
#include "crucible/tools/fetch.hpp"
#include "crucible/tools/git.hpp"
#include "crucible/util/diff.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/platform.hpp"
#include "crucible/util/subprocess.hpp"

namespace crucible::tools {
namespace {

struct Verb {
    std::string_view word;
    ToolKind         kind;
};

// Upper case, followed by a colon. Upper case because it is what a model
// reliably reproduces from an instruction and what almost never occurs by
// accident in prose, and a colon because it makes the argument obvious.
//
// Longer words before shorter ones that share a start, so SCREENSHOT is
// tried before SCROLL and neither is mistaken for the other.
constexpr std::array<Verb, 27> kVerbs{{
    {"LIST",       ToolKind::List},
    {"READ",       ToolKind::Read},
    {"WRITE",      ToolKind::Write},
    {"EDIT",       ToolKind::Edit},
    {"FIND",       ToolKind::Find},
    {"RENDER",     ToolKind::Render},
    {"TOOL",       ToolKind::Mcp},
    {"RUN",        ToolKind::Run},
    {"SEARCH",     ToolKind::Search},
    {"ASK",        ToolKind::Ask},
    {"NOTE",       ToolKind::Note},
    {"DONE",       ToolKind::Done},
    {"HANDOFF",    ToolKind::Handoff},
    {"FETCH",      ToolKind::Fetch},
    {"GIT",        ToolKind::Git},
    {"GH",         ToolKind::Gh},
    {"PYTHON",     ToolKind::Python},
    {"START",      ToolKind::Start},
    {"STOP",       ToolKind::Stop},
    {"LOGS",       ToolKind::Logs},
    {"SCREENSHOT", ToolKind::Screenshot},
    {"CLICK",      ToolKind::Click},
    {"MOVE",       ToolKind::Move},
    {"TYPE",       ToolKind::Type},
    {"KEY",        ToolKind::Key},
    {"SCROLL",     ToolKind::Scroll},
    {"LOOK",       ToolKind::Screenshot},   // what a model writes when it means a screenshot
}};

std::string trim(std::string_view text) {
    while (!text.empty() && (std::isspace(static_cast<unsigned char>(text.front())) != 0)) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (std::isspace(static_cast<unsigned char>(text.back())) != 0)) {
        text.remove_suffix(1);
    }
    return std::string(text);
}

/// Strip the punctuation a model wraps a path in.
///
/// Measured, not guessed: a 1.2B expert asked to list a directory wrote
/// ``LIST: `calc.py` `` forty times in a row and was told forty times that
/// "`calc.py`" was not a directory. Models quote paths because prose quotes
/// paths, and refusing the quoted form buys nothing -- a file called
/// "`calc.py`" with the backticks in its name does not exist.
std::string unquote(std::string_view text) {
    std::string out = trim(text);
    while (out.size() >= 2) {
        const char front = out.front();
        const char back  = out.back();
        const bool paired = (front == '`'  && back == '`')
                         || (front == '"'  && back == '"')
                         || (front == '\'' && back == '\'');
        if (!paired) {
            break;
        }
        out = trim(std::string_view(out).substr(1, out.size() - 2));
    }
    return out;
}

/// Whether a colon may be left off this verb.
///
/// Models drop it. Measured: an expert given a cook wrote `WRITE /path "text"`
/// and `READ /path` for a solid minute, and every one was read as prose because
/// of one character.
///
/// Accepting the colon-less form is only safe where being wrong is free, so it
/// is allowed for the two read-only verbs whose argument is a single path, and
/// refused for everything else. `RUN the tests first` is a sentence, and
/// executing it because it opens with a verb would be much worse than not
/// running it. `WRITE /path "some text"` is worse still: the model that writes
/// that means the text as a description, and obeying it would put the
/// description into the file in place of the code.
///
/// The loop notices the colon-less form of the strict verbs and replies with
/// the syntax rather than guessing -- see nudge_for in the orchestrator's
/// steps.py.
bool colon_optional(ToolKind kind) {
    return kind == ToolKind::List || kind == ToolKind::Read;
}

/// Whether the verb's argument is a name or a command line: names are
/// unquoted, commands are kept as written, because quoting means something to
/// a shell, to git and to a keyboard.
bool keeps_argument_verbatim(ToolKind kind) {
    return kind == ToolKind::Run || kind == ToolKind::Git || kind == ToolKind::Gh
        || kind == ToolKind::Start || kind == ToolKind::Type || kind == ToolKind::Python;
}

/// The verb a line opens with, or None.
///
/// The line must *begin* with it, ignoring indentation. A sentence that happens
/// to contain "RUN:" halfway through is prose, and treating it as a call is how
/// an expert explaining a command ends up executing it.
///
/// `RUN bash: ...` names a shell: the verb, a space, a known shell's name and
/// the colon. A RUN followed by a space and anything else is still prose.
ToolKind verb_of(std::string_view line, std::string& argument, std::string& shell) {
    std::string trimmed = trim(line);
    shell.clear();
    // A call in square brackets on a line of its own, "[EDIT: style.css]", as
    // LFM2.5 wrote one above an edit's blocks: the brackets are set aside. Only
    // a whole line with no other bracket in it, so a link or a ticked box in a
    // list is still prose, and LFM2's "[WRITE(path=...)]" is still its own.
    if (trimmed.size() > 2 && trimmed.front() == '[' && trimmed.back() == ']'
        && trimmed.find_first_of("[]", 1) == trimmed.size() - 1) {
        trimmed = trim(std::string_view(trimmed).substr(1, trimmed.size() - 2));
    }
    for (const Verb& verb : kVerbs) {
        if (trimmed.size() <= verb.word.size() ||
            trimmed.compare(0, verb.word.size(), verb.word) != 0) {
            continue;
        }
        const char after = trimmed[verb.word.size()];
        std::size_t rest = verb.word.size() + 1;
        bool separated = after == ':'
                      || (colon_optional(verb.kind) && (after == ' ' || after == '\t'));
        if (!separated && verb.kind == ToolKind::Run && after == ' ') {
            // "RUN zsh: ls": the word between the verb and the colon is the shell.
            const std::size_t colon = trimmed.find(':', rest);
            if (colon != std::string::npos) {
                const std::string named = format::to_lower(trim(trimmed.substr(rest, colon - rest)));
                if (known_shell(named)) {
                    shell     = named;
                    rest      = colon + 1;
                    separated = true;
                }
            }
        }
        if (!separated) {
            continue;
        }
        argument = trim(std::string_view(trimmed).substr(rest));
        if (!keeps_argument_verbatim(verb.kind)) {
            argument = unquote(argument);
        }
        return verb.kind;
    }
    return ToolKind::None;
}

std::vector<std::string> split_lines(std::string_view text) {
    std::vector<std::string> lines;
    std::string              line;
    std::istringstream       stream{std::string(text)};
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(std::move(line));
    }
    return lines;
}

bool is_fence(const std::string& line) {
    const std::string trimmed = trim(line);
    return trimmed.rfind("```", 0) == 0 || trimmed.rfind("~~~", 0) == 0;
}

/// The fence a line is: its character and how many of it, how far in it
/// starts, and whether anything follows -- a language, "```bash" -- or it is
/// bare.
struct Fence {
    char        mark   = '\0';
    std::size_t length = 0;
    std::size_t indent = 0;
    bool        bare   = false;
};

Fence fence_of(const std::string& line) {
    const std::string trimmed = trim(line);
    Fence fence;
    if (trimmed.empty() || (trimmed.front() != '`' && trimmed.front() != '~')) {
        return fence;
    }
    std::size_t run = 0;
    while (run < trimmed.size() && trimmed[run] == trimmed.front()) {
        ++run;
    }
    if (run >= 3) {
        fence.mark   = trimmed.front();
        fence.length = run;
        fence.indent = line.find(trimmed.front());
        fence.bare   = run == trimmed.size();
    }
    return fence;
}

/// Which marker a line is, by its run of one character and the word after.
enum class Marker { None, Search, Divider, Replace };

/// The number in "search line 52", the rest of an opening marker that names
/// a line. Zero for anything else.
std::size_t search_line_of(const std::string& word) {
    constexpr std::string_view head = "search line ";
    if (word.rfind(head, 0) != 0 || word.size() == head.size() || word.size() > head.size() + 9) {
        return 0;
    }
    std::size_t number = 0;
    for (std::size_t i = head.size(); i < word.size(); ++i) {
        if (word[i] < '0' || word[i] > '9') {
            return 0;
        }
        number = number * 10 + static_cast<std::size_t>(word[i] - '0');
    }
    return number;
}

/// The line an opening marker names, or zero.
std::size_t line_on_marker(const std::string& line) {
    const std::string text = trim(line);
    const std::size_t word = text.find_first_not_of('<');
    return word == std::string::npos ? 0 : search_line_of(format::to_lower(trim(text.substr(word))));
}

Marker marker_of(const std::string& line) {
    const std::string text = trim(line);
    if (text.empty()) {
        return Marker::None;
    }
    const char first = text.front();
    std::size_t run = 0;
    while (run < text.size() && text[run] == first) {
        ++run;
    }
    if (run < 5 || run > 9) {
        return Marker::None;
    }
    const std::string word = format::to_lower(trim(text.substr(run)));
    if (first == '<' && (word == "search" || word == "find" || word == "original" || word == "head"
                         || search_line_of(word) > 0)) {
        return Marker::Search;
    }
    if (first == '=' && word.empty()) {
        return Marker::Divider;
    }
    // "<<<<<<< REPLACE" over the new lines, where ======= belongs.
    if (first == '<' && (word == "replace" || word == "updated")) {
        return Marker::Divider;
    }
    // With no word after it, or another: ">>>>>>> SEARCH", and git's own, a branch.
    if (first == '>' && word.find_first_of(" \t") == std::string::npos) {
        return Marker::Replace;
    }
    return Marker::None;
}

/// Whether what comes after the line before `next` is an edit's blocks, with or
/// without a fence round them.
bool opens_a_block(const std::vector<std::string>& lines, std::size_t next) {
    const auto said = [&lines](std::size_t at) {
        while (at < lines.size() && trim(lines[at]).empty()) {
            ++at;
        }
        return at;
    };
    next = said(next);
    if (next < lines.size() && is_fence(lines[next])) {
        next = said(next + 1);
    }
    return next < lines.size() && marker_of(lines[next]) == Marker::Search;
}

/// Whether a line that opens with a verb only says something. "EDIT: Added a
/// short note about the summary." is how a small model reports the edit it has
/// made, and "STOP: Nothing further is needed." how it finishes. Taken for calls
/// they failed, each a word off the last, fifty-seven times in one prompt.
///
/// `next` is the line after it. With a block or a fence there it is a call whose
/// path went wrong, and is told so.
bool only_says(const ToolCall& call, const std::vector<std::string>& lines, std::size_t next) {
    std::istringstream in(call.argument);
    std::size_t words = 0;
    for (std::string word; in >> word;) {
        ++words;
    }
    if (call.kind == ToolKind::Stop || call.kind == ToolKind::Logs) {
        return words >= 3;   // and a process is named in one
    }
    if (call.kind != ToolKind::Edit && call.kind != ToolKind::Write) {
        return false;
    }
    if (words < 3 || (words < 6 && std::strchr(".!?", call.argument.back()) == nullptr)) {
        return false;
    }
    while (next < lines.size() && trim(lines[next]).empty()) {
        ++next;
    }
    return next >= lines.size()
        || (!is_fence(lines[next]) && trim(lines[next]) != "<<<" && marker_of(lines[next]) == Marker::None);
}

/// Whether a file called `path` has fenced blocks of its own in it as a rule:
/// Markdown, or words with no format named.
bool holds_fences(const std::string& path) {
    const std::string kind = format::to_lower(std::filesystem::path(path).extension().string());
    return kind.empty() || kind == ".md" || kind == ".markdown" || kind == ".mdx" || kind == ".rst"
        || kind == ".txt" || kind == ".adoc";
}

/// The file a line is only the name of, as a model heads the next one:
/// "README.md", "**README.md**", "### `README.md`:". Empty for any other line.
std::string only_a_name(const std::string& line) {
    std::string name = trim(line);
    const std::size_t from = name.find_first_not_of("#*`- \t");
    const std::size_t to   = name.find_last_not_of("*`: \t");
    if (from == std::string::npos || to == std::string::npos || to < from) {
        return {};
    }
    name = name.substr(from, to - from + 1);
    const std::size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0 || name.size() - dot < 2 || name.size() - dot > 9
        || !plausible_path(name)) {
        return {};
    }
    return std::all_of(name.begin() + static_cast<std::ptrdiff_t>(dot) + 1, name.end(),
                       [](unsigned char c) { return std::isalnum(c) != 0; })
                   && std::isalpha(static_cast<unsigned char>(name[dot + 1])) != 0
               ? name
               : std::string();
}

/// Whether `line` starts with READ's number: digits and a tab.
bool read_numbered(std::string_view line) {
    std::size_t at = 0;
    while (at < line.size() && line[at] == ' ') {
        ++at;
    }
    const std::size_t digits = at;
    while (at < line.size() && std::isdigit(static_cast<unsigned char>(line[at])) != 0) {
        ++at;
    }
    return at > digits && at - digits <= 6 && at < line.size() && line[at] == '\t';
}

/// The next line with anything on it, from `at`. Past the end when there is none.
std::size_t next_said(const std::vector<std::string>& lines, std::size_t at) {
    while (at < lines.size() && trim(lines[at]).empty()) {
        ++at;
    }
    return at;
}

/// Whether what follows a closing fence is another call: the next file, or a
/// command to try this one with. `from` is the line after that fence, and only
/// what comes before the next one is looked at.
bool another_call(const std::vector<std::string>& lines, std::size_t from) {
    const std::size_t first = next_said(lines, from);
    for (std::size_t at = first; at < lines.size() && fence_of(lines[at]).length == 0; ++at) {
        std::string argument;
        std::string shell;
        switch (verb_of(lines[at], argument, shell)) {
        case ToolKind::Write:
        case ToolKind::Edit:
            if (plausible_path(argument)) {
                return true;
            }
            break;
        case ToolKind::Run:
        case ToolKind::Python:
        case ToolKind::Read:
        case ToolKind::List:
        case ToolKind::Start:
        case ToolKind::Render:
        case ToolKind::Screenshot:
            if (at == first) {
                return true;
            }
            break;
        default:
            break;
        }
    }
    return false;
}

/// Collect a verb's body, starting at `index` (the line after the verb).
/// `blocks` says the file may have fenced blocks of its own: see holds_fences.
///
/// Three shapes are accepted, because models produce all three whatever they
/// are told: a ``` fence, an explicit `<<<`/`>>>` pair, and -- when neither is
/// there -- everything up to the next verb or the end. The fence is first
/// because it is what a model reaches for by reflex.
std::string collect_body(const std::vector<std::string>& lines, std::size_t& index, bool blocks) {
    while (index < lines.size() && trim(lines[index]).empty()) {
        ++index;
    }
    if (index >= lines.size()) {
        return {};
    }

    std::string body;
    const auto  append = [&body](const std::string& line) {
        if (!body.empty()) {
            body += '\n';
        }
        body += line;
    };

    if (const Fence open = fence_of(lines[index]); open.length > 0) {
        ++index;  // the opening fence, and whatever language tag it carried
        // Which fence ends the body. A fence naming a language opens a block
        // inside it, and a bare one closes the innermost of those. A bare
        // fence with none open is either the body's end or a block of its own
        // opening, and the two read the same: a README that showed a haiku in
        // a bare block was written up to where that block opened. So they are
        // counted. They come in pairs, a block's opening and its closing, and
        // an odd one out is the body's end. With none left over the body has
        // no end of its own and runs to the end of the reply, as GPT OSS
        // writes one, leaving its last fence off.
        //
        // Unless another call comes after it. Two files in one reply have as
        // many fences as one with a block inside, and the second was written
        // into the first, call and all: LFM2 does it whenever it is asked for
        // two, and then spent its rounds taking it out again.
        //
        // And code has no block of its own but in a comment, which is set in
        // from where the code starts. A fence no further in than the one it
        // opened with ends it, whatever the reply goes on to show.
        std::vector<std::size_t> loose;
        std::optional<std::size_t> ended;
        int inside = 0;
        for (std::size_t at = index; at < lines.size(); ++at) {
            const Fence fence = fence_of(lines[at]);
            if (fence.length == 0 || fence.mark != open.mark) {
                continue;
            }
            if (inside == 0 && loose.size() % 2 == 0) {
                // Its own closing fence left off, and the next file's opening
                // here: the body was over before the line that names that.
                std::size_t before = at;
                while (before > index && trim(lines[before - 1]).empty()) {
                    --before;
                }
                std::string argument;
                std::string shell;
                if (before > index && verb_of(lines[before - 1], argument, shell) == ToolKind::Write
                    && plausible_path(argument)) {
                    ended = before - 1;
                    break;
                }
            }
            if (!fence.bare) {
                ++inside;
            } else if (inside > 0) {
                --inside;
            } else if (fence.length >= open.length) {
                loose.push_back(at);
                if (loose.size() % 2 == 1
                    && (another_call(lines, at + 1) || (!blocks && fence.indent <= open.indent))) {
                    break;
                }
            }
        }
        const std::size_t end = ended ? *ended : loose.size() % 2 == 1 ? loose.back() : lines.size();
        for (; index < end; ++index) {
            append(lines[index]);
        }
        if (!ended && index < lines.size()) {
            ++index;  // the closing fence
        }
        return body;
    }

    if (trim(lines[index]) == "<<<") {
        ++index;
        while (index < lines.size() && trim(lines[index]) != ">>>") {
            append(lines[index]);
            ++index;
        }
        if (index < lines.size()) {
            ++index;
        }
        return body;
    }

    std::string ignored;
    std::string shell;
    while (index < lines.size() && verb_of(lines[index], ignored, shell) == ToolKind::None) {
        append(lines[index]);
        ++index;
    }
    return body;
}

/// Resolve a path argument, forgiving the prose a model appends to it.
///
/// Measured: a small expert wrote `LIST: /home/me/proj  What is the structure
/// of this directory?` and got told the whole string was outside the project.
/// The path was right; the question after it was not part of it.
///
/// So the whole argument is tried first -- a path really can contain spaces --
/// and only if that names nothing is the first word tried instead. Being lenient
/// second rather than first is what keeps "my notes/to do.md" working.
std::optional<std::filesystem::path> resolve_argument(const std::filesystem::path& root,
                                                      const std::string& argument,
                                                      std::string& used) {
    used = argument;
    if (const std::optional<std::filesystem::path> whole = resolve_in_root(root, argument)) {
        std::error_code ec;
        if (std::filesystem::exists(*whole, ec)) {
            return whole;
        }
    }
    const std::size_t space = argument.find_first_of(" \t");
    if (space == std::string::npos) {
        return resolve_in_root(root, argument);  // nothing to trim; report as-is
    }
    const std::string first = argument.substr(0, space);
    if (const std::optional<std::filesystem::path> head = resolve_in_root(root, first)) {
        std::error_code ec;
        if (std::filesystem::exists(*head, ec)) {
            used = first;
            return head;
        }
    }
    return resolve_in_root(root, argument);
}

}  // namespace

/// Whether `target` is plausibly the name of a file rather than a sentence.
///
/// This exists because of what actually happens. Given a cook, an expert wrote
/// `WRITE: Run python src/calc.py`, `WRITE: The fix is complete and verified.`
/// and `WRITE: src/calc.py:2: return a + b` -- and each one created a file with
/// that name. Refusing junk is not tidiness: a project that comes back from a
/// cook with a file called "The fix is complete and verified." in it is worse
/// than one where the write was refused and the model was told why.
///
/// Whitespace is the strongest signal and the rule is therefore blunt: a path
/// with a space in it is refused. Real ones exist, and the cost of refusing one
/// is a clear message the model can act on; the cost of accepting a sentence is
/// a file named after it.
bool plausible_path(std::string_view target) {
    if (target.empty() || target.size() > 200) {
        return false;
    }
    // A colon is how "src/calc.py:2: return a + b" gets in, and it has no place
    // in a relative path inside a project. Brackets, parentheses and a dollar
    // sign do: app/[id]/page.tsx, app/(shop)/page.tsx, routes/$id.tsx are how
    // Next.js and Remix name their routes.
    constexpr std::string_view kRefused = " \t\n\r\"\'`&|;<>*?:";
#if defined(_WIN32)
    // Except the colon every absolute Windows path starts with. Absolute paths
    // inside the root are accepted -- it is what a model writes after reading
    // its own listing -- and on Windows this refused every one of them, drive
    // letter first. Only a drive at the very start and followed by a
    // separator; a colon anywhere after that is still a sentence.
    if (target.size() >= 3 && std::isalpha(static_cast<unsigned char>(target[0])) != 0
        && target[1] == ':' && (target[2] == '\\' || target[2] == '/')) {
        target.remove_prefix(2);
    }
#endif
    return target.find_first_of(kRefused) == std::string_view::npos;
}

namespace {

/// What a model is told, in a line, about a WRITE or an EDIT whose path is not
/// one: `verb` says which, and `then` where what comes with it goes.
///
/// A small model's WRITE line is sometimes its account of the change rather
/// than the file's path ("Change the header color to blue in style.css"):
/// LFM2.5-1.2B got stuck proposing a file named after the whole sentence. Told
/// only that this is not a file name, it has nothing to go on, so a sentence
/// is called one and shown the line it should have been, with the file it
/// names when it names just one.
std::string not_a_path(std::string_view verb, const std::string& target, std::string_view then) {
    const std::string shown = target.size() > 60 ? target.substr(0, 60) + "..." : target;
    std::size_t words = 0;
    std::istringstream in(target);
    for (std::string word; in >> word;) {
        ++words;
    }
    const bool sentence = words >= 3 || (words == 2 && std::strchr(".!?", target.back()) != nullptr);
    if (!sentence) {
        return "\"" + shown + "\" is not a file name. " + std::string(verb)
             + " takes a path relative to the project root, with no spaces, and " + std::string(then);
    }
    // A name with an extension, as a file's is: "style.css", "src/app.js". Two
    // letters of name or of extension at least, which leaves out "e.g".
    static const std::regex kFile(R"(([\w./-]*\w)\.([A-Za-z][A-Za-z0-9]{0,7})\b)");
    std::string named;
    for (std::sregex_iterator it(target.begin(), target.end(), kFile), end; it != end; ++it) {
        const std::smatch& found = *it;
        if (found[1].length() < 2 && found[2].length() < 2) {
            continue;
        }
        if (!named.empty() && named != found.str()) {
            named.clear();   // two files: which one is not for this to guess
            break;
        }
        named = found.str();
    }
    return "\"" + shown + "\" is a sentence, not a path: the line should be just " + std::string(verb)
         + ": " + (named.empty() ? "and the file's path" : named)
         + ", relative to the project root, with " + std::string(then);
}

/// `file` as it should be recorded: relative to the root, always.
///
/// An expert names the same file two ways over a long cook -- "src/calc.py"
/// once and the absolute path the next time -- and both are accepted, because
/// both are inside the root. Recording what it typed made the journal count one
/// file as two, so "3 files changed" was a number about the model's phrasing
/// rather than about the project.
std::string relative_to_root(const std::filesystem::path& root,
                             const std::filesystem::path& file) {
    std::error_code ec;
    const std::filesystem::path base = std::filesystem::weakly_canonical(root, ec);
    if (ec) {
        return file.string();
    }
    const std::filesystem::path relative = std::filesystem::relative(file, base, ec);
    return ec || relative.empty() ? file.string() : relative.generic_string();
}

ToolResult failure(std::string message) {
    ToolResult result;
    result.ok      = false;
    result.summary = message;
    result.output  = "ERROR: " + std::move(message);
    return result;
}

/// The part of `written`, a path from the top of the disk, that is a path in
/// the project at `base`. A small model thinks of the project as the top of
/// the disk and writes /index.html, /src/app.js or /budget/app.js for it, or
/// makes up a place for it, /project/app.js or /home/user/app.js, every time,
/// however often it is told. Empty when it is the project itself. `made_up`
/// says whether the disk has no such place, and no system has it there: on
/// Windows /etc/hosts is still not a file of the project.
std::filesystem::path below_project(const std::filesystem::path& base, const std::filesystem::path& written,
                                    bool& made_up) {
    std::vector<std::filesystem::path> parts;
    for (const std::filesystem::path& part : written.relative_path()) {
        if (!part.empty()) {
            parts.push_back(part);
        }
    }
    const auto is_one_of = [](const std::filesystem::path& part, std::initializer_list<const char*> names) {
        return std::find(names.begin(), names.end(), part) != names.end();
    };
    std::error_code   ec;
    std::size_t       at   = 0;
    const std::size_t home = parts.size() > 2 && is_one_of(parts[0], {"home", "Users", "mnt", "path"}) ? 2 : 0;
    made_up                = !parts.empty()
           && !is_one_of(parts[0], {"etc", "usr", "var", "tmp", "bin", "sbin", "lib", "lib64", "opt", "dev", "proc", "sys",
                                    "run", "srv", "root", "boot", "private", "System", "Library", "Applications",
                                    "Volumes", "Windows"})
           && !std::filesystem::exists(home > 0 ? written.root_path() / parts[0] / parts[1] : written.root_path() / parts[0], ec);
    while (at < parts.size() && !std::filesystem::is_directory(base / parts[at], ec)) {
        if (at == 0 && home > 0) {
            at = home;
        } else if (parts[at] == base.filename() || is_one_of(parts[at], {"project", "workspace", "repo"})) {
            ++at;
        } else {
            break;
        }
    }
    std::filesystem::path below;
    for (; at < parts.size(); ++at) {
        below /= parts[at];
    }
    return below;
}

/// Why `path` cannot be used, and how to write it so it can when it was
/// written from the top of a disk that has no such thing. Told only that it was
/// outside the project, LFM2.5 said it had made the file anyway. `folder` says
/// that it was to be one.
std::string outside(const std::filesystem::path& root, const std::string& path, bool folder = false) {
    const std::string           said = path + " is outside the project";
    const std::filesystem::path written(path);
    std::error_code             ec;
    const bool                  top = written == written.root_path();
    if (!written.has_root_directory() || (!top && std::filesystem::exists(written, ec))) {
        return said;
    }
    bool                  made_up = false;
    std::filesystem::path below   = below_project(root, written, made_up);
    if (!below.empty() && !made_up && !std::filesystem::is_directory(root / *below.begin(), ec)) {
        below = folder ? std::filesystem::path() : below.filename();   // a real place, which the project has no part of
    }
    if (below.empty() && folder) {
        below = ".";
    }
    return below.empty() || !resolve_in_root(root, below.generic_string())
             ? said
             : said + ". Paths are relative to the project: write " + below.generic_string() + ", not " + path;
}

/// Run `argv` in `cwd` and keep what it printed, with a deadline and a Stop
/// (util::run). `timed_out` and `stopped` say which of the two ended it.
struct Captured {
    bool        started   = false;
    bool        timed_out = false;
    bool        stopped   = false;
    int         status    = -1;
    std::string output;
    std::string error;
};

Captured capture(const std::vector<std::string>& argv, const std::filesystem::path& cwd,
                 int timeout_seconds, const CancelCallback& cancel,
                 const std::function<void(std::string_view)>& on_output = {}) {
    // Each line to whoever is watching as it comes, in UTF-8 as the rest is.
    std::function<void(std::string_view)> watched;
    if (on_output) {
        watched = [&on_output](std::string_view line) {
            on_output(crucible::detail::console_to_utf8(std::string(line)));
        };
    }
    util::Ran ran = util::run(argv, cwd, {}, timeout_seconds, cancel, std::size_t{4} << 20, watched);
    Captured  captured;
    captured.started   = ran.started;
    captured.timed_out = ran.timed_out;
    captured.stopped   = ran.stopped;
    captured.status    = ran.status;
    captured.error     = std::move(ran.error);
    // In the console's code page on Windows, not UTF-8. See console_to_utf8.
    captured.output    = crucible::detail::console_to_utf8(ran.output);
    return captured;
}

/// A command's result, as every verb that runs one reports it.
ToolResult command_result(const std::string& shown, const Captured& captured,
                          const WorkshopSettings& settings) {
    if (!captured.started) {
        return failure("could not run: " + captured.error);
    }
    ToolResult result;
    result.ok = captured.status == 0 && !captured.timed_out && !captured.stopped;
    result.summary = shown
                   + (captured.timed_out ? "  (timed out)"
                      : captured.stopped ? "  (stopped)"
                                         : "  (exit " + std::to_string(captured.status) + ")");
    result.detail = clamp_output(captured.output, settings.max_output_bytes);
    result.output = shown + "\n" + result.detail;
    if (captured.timed_out) {
        result.output += "\n(killed after " + std::to_string(settings.run_timeout_seconds)
                       + " seconds: a program that should keep running wants START, not RUN)";
    } else {
        result.output += "\n(exit status " + std::to_string(captured.status) + ")";
    }
    return result;
}

/// A fresh file name in the scratch folder, for a screenshot or a snippet.
std::filesystem::path scratch_file(const WorkshopSettings& settings, const char* stem,
                                   const char* extension) {
    std::error_code ec;
    std::filesystem::path dir = settings.scratch;
    if (dir.empty()) {
        dir = std::filesystem::temp_directory_path(ec) / "crucible-scratch";
    }
    std::filesystem::create_directories(dir, ec);
    const std::time_t now = std::time(nullptr);
    std::tm parts = util::local_time(now);
    char when[32] = {};
    std::strftime(when, sizeof(when), "%Y%m%d-%H%M%S", &parts);
    static std::atomic<int> counter{0};
    return dir / (std::string(stem) + "-" + when + "-" + std::to_string(++counter) + extension);
}

/// A picture, as a tool hands it on: the bytes for a model that sees, the
/// words off it for one that does not, and where it is for the journal.
void attach_picture(ToolResult& result, const std::filesystem::path& file, const std::string& what,
                    bool sees_pictures) {
    const attach::Image image = attach::picture(file, 24ULL << 20);
    if (image.data.empty()) {
        result.output += "\n(" + what + " could not be read back as a picture)";
        return;
    }
    result.pictures.push_back(image);
    result.picture_path = file.string();
    if (sees_pictures) {
        return;
    }
    std::string why;
    const std::string words = computer::read_text(file, why);
    if (!words.empty()) {
        result.output += "\nThe words in " + what + ", read off it:\n" + clamp_output(words, 6000);
    } else if (!why.empty()) {
        result.output += "\n(" + why + ")";
    }
}

// --- the verbs ---------------------------------------------------------------

ToolResult do_read(const ToolCall& call, const WorkshopSettings& settings);

/// LIST
ToolResult do_list(const ToolCall& call, const WorkshopSettings& settings) {
    std::string target = call.argument.empty() ? "." : call.argument;
    const std::optional<std::filesystem::path> dir =
        resolve_argument(settings.root, target, target);
    if (!dir) {
        return failure(outside(settings.root, target, /*folder=*/true));
    }

    std::error_code ec;
    if (!std::filesystem::is_directory(*dir, ec)) {
        // An expert that lists a file wants to look at it.
        if (std::filesystem::is_regular_file(*dir, ec)) {
            ToolCall read = call;
            read.kind     = ToolKind::Read;
            read.argument = target;
            return do_read(read, settings);
        }
        return failure(target + " does not exist");
    }

    // In order before it is cut: the folder gives its names in any order it
    // likes, so what was left out of a long one was chance.
    constexpr std::size_t    kLookedAt = 20000;
    std::vector<std::string> entries;
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(*dir, ec)) {
        const std::string name = entry.path().filename().string();
        // A project's .git is thousands of files an expert has no business
        // reading, and listing it is the fastest way to fill a context window
        // with nothing.
        if (name == ".git" || name == "node_modules" || name == "__pycache__") {
            continue;
        }
        entries.push_back(entry.is_directory(ec) ? name + "/" : name);
        if (entries.size() >= kLookedAt) {
            break;
        }
    }
    std::sort(entries.begin(), entries.end());

    ToolResult result;
    result.ok      = true;
    result.summary = "listed " + target + " (" + std::to_string(entries.size()) + " entries)";
    result.output  = target + ":\n";
    const std::size_t shown = std::min(entries.size(), settings.max_entries);
    for (std::size_t i = 0; i < shown; ++i) {
        result.output += "  " + entries[i] + "\n";
    }
    if (shown < entries.size()) {
        result.output += "  ... (" + std::to_string(entries.size() - shown) + " more entries not listed)\n";
    }
    if (entries.empty()) {
        result.output += "  (empty)\n";
    }
    return result;
}

/// READ
///
/// Text as it is, numbered. A document -- a PDF, a Word file, a spreadsheet
/// -- as the text inside it, read by the same readers an attachment is. A
/// picture as a picture, for a model that sees one, and as the words on it
/// for one that does not.
/// Lines `first` to `last` of a text file, or all of it when that fits in
/// `limit`; numbered where they are in the file. Past the limit, the start
/// and the end, and the way to ask for the middle. Read a line at a time,
/// so a log of gigabytes costs what is shown and no more.
std::string numbered_lines(const std::filesystem::path& file, const std::string& target, std::size_t limit,
                           std::size_t first, std::size_t last) {
    std::ifstream in(file, std::ios::binary);
    std::string   out;
    std::string   line;
    std::size_t   number = 0;
    if (first > 0) {
        bool cut = false;
        while (std::getline(in, line)) {
            if (++number < first) {
                continue;
            }
            if (number > last) {
                break;
            }
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (out.size() + line.size() > limit) {
                cut = true;
                break;
            }
            out += std::to_string(number) + "\t" + line + "\n";
        }
        if (out.empty()) {
            return "(" + target + " has " + std::to_string(number) + " lines)\n";
        }
        if (cut) {
            out += "... (more than fits; READ: " + target + " " + std::to_string(number) + "-" + std::to_string(last)
                 + " for the rest)\n";
        }
        return out;
    }
    std::string             head;
    std::deque<std::string> tail;
    std::size_t             tail_bytes = 0;
    std::size_t             head_lines = 0;
    while (std::getline(in, line)) {
        ++number;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        std::string shown = std::to_string(number) + "\t" + line + "\n";
        if (tail.empty() && head.size() + shown.size() <= limit / 2) {
            head += shown;
            head_lines = number;
            continue;
        }
        tail_bytes += shown.size();
        tail.push_back(std::move(shown));
        while (tail_bytes > limit / 2 && tail.size() > 1) {
            tail_bytes -= tail.front().size();
            tail.pop_front();
        }
    }
    if (tail.empty() || head_lines + tail.size() == number) {
        for (const std::string& kept : tail) {
            head += kept;
        }
        return head;
    }
    const std::size_t from = head_lines + 1;
    const std::size_t to   = number - tail.size();
    head += "... (lines " + std::to_string(from) + "-" + std::to_string(to) + " not shown; READ: " + target + " "
          + std::to_string(from) + "-" + std::to_string(std::min(to, from + 400)) + " for them)\n";
    for (const std::string& kept : tail) {
        head += kept;
    }
    return head;
}

ToolResult do_read(const ToolCall& call, const WorkshopSettings& settings) {
    // "READ: big.py 200-260" is those lines of it.
    std::string target = call.argument;
    std::size_t first = 0;
    std::size_t last  = 0;
    static const std::regex range(R"(^(.*\S)\s+(\d{1,9})\s*-\s*(\d{1,9})$)");
    std::smatch matched;
    if (std::regex_match(call.argument, matched, range)) {
        target = matched[1].str();
        first  = std::max<std::size_t>(1, std::stoul(matched[2].str()));
        last   = std::max<std::size_t>(first, std::stoul(matched[3].str()));
    }
    const std::optional<std::filesystem::path> file =
        resolve_argument(settings.root, target, target);
    if (!file) {
        return failure(outside(settings.root, target));
    }
    std::error_code ec;
    if (std::filesystem::is_directory(*file, ec)) {
        return failure(target + " is a directory. Use LIST: " + target);
    }
    if (!std::filesystem::exists(*file, ec)) {
        return failure(target + " does not exist");
    }

    const attach::Kind kind = attach::kind_of(*file);
    if (kind == attach::Kind::Image) {
        ToolResult result;
        result.ok      = true;
        result.summary = "looked at " + target;
        result.output  = "[picture: " + target + ", " + format::bytes(std::filesystem::file_size(*file, ec)) + "]";
        attach_picture(result, *file, target, settings.sees_pictures);
        return result;
    }
    if (kind == attach::Kind::Document && !attach::is_markup_source(*file)) {
        const attach::Text text = attach::read(*file, settings.max_read_bytes);
        ToolResult result;
        result.ok      = true;
        result.summary = "read " + target;
        result.output  = target + " (" + attach::label_for(*file) + "):\n" + text.body;
        if (text.body.empty()) {
            result.output += "(" + (text.note.empty() ? std::string("nothing in it could be read") : text.note) + ")";
        } else if (text.cut) {
            result.output += "\n[cut: the first " + std::to_string(text.body.size()) + " of "
                           + std::to_string(text.total) + " characters]";
        }
        return result;
    }

    std::ifstream in(*file, std::ios::binary);
    if (!in) {
        return failure("cannot read " + target);
    }
    // A NUL in its first few kilobytes is a file that is not text, and its
    // bytes are noise to a model.
    char        start[8192];
    in.read(start, sizeof start);
    const auto  looked = static_cast<std::size_t>(in.gcount());
    if (std::memchr(start, '\0', looked) != nullptr) {
        ToolResult result;
        result.ok      = true;
        result.summary = "read " + target;
        result.output  = target + ": not text (" + format::bytes(std::filesystem::file_size(*file, ec)) + ")";
        return result;
    }

    ToolResult result;
    result.ok      = true;
    result.summary = first > 0 ? "read " + target + " " + std::to_string(first) + "-" + std::to_string(last)
                               : "read " + target;
    // Numbered, because the next thing an expert wants to say about a file is
    // which line to change.
    result.output = target + ":\n" + numbered_lines(*file, target, settings.max_read_bytes, first, last);
    return result;
}

/// What a WRITE or an EDIT comes to when the file holds exactly that already.
/// Nothing changed, and it does not count as if something had: an expert that
/// wrote one page six times over looked to be getting on with the work.
ToolResult already_so(const std::string& recorded) {
    ToolResult result;
    result.ok      = true;
    result.summary = recorded + "  unchanged";
    result.output  = recorded + " has exactly that in it already, so nothing was changed. Go on to what is left "
                                "of the request, or answer.";
    return result;
}

/// Whether most of `text`'s lines end the way Windows ends them.
bool ends_lines_as_windows(const std::string& text) {
    std::size_t crlf = 0;
    for (std::size_t at = text.find("\r\n"); at != std::string::npos; at = text.find("\r\n", at + 2)) {
        ++crlf;
    }
    return crlf > 0 && crlf * 2 >= static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
}

/// `text` with every line ended as Windows does, whichever way it was.
std::string with_windows_ends(const std::string& text) {
    std::string out;
    out.reserve(text.size() + text.size() / 16);
    for (const char c : text) {
        if (c == '\n' && (out.empty() || out.back() != '\r')) {
            out += '\r';
        }
        out += c;
    }
    return out;
}

/// WRITE
ToolResult do_write(const ToolCall& call, const WorkshopSettings& settings) {
    if (!plausible_path(call.argument)) {
        return failure(
            not_a_path("WRITE", call.argument, "the contents in a fenced block on the lines after it"));
    }
    const std::optional<std::filesystem::path> file =
        resolve_in_root(settings.root, call.argument);
    if (!file) {
        return failure(outside(settings.root, call.argument));
    }
    if (call.content.empty()) {
        // Refused rather than obeyed. A WRITE whose body did not parse looks
        // exactly like a WRITE of an empty file, and one of those two silently
        // destroys the file the expert was working on.
        return failure("WRITE for " + call.argument + " had no content block");
    }

    std::error_code ec;
    std::filesystem::create_directories(file->parent_path(), ec);

    const bool existed = std::filesystem::exists(*file, ec);

    // Read before overwriting, so the journal can say what changed rather than
    // only that something did. "updated calc.py" is true and almost useless: it
    // does not distinguish one character moving from the file being replaced
    // with something unrelated.
    std::string previous;
    if (existed) {
        std::ifstream in(*file, std::ios::binary);
        std::ostringstream buffer;
        buffer << in.rdbuf();
        previous = buffer.str();
    }

    std::string written = call.content;
    if (written.back() != '\n') {
        written += '\n';
    }
    // The line ends the file has are kept, as an edit keeps them: a model
    // writes \n, and every line of a file made on Windows was changed by it.
    if (ends_lines_as_windows(previous)) {
        written = with_windows_ends(written);
    }
    if (existed && previous == written) {
        return already_so(relative_to_root(settings.root, *file));
    }
    {
        std::ofstream out(*file, std::ios::binary | std::ios::trunc);
        if (!out) {
            return failure("cannot write " + call.argument);
        }
        out << written;
    }

    const util::DiffStat stat = util::diff_stat(previous, written);

    const std::string recorded = relative_to_root(settings.root, *file);

    ToolResult result;
    result.ok      = true;
    result.changed = {recorded};
    result.detail  = util::unified_diff(previous, written);
    result.summary = (existed ? "updated " : "created ") + recorded
                   + "  " + stat.summary();
    result.output  = "wrote " + recorded + " (" + stat.summary() + ")";
    return result;
}

/// The file as it is, and whether it was there to read.
std::optional<std::string> read_file(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::vector<std::string> without_line_numbers(const std::vector<std::string>& lines);
std::string nearest_lines(const std::vector<std::string>& lines, const std::vector<std::string>& wanted);

/// EDIT
ToolResult do_edit(const ToolCall& call, const WorkshopSettings& settings) {
    std::string error;
    const std::optional<std::string> after = edited_contents(call, settings, error);
    if (!after) {
        // What it tried, kept with the refusal: the journal shows the blocks
        // a model wrote beside why they did not apply, which is how anybody
        // reading it -- or improving the matching -- sees what went wrong.
        ToolResult refused = failure(error);
        refused.detail = clamp_output(call.content, settings.max_output_bytes);
        return refused;
    }
    const std::optional<std::filesystem::path> file = resolve_in_root(settings.root, call.argument);
    const std::optional<std::string> before = read_file(*file);
    // The lines it meant to change, as the file has them.
    const auto still_there = [&]() -> std::string {
        std::string                  why;
        const std::vector<EditBlock> blocks = parse_edit_blocks(call.content, why);
        return blocks.empty() ? std::string()
                              : relative_to_root(settings.root, *file) + " still says:\n"
                                    + nearest_lines(split_lines(*before),
                                                    without_line_numbers(split_lines(blocks.front().search)));
    };
    if (before && *before == *after) {
        ToolResult same = already_so(relative_to_root(settings.root, *file));
        // Told that the file has it already, an expert that had written the
        // line it meant to change into both halves took it for put right.
        if (const std::string there = still_there(); !there.empty()) {
            same.output = "Nothing was changed, because the lines this edit puts in are the ones it takes out. "
                        + there
                        + "If that is not what was asked for, send the edit again with the new lines as the "
                          "replacement. If it is, go on to what is left of the request, or answer.";
        }
        return same;
    }
    // Nor is one made that takes out all a file says and puts nothing in its
    // place. Asked to check the one line it had just written, LFM2.5 1.2B did
    // that one time in six.
    if (before && !trim(*before).empty() && trim(*after).empty()) {
        ToolResult refused = failure("that edit would leave " + relative_to_root(settings.root, *file)
                                     + " with nothing in it, so it was not made");
        refused.output += ". " + still_there()
                        + "If that is what was asked for, leave it as it is. If the file is to be empty or gone, "
                          "do that with a command.";
        return refused;
    }
    std::error_code ec;
    std::filesystem::create_directories(file->parent_path(), ec);
    {
        std::ofstream out(*file, std::ios::binary | std::ios::trunc);
        if (!out) {
            return failure("cannot write " + call.argument);
        }
        out << *after;
    }
    const util::DiffStat stat = util::diff_stat(before.value_or(""), *after);
    const std::string recorded = relative_to_root(settings.root, *file);

    ToolResult result;
    result.ok      = true;
    result.changed = {recorded};
    result.detail  = util::unified_diff(before.value_or(""), *after);
    result.summary = (before ? "edited " : "created ") + recorded + "  " + stat.summary();
    result.output  = "edited " + recorded + " (" + stat.summary() + ")";
    return result;
}

/// Folders FIND does not look in: what a project depends on, what version
/// control keeps, and what a build or a test run leaves behind. A search for
/// a color that turns up four hundred matches in node_modules has found
/// nothing the model can change.
bool skipped_folder(const std::string& name) {
    static const std::array<const char*, 18> kSkipped{
        ".git", ".hg", ".svn", "node_modules", ".venv", "venv", "env", "__pycache__",
        ".mypy_cache", ".pytest_cache", ".tox", ".next", ".nuxt", "dist", "build", "target",
        ".gradle", ".cache"};
    return std::any_of(kSkipped.begin(), kSkipped.end(), [&name](const char* skipped) { return name == skipped; });
}

/// The files a FIND names, each by itself: "*.js, *.css" and "app.js app.css"
/// are two.
std::vector<std::string> names_in(const std::filesystem::path& root, const std::string& files) {
    const auto there = [&root](const std::string& name) {
        std::error_code ec;
        const std::optional<std::filesystem::path> path = resolve_in_root(root, name);
        return path && std::filesystem::exists(*path, ec);
    };
    std::vector<std::string> names;
    const auto put = [&names](std::string name) {
        name = trim(name);
        if (name.size() >= 2 && name.front() == name.back()
            && std::string_view("\"'`").find(name.front()) != std::string_view::npos) {
            name = name.substr(1, name.size() - 2);
        }
        if (!name.empty()) {
            names.push_back(name);
        }
    };
    if (there(files)) {
        put(files);   // whatever is in its name
        return names;
    }
    std::string name;
    int         depth = 0;
    for (const char c : files + ",") {
        depth += c == '{' ? 1 : c == '}' ? -1 : 0;
        if (c != ',' || depth > 0) {
            name += c;
            continue;
        }
        // With nothing but a space between them, when each is one or looks it.
        std::istringstream       spaced(name);
        std::vector<std::string> words{std::istream_iterator<std::string>(spaced), {}};
        if (words.size() > 1 && !there(trim(name))
            && std::all_of(words.begin(), words.end(), [&there](const std::string& word) {
                   return word.find_first_of("*./") != std::string::npos || there(word);
               })) {
            std::for_each(words.begin(), words.end(), put);
        } else {
            put(name);
        }
        name.clear();
    }
    return names;
}

/// Where a FIND looks: in every file, when all of this is empty.
struct Scope {
    struct Name {
        std::string said;
        Glob        glob;
        bool        pattern = false;   ///< which may fit no file, where a name is there or is not
        bool        met     = false;   ///< by a file
    };
    std::vector<std::filesystem::path> folders;   ///< with all that is in them
    std::vector<std::filesystem::path> files;     ///< each given by its path
    std::vector<Name>                  names;     ///< for any file that has it, wherever it is
};

/// "in src", "in ./notes.txt" and "in *.js, *.css" found nothing, for no file
/// has such a name, and an expert took that for what the project says.
Scope scope_of(const std::filesystem::path& root, const std::string& files) {
    Scope scope;
    for (const std::string& name : names_in(root, files)) {
        const bool pattern = name.find_first_of("*?{") != std::string::npos;
        if (!pattern) {
            std::error_code ec;
            const std::optional<std::filesystem::path> there = resolve_in_root(root, name);
            if (there && std::filesystem::is_directory(*there, ec)) {
                scope.folders.push_back(*there);
                continue;
            }
            if (there && name.find_first_of("/\\") != std::string::npos
                && std::filesystem::is_regular_file(*there, ec)) {
                scope.files.push_back(*there);
                continue;
            }
        }
        std::string glob = name;
        std::replace(glob.begin(), glob.end(), '\\', '/');
        for (const std::string& front : {root.generic_string() + "/", std::string("./"), std::string("/")}) {
            while (glob.size() > front.size() && glob.starts_with(front)) {
                glob.erase(0, front.size());
            }
        }
        scope.names.push_back({name, Glob(glob), pattern, false});
    }
    return scope;
}

/// What a FIND turned up.
struct Found {
    std::vector<std::string> lines;             ///< the first of them, as "path:number: line"
    std::size_t              matches = 0;
    std::size_t              files   = 0;       ///< with such a line in them
    bool                     ran_out = false;   ///< of time
    std::vector<std::string> notes;             ///< on what was asked about and not looked in
};

/// The lines that `hit` says yes to, in the files of `scope`, whose names it
/// marks as met.
Found look_through(const std::filesystem::path& root, Scope& scope,
                   const std::function<bool(const std::string&)>& hit) {
    constexpr std::size_t    kShown   = 80;
    constexpr std::uintmax_t kLargest = 2U << 20;

    // Bounded: a project with a vendored tree in it, or a pattern that takes
    // its time over every line, is looked through for so long and no longer.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    std::error_code root_ec;
    const std::filesystem::path base = std::filesystem::weakly_canonical(root, root_ec);

    Found                 found;
    std::set<std::string> seen;   // a file is looked in once, whatever fits it
    const auto look_in = [&](const std::filesystem::path& path, const std::string& relative, bool by_name) {
        std::error_code ec;
        const std::uintmax_t size = std::filesystem::file_size(path, ec);
        if (ec || !seen.insert(relative).second) {
            return;
        }
        if (size > kLargest) {
            if (by_name) {
                found.notes.push_back(relative + " was not looked in, being larger than 2 MB");
            }
            return;
        }
        const std::optional<std::string> text = read_file(path);
        if (!text || text->find('\0') != std::string::npos) {
            return;   // a picture, a binary: nothing a line of it could say
        }
        bool        counted = false;
        std::size_t number  = 0;
        for (const std::string& line : split_lines(*text)) {
            ++number;
            if (!hit(line)) {
                continue;
            }
            ++found.matches;
            if (!counted) {
                counted = true;
                ++found.files;
            }
            if (found.lines.size() < kShown) {
                std::string shown = trim(line);
                if (shown.size() > 200) {
                    shown = shown.substr(0, 200) + "...";
                }
                found.lines.push_back(relative + ":" + std::to_string(number) + ": " + shown);
            }
        }
    };
    const auto walk = [&](const std::filesystem::path& from, std::vector<Scope::Name>& names) {
        std::error_code ec;
        std::filesystem::recursive_directory_iterator it(
            from, std::filesystem::directory_options::skip_permission_denied, ec);
        for (; !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                found.ran_out = true;
                return;
            }
            const std::filesystem::directory_entry& entry = *it;
            if (entry.is_directory(ec)) {
                if (skipped_folder(entry.path().filename().string())) {
                    it.disable_recursion_pending();
                }
                continue;
            }
            if (!entry.is_regular_file(ec)) {
                continue;
            }
            // A link to a file somewhere else is not the project's to read.
            if (entry.is_symlink(ec)) {
                const std::filesystem::path real = std::filesystem::canonical(entry.path(), ec);
                const std::filesystem::path rel  = real.lexically_relative(base);
                if (ec || rel.empty() || *rel.begin() == "..") {
                    continue;
                }
            }
            const std::string relative = relative_to_root(root, entry.path());
            bool              fits     = names.empty();
            bool              by_name  = false;
            for (Scope::Name& name : names) {
                if (name.glob.matches(relative)) {
                    fits = name.met = true;
                    by_name         = by_name || !name.pattern;
                }
            }
            if (fits) {
                look_in(entry.path(), relative, by_name);
            }
        }
    };
    for (const std::filesystem::path& file : scope.files) {
        look_in(file, relative_to_root(root, file), true);
    }
    std::vector<Scope::Name> all;
    for (const std::filesystem::path& folder : scope.folders) {
        walk(folder, all);
    }
    if (!scope.names.empty() || (scope.files.empty() && scope.folders.empty())) {
        walk(root, scope.names);
    }
    return found;
}

/// FIND
ToolResult do_find(const ToolCall& call, const WorkshopSettings& settings) {
    // FIND: color in *.css -- the text, and optionally which files.
    const std::string whole  = trim(call.argument);
    std::string       wanted = whole;
    std::string       files;
    if (const std::size_t in = wanted.rfind(" in "); in != std::string::npos) {
        files  = trim(wanted.substr(in + 4));
        wanted = trim(wanted.substr(0, in));
    }
    if (wanted.size() >= 2 && wanted.front() == '"' && wanted.back() == '"') {
        wanted = wanted.substr(1, wanted.size() - 2);
    }
    if (wanted.empty()) {
        return failure("FIND needs something to look for: FIND: color, or FIND: color in *.css");
    }
    // /a pattern/ is a regular expression; anything else is text, found
    // whatever its case.
    std::optional<std::regex> pattern;
    if (wanted.size() > 2 && wanted.front() == '/' && wanted.back() == '/') {
        try {
            pattern = std::regex(wanted.substr(1, wanted.size() - 2),
                                 std::regex::ECMAScript | std::regex::icase);
        } catch (const std::regex_error& e) {
            return failure("that pattern is not a regular expression: " + std::string(e.what()));
        }
    }
    const auto has = [](const std::string& text) {
        return [needle = format::to_lower(text)](const std::string& line) {
            return format::to_lower(line).find(needle) != std::string::npos;
        };
    };
    Scope scope = scope_of(settings.root, files);
    Found found = pattern ? look_through(settings.root, scope, [&pattern](const std::string& line) {
                                return std::regex_search(line, *pattern);
                            })
                          : look_through(settings.root, scope, has(wanted));

    // What it was to look in and is not there. Told only that nothing matches
    // in a notes.txt that did not exist, gpt-oss said that the file had
    // nothing about a meeting in it.
    std::string missing, unmatched;
    std::size_t gone = 0;
    for (const Scope::Name& name : scope.names) {
        if (!name.met && !found.ran_out) {
            std::string& list = name.pattern ? unmatched : missing;
            list += (list.empty() ? "" : ", ") + name.said;
            gone += name.pattern ? 0 : 1;
        }
    }
    if (gone > 0 && gone == scope.names.size() && scope.files.empty() && scope.folders.empty()) {
        // Or the text has an "in" of its own: "for x in items".
        Scope everywhere;
        found = look_through(settings.root, everywhere, has(whole));
        if (found.lines.empty()) {
            return failure(missing + (gone == 1 ? " does not exist" : " do not exist"));
        }
        wanted = whole;
        files.clear();
    } else {
        if (gone > 0) {
            found.notes.push_back(missing + (gone == 1 ? " does not exist" : " do not exist"));
        }
        if (!unmatched.empty()) {
            found.notes.push_back("no file in the project matches " + unmatched);
        }
    }

    ToolResult result;
    result.ok      = true;
    const std::string where = files.empty() ? std::string() : " in " + files;
    result.summary = "found \"" + wanted + "\"" + where + ": " + std::to_string(found.matches)
                   + (found.matches == 1 ? " line" : " lines") + " in " + std::to_string(found.files)
                   + (found.files == 1 ? " file" : " files");
    for (const std::string& line : found.lines) {
        result.output += line + "\n";
    }
    if (found.matches > found.lines.size()) {
        result.output += "(" + std::to_string(found.matches - found.lines.size())
                       + " more not shown: narrow it with \"in <files>\")\n";
    }
    if (found.lines.empty()) {
        result.output = "Nothing in the project's files matches \"" + wanted + "\"" + where
                      + (found.ran_out ? " in the first 20 seconds of looking: narrow it with \"in <files>\"." : ".");
    } else if (found.ran_out) {
        result.output += "(stopped looking after 20 seconds: narrow it with \"in <files>\")\n";
    }
    for (const std::string& note : found.notes) {
        result.output += (found.lines.empty() ? "\n(" : "(") + note + ")" + (found.lines.empty() ? "" : "\n");
    }
    if (!found.lines.empty()) {
        result.detail = result.output;
    }
    return result;
}

}  // namespace

Drawing read_render(std::string_view words) {
    Drawing     drawing;
    std::string spec = trim(std::string(words));

    // The size, which ends the line: "at 1280x800", "(1280x800)", ",1280x800".
    const std::size_t last  = spec.find_last_not_of(" ).");
    const std::size_t start = last == std::string::npos ? last : spec.find_last_of(" ,(", last);
    if (start != std::string::npos) {
        const std::string size = spec.substr(start + 1, last - start);
        const std::size_t x    = size.find_first_of("xX");
        const auto        whole = [](const std::string& number) {
            return !number.empty() && number.size() < 6
                && std::all_of(number.begin(), number.end(), [](char c) { return c >= '0' && c <= '9'; });
        };
        if (x != std::string::npos && whole(size.substr(0, x)) && whole(size.substr(x + 1))) {
            drawing.width  = std::clamp(std::stoi(size.substr(0, x)), 64, 7680);
            drawing.height = std::clamp(std::stoi(size.substr(x + 1)), 64, 7680);
            spec.erase(start);
            spec.erase(spec.find_last_not_of(" ,(-") + 1);
            if (spec.size() > 3 && spec.compare(spec.size() - 3, 3, " at") == 0) {
                spec = trim(spec.substr(0, spec.size() - 3));
            }
        }
    }
    // What a command's options look like: "index.html --pdf -o page.pdf".
    for (std::size_t at = spec.find(" --"); at != std::string::npos; at = spec.find(" --", at)) {
        spec.erase(at, std::min(spec.find(' ', at + 1), spec.size()) - at);
    }

    for (const char* joint : {" -> ", " → ", " to ", " as ", " into ", " -o "}) {
        if (const std::size_t at = spec.find(joint); at != std::string::npos) {
            drawing.page = trim(spec.substr(0, at));
            drawing.file = trim(spec.substr(at + std::string_view(joint).size()));
            return drawing;
        }
    }
    const std::string ext = format::to_lower(std::filesystem::path(spec).extension().string());
    if (ext == ".pdf" || ext == ".png") {
        drawing.file = spec;
    } else if (!spec.empty()) {
        // Beside the page, under a name nothing else has: logo.svg may well
        // have a logo.png by it already.
        const bool web = spec.rfind("http://", 0) == 0 || spec.rfind("https://", 0) == 0;
        drawing.page   = spec;
        drawing.file   = web ? "page.png" : spec + ".png";
    }
    return drawing;
}

namespace {

/// RENDER
ToolResult do_render(const ToolCall& call, const WorkshopSettings& settings) {
    // In the call's own words where it can be, and with no file that does not
    // exist: LFM2 was shown "RENDER: report.html to report.pdf" for a line of
    // its own that named no picture, and went and made a report.html.
    const auto [from, to, width, height] = read_render(call.argument);
    if (from.empty()) {
        return failure(to.empty() ? "RENDER takes a page and the .pdf or .png to draw it into: RENDER: <page> to <file>"
                                  : "RENDER takes the page as well as the file it is drawn into: RENDER: <page> to " + to);
    }
    const std::string ext = format::to_lower(std::filesystem::path(to).extension().string());
    if (ext != ".pdf" && ext != ".png") {
        return failure("RENDER makes a .pdf or a .png");
    }
    const std::optional<std::filesystem::path> out = resolve_in_root(settings.root, to);
    if (!out) {
        return failure(outside(settings.root, to));
    }
    // A page of the project, or one on the web when the web is switched on.
    std::string page;
    if (from.rfind("http://", 0) == 0 || from.rfind("https://", 0) == 0) {
        if (!settings.web) {
            return failure("drawing a page off the web needs the web switched on in Settings, Tools");
        }
        page = from;
    } else {
        const std::optional<std::filesystem::path> file = resolve_in_root(settings.root, from);
        std::error_code ec;
        if (!file || !std::filesystem::is_regular_file(*file, ec)) {
            return failure(from + " is not a file in the project");
        }
        page = "file://" + file->generic_string();
#if defined(_WIN32)
        page = "file:///" + file->generic_string();
#endif
    }
    const std::string error = render(page, *out, width, height, 60);
    if (!error.empty()) {
        return failure(error);
    }
    const std::string recorded = relative_to_root(settings.root, *out);
    ToolResult result;
    result.ok      = true;
    result.changed = {recorded};
    result.summary = "rendered " + from + " to " + recorded;
    result.output  = "drew " + from + " into " + recorded;
    if (ext == ".png") {
        attach_picture(result, *out, recorded, settings.sees_pictures);
    }
    return result;
}

/// TOOL
ToolResult do_mcp(const ToolCall& call, const WorkshopSettings& settings) {
    if (settings.mcp == nullptr || !settings.mcp->any()) {
        return failure("no MCP servers are set up: they are added in Settings, Tools");
    }
    // server/tool, or server.tool, or server tool.
    const std::string named = trim(call.argument);
    const std::size_t split = named.find_first_of("/. ");
    if (split == std::string::npos || split == 0 || split + 1 >= named.size()) {
        return failure("TOOL takes the server and the tool, like TOOL: github/create_issue, with "
                       "the arguments as JSON in a ``` block after it");
    }
    const std::string server = named.substr(0, split);
    const std::string tool   = trim(named.substr(split + 1));
    nlohmann::json arguments = nlohmann::json::object();
    if (!trim(call.content).empty()) {
        arguments = nlohmann::json::parse(call.content, nullptr, false);
        if (arguments.is_discarded() || !arguments.is_object()) {
            return failure("the arguments for " + named + " are not a JSON object. Write them as "
                           "{\"name\": value} in a ``` block");
        }
    }
    const mcp::Result answer = settings.mcp->call(server, tool, arguments, std::max(30, settings.run_timeout_seconds));
    ToolResult result;
    result.ok      = answer.ok;
    result.summary = (answer.ok ? "used " : "could not use ") + server + "/" + tool;
    result.output  = clamp_output(answer.ok ? answer.text : answer.error, 12000);
    result.detail  = result.output;
    result.pictures = answer.images;
    return result;
}

/// RUN
ToolResult do_run(const ToolCall& call, const WorkshopSettings& settings,
                  const CancelCallback& cancel) {
    if (!settings.allow_run) {
        return failure("running commands is switched off");
    }
    if (call.argument.empty()) {
        return failure("RUN needs a command");
    }
    // Through a shell, because that is what the command was written for: pipes,
    // redirections and `&&` are how anyone describes running a project, and an
    // argv split would break all three.
    //
    // The shell starts in the project root and that is the whole of the
    // containment -- a shell can cd out of it, and one has, in testing. The
    // file verbs above are confined; this is not, which is why it is a separate
    // switch and why the interface says so. See workshop.hpp.
    std::vector<std::string> argv;
    if (call.shell.empty()) {
        argv = util::shell_command(call.argument);
    } else {
        argv = shell_argv(call.shell, call.argument);
        if (argv.empty() || !util::on_path(argv.front())) {
            return failure(call.shell + " is not installed on this machine");
        }
    }
    const Captured captured = capture(argv, settings.root, settings.run_timeout_seconds, cancel, settings.on_output);
    const std::string shown = (call.shell.empty() ? "$ " : call.shell + "$ ") + call.argument;
    return command_result(shown, captured, settings);
}

/// PYTHON
ToolResult do_python(const ToolCall& call, const WorkshopSettings& settings,
                     const CancelCallback& cancel) {
    if (!settings.allow_run) {
        return failure("running commands is switched off");
    }
    if (settings.python.empty()) {
        return failure("Crucible's Python is not installed yet, so PYTHON cannot run. It is "
                       "fetched when Crucible starts, or by crucible --install-python");
    }
    const std::string code = call.content.empty() ? call.argument : call.content;
    if (trim(code).empty()) {
        return failure("PYTHON needs the code in a fenced block on the lines after it");
    }
    const std::filesystem::path file = scratch_file(settings, "snippet", ".py");
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        if (!out) {
            return failure("could not write the snippet to " + file.string());
        }
        out << code << '\n';
    }
    // -I: isolated, so a planted module in the project cannot be what
    // `import json` finds. The project is still the working directory, which
    // is what the snippet is for.
    const Captured captured = capture({settings.python.string(), "-I", file.string()}, settings.root,
                                      settings.run_timeout_seconds, cancel, settings.on_output);
    std::string first = code.substr(0, code.find('\n'));
    if (first.size() > 60) {
        first.resize(60);
        first += "…";
    }
    return command_result("python: " + first, captured, settings);
}

/// GIT and GH
ToolResult do_git(const ToolCall& call, const WorkshopSettings& settings, bool github,
                  const CancelCallback& cancel) {
    if (!settings.allow_run) {
        return failure("running commands is switched off");
    }
    const std::vector<std::string> args = git::split_arguments(call.argument);
    if (args.empty()) {
        return failure(std::string(github ? "GH" : "GIT") + " needs arguments, like `status` or "
                       + (github ? "`pr list`" : "`log --oneline -5`"));
    }
    const git::Output out = github ? git::run_gh(settings.root, args, settings.run_timeout_seconds, cancel)
                                   : git::run(settings.root, args, settings.run_timeout_seconds, cancel);
    const std::string shown = std::string(github ? "gh " : "git ") + call.argument;
    if (!out.error.empty()) {
        return failure(shown + ": " + out.error);
    }
    ToolResult result;
    result.ok      = out.ok;
    result.summary = shown + "  (exit " + std::to_string(out.status) + ")";
    result.detail  = clamp_output(out.text, settings.max_output_bytes);
    result.output  = shown + "\n" + result.detail + "\n(exit status " + std::to_string(out.status) + ")";
    return result;
}

/// FETCH
ToolResult do_fetch(const ToolCall& call, const WorkshopSettings& settings) {
    if (!settings.web) {
        return failure("the web is switched off (Settings, Tools, Web search)");
    }
    if (call.argument.empty()) {
        return failure("FETCH needs an address");
    }
    const Page page = fetch(call.argument, settings.max_fetch_chars, 45);
    if (!page.ok) {
        return failure("could not fetch " + call.argument + ": " + page.error);
    }
    ToolResult result;
    result.ok      = true;
    result.summary = "fetched " + call.argument + (page.title.empty() ? "" : ": " + page.title)
                   + (page.how == "browser" ? ", rendered in a browser" : ", as served");
    result.output  = (page.title.empty() ? "" : page.title + "\n") + page.url + "\n\n" + page.text;
    result.detail  = clamp_output(page.text, settings.max_output_bytes);
    return result;
}

/// START, STOP and LOGS
ToolResult do_processes(const ToolCall& call, const WorkshopSettings& settings) {
    if (!settings.allow_run) {
        return failure("running commands is switched off");
    }
    if (settings.processes == nullptr) {
        return failure("nothing can be left running from here");
    }
    Processes& processes = *settings.processes;
    ToolResult result;
    result.ok = true;
    if (call.kind == ToolKind::Start) {
        std::string error;
        const std::string name = processes.start(call.argument, settings.root, error);
        if (name.empty()) {
            return failure("could not start it: " + error);
        }
        // A moment, so a program that dies at once is reported as dead now
        // rather than on the next LOGS.
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        std::string logs;
        bool running = true;
        int status = -1;
        processes.logs(name, 2000, logs, running, status);
        result.summary = "started " + name + ": " + call.argument + (running ? "" : "  (it exited at once)");
        result.output  = "started " + name + " (" + call.argument + ")" + (running ? ", running" : ", which exited with status " + std::to_string(status))
                       + ".\nRead what it prints with LOGS: " + name + " and stop it with STOP: " + name + "."
                       + (logs.empty() ? "" : "\nSo far:\n" + logs);
        result.ok      = running;
        return result;
    }
    // The name is the first word. A model echoes what it was last told --
    // `LOGS: p4 exited with status 127` -- and the name was right.
    std::string name = call.argument;
    if (const std::size_t space = name.find_first_of(" \t"); space != std::string::npos) {
        name.resize(space);
    }
    if (call.kind == ToolKind::Stop) {
        std::string error;
        if (!processes.stop(name, error)) {
            return failure(error);
        }
        result.summary = "stopped " + name;
        result.output  = "stopped " + name;
        return result;
    }
    if (name.empty()) {
        const std::vector<ProcessInfo> all = processes.list();
        result.summary = all.empty() ? "nothing is running" : std::to_string(all.size()) + " running";
        result.output  = all.empty() ? "Nothing was started with START." : "Processes:\n";
        for (const ProcessInfo& one : all) {
            result.output += "  " + one.name + "  " + (one.running ? "running" : "exited " + std::to_string(one.status))
                           + "  " + std::to_string(one.seconds) + "s  " + one.command + "\n";
        }
        return result;
    }
    std::string logs;
    bool running = false;
    int status = -1;
    if (!processes.logs(name, settings.max_output_bytes, logs, running, status)) {
        return failure("there is no process called " + name);
    }
    result.summary = "read the output of " + name + (running ? "" : " (exited)");
    result.output  = name + (running ? " is running" : " exited with status " + std::to_string(status))
                   + ". Its output so far:\n" + (logs.empty() ? "(nothing yet)" : logs);
    result.detail  = logs;
    return result;
}

/// The screen
/// The last screenshot an expert was shown, and the screen it was of: a
/// CLICK's numbers are a place in that picture, which is smaller than the
/// screen whenever the screen is wider than the picture is let be.
struct Shot {
    int picture_w = 0;
    int picture_h = 0;
    int screen_w  = 0;
    int screen_h  = 0;
};
std::mutex last_shot_mutex;
Shot       last_shot;

/// A PNG's width and height, from its header.
bool png_size(const std::filesystem::path& file, int& width, int& height) {
    std::ifstream in(file, std::ios::binary);
    unsigned char header[24] = {};
    if (!in.read(reinterpret_cast<char*>(header), sizeof header) || header[1] != 'P' || header[2] != 'N'
        || header[3] != 'G') {
        return false;
    }
    const auto big = [&header](int at) {
        return (static_cast<int>(header[at]) << 24) | (static_cast<int>(header[at + 1]) << 16)
             | (static_cast<int>(header[at + 2]) << 8) | static_cast<int>(header[at + 3]);
    };
    width  = big(16);
    height = big(20);
    return width > 0 && height > 0;
}

ToolResult do_computer(const ToolCall& call, const WorkshopSettings& settings) {
    if (!settings.computer_control) {
        return failure("using the screen, mouse and keyboard is switched off "
                       "(Settings, Tools, Let experts use this computer)");
    }
    std::istringstream words(call.argument);
    const auto number = [&words](int& out) {
        std::string word;
        if (!(words >> word)) {
            return false;
        }
        try {
            out = std::stoi(word);
            return true;
        } catch (const std::exception&) {
            return false;
        }
    };
    computer::Outcome outcome;
    ToolResult result;
    switch (call.kind) {
        case ToolKind::Screenshot: {
            const std::filesystem::path file = scratch_file(settings, "screenshot", ".png");
            outcome = computer::screenshot(file);
            if (!outcome.ok) {
                return failure(outcome.error);
            }
            result.ok      = true;
            result.summary = outcome.summary;
            // The picture's own size is the one to say: it is what the model
            // sees, and the place it names is turned into the screen's.
            Shot shot;
            const std::string screen = computer::screen_size();
            if (png_size(file, shot.picture_w, shot.picture_h)
                && std::sscanf(screen.c_str(), "%dx%d", &shot.screen_w, &shot.screen_h) == 2) {
                const std::lock_guard<std::mutex> lock(last_shot_mutex);
                last_shot = shot;
            }
            result.output = "[screenshot of the screen"
                          + (shot.picture_w > 0 ? ", " + std::to_string(shot.picture_w) + "x"
                                                    + std::to_string(shot.picture_h) + " pixels" : std::string())
                          + "]";
            attach_picture(result, file, "the screenshot", settings.sees_pictures);
            result.output += "\nCoordinates for CLICK and MOVE are this picture's pixels, from its top left.";
            return result;
        }
        case ToolKind::Click:
        case ToolKind::Move: {
            int x = 0, y = 0;
            if (!number(x) || !number(y)) {
                return failure(std::string(call.kind == ToolKind::Click ? "CLICK" : "MOVE")
                               + " takes two numbers: the x and y of a pixel in the screenshot");
            }
            {
                const std::lock_guard<std::mutex> lock(last_shot_mutex);
                if (last_shot.picture_w > 0 && last_shot.screen_w > 0) {
                    x = static_cast<int>(std::lround(static_cast<double>(x) * last_shot.screen_w / last_shot.picture_w));
                    y = static_cast<int>(std::lround(static_cast<double>(y) * last_shot.screen_h / last_shot.picture_h));
                }
            }
            if (call.kind == ToolKind::Move) {
                outcome = computer::move(x, y);
                break;
            }
            std::string button = "left";
            int count = 1;
            std::string word;
            while (words >> word) {
                word = format::to_lower(word);
                if (word == "right" || word == "middle" || word == "left") { button = word; }
                else if (word == "double") { count = 2; }
                else if (word == "triple") { count = 3; }
            }
            outcome = computer::click(x, y, button, count);
            break;
        }
        case ToolKind::Type: {
            const std::string text = call.content.empty() ? call.argument : call.content;
            outcome = computer::type_text(text);
            break;
        }
        case ToolKind::Key:
            outcome = computer::press(call.argument);
            break;
        case ToolKind::Scroll: {
            std::string direction;
            words >> direction;
            direction = format::to_lower(direction);
            int notches = 3;
            number(notches);
            const int dy = direction == "up" ? -notches : direction == "down" ? notches : 0;
            const int dx = direction == "left" ? -notches : direction == "right" ? notches : 0;
            if (dx == 0 && dy == 0) {
                return failure("SCROLL takes up, down, left or right, and a number of notches");
            }
            outcome = computer::scroll(dx, dy);
            break;
        }
        default:
            return failure("nothing to do");
    }
    if (!outcome.ok) {
        return failure(outcome.error);
    }
    result.ok      = true;
    result.summary = outcome.summary;
    result.output  = outcome.summary + ". Take a SCREENSHOT: to see what happened.";
    return result;
}

/// SEARCH
ToolResult do_search(const ToolCall& call, const SearchSettings& search) {
    if (!search.enabled) {
        return failure("web search is switched off");
    }
    std::string error;
    const std::vector<SearchResult> results = tools::search(call.argument, search, error);

    ToolResult result;
    result.ok      = !results.empty();
    result.summary = "searched \"" + call.argument + "\" ("
                   + std::to_string(results.size()) + " results)";
    result.output  = results.empty()
        ? (error.empty() ? "nothing found" : error)
        : format_for_model(call.argument, results);
    return result;
}

}  // namespace

std::string_view tool_kind_name(ToolKind kind) {
    switch (kind) {
        case ToolKind::List:       return "list";
        case ToolKind::Read:       return "read";
        case ToolKind::Write:      return "write";
        case ToolKind::Edit:       return "edit";
        case ToolKind::Find:       return "find";
        case ToolKind::Render:     return "render";
        case ToolKind::Mcp:        return "tool";
        case ToolKind::Run:        return "run";
        case ToolKind::Search:     return "search";
        case ToolKind::Ask:        return "ask";
        case ToolKind::Note:       return "note";
        case ToolKind::Done:       return "done";
        case ToolKind::Handoff:    return "handoff";
        case ToolKind::Fetch:      return "fetch";
        case ToolKind::Git:        return "git";
        case ToolKind::Gh:         return "gh";
        case ToolKind::Python:     return "python";
        case ToolKind::Start:      return "start";
        case ToolKind::Stop:       return "stop";
        case ToolKind::Logs:       return "logs";
        case ToolKind::Screenshot: return "screenshot";
        case ToolKind::Click:      return "click";
        case ToolKind::Move:       return "move";
        case ToolKind::Type:       return "type";
        case ToolKind::Key:        return "key";
        case ToolKind::Scroll:     return "scroll";
        case ToolKind::None:       break;
    }
    return "none";
}

bool known_shell(std::string_view shell) {
    for (const char* name : {"sh", "bash", "zsh", "fish", "dash", "ksh", "cmd", "powershell", "pwsh"}) {
        if (shell == name) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> shell_argv(std::string_view shell, const std::string& command) {
    const std::string name(shell);
    if (!known_shell(shell)) {
        return {};
    }
    if (name == "cmd") {
        return {"cmd", "/c", command};
    }
    if (name == "powershell" || name == "pwsh") {
        return {name, "-NoProfile", "-NonInteractive", "-Command", command};
    }
    return {name, "-c", command};
}

namespace {

// --- a call written the way LFM2 writes one -------------------------------------
//
// LFM2 and LFM2.5 call a tool as a Python list of calls, and keep to that
// whatever they are told: `[WRITE(path='index.html', content='<!doctype ...')]`.
// Their template wraps it in <|tool_call_start|> and <|tool_call_end|>, which
// do not reach the text. An LFM2.5 2.6B given a build wrote its page that
// way, then READ the same way eight times, and the task stopped with nothing
// written. So the function's name is taken as the verb and its arguments by
// name or in order, and the call is the one the protocol has. Only at the
// start of a line, like a verb.

void append_utf8(std::string& out, unsigned long code) {
    if (code < 0x80) {
        out += static_cast<char>(code);
    } else if (code < 0x800) {
        out += static_cast<char>(0xC0 | (code >> 6));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else if (code < 0x10000) {
        out += static_cast<char>(0xE0 | (code >> 12));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else if (code < 0x110000) {
        out += static_cast<char>(0xF0 | (code >> 18));
        out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    }
}

/// A Python string at `at`, '...' or "..." or either tripled, with an r or u
/// before it or not, its escapes undone and `at` moved past it. A line break
/// inside a single-quoted one is kept, since the model writes them.
std::optional<std::string> python_string(std::string_view text, std::size_t& at) {
    std::size_t i   = at;
    bool        raw = false;
    while (i < text.size() && (text[i] == 'r' || text[i] == 'R' || text[i] == 'u' || text[i] == 'U')) {
        raw = raw || text[i] == 'r' || text[i] == 'R';
        ++i;
    }
    if (i >= text.size() || (text[i] != '\'' && text[i] != '"') || i - at > 1) {
        return std::nullopt;
    }
    const char  quote  = text[i];
    const bool  triple = text.substr(i, 3) == std::string(3, quote);
    std::size_t p      = i + (triple ? 3 : 1);
    std::string value;
    while (p < text.size()) {
        const char c = text[p];
        if (c == quote && (!triple || text.substr(p, 3) == std::string(3, quote))) {
            at = p + (triple ? 3 : 1);
            return value;
        }
        if (c != '\\' || raw || p + 1 >= text.size()) {
            value += c;
            ++p;
            continue;
        }
        const char e = text[p + 1];
        p += 2;
        const auto hex = [&](std::size_t digits) {
            unsigned long code = 0;
            std::size_t   read = 0;
            for (; read < digits && p < text.size() && std::isxdigit(static_cast<unsigned char>(text[p])) != 0;
                 ++read, ++p) {
                code = code * 16 + static_cast<unsigned long>(
                    std::isdigit(static_cast<unsigned char>(text[p])) != 0
                        ? text[p] - '0'
                        : std::tolower(static_cast<unsigned char>(text[p])) - 'a' + 10);
            }
            append_utf8(value, code);
        };
        switch (e) {
            case 'n':  value += '\n'; break;
            case 't':  value += '\t'; break;
            case 'r':  value += '\r'; break;
            case '0':  value += '\0'; break;
            case 'b':  value += '\b'; break;
            case 'f':  value += '\f'; break;
            case 'v':  value += '\v'; break;
            case 'a':  value += '\a'; break;
            case '\\': value += '\\'; break;
            case '\'': value += '\''; break;
            case '"':  value += '"';  break;
            case '\n': break;   // a line continued
            case 'x':  hex(2); break;
            case 'u':  hex(4); break;
            case 'U':  hex(8); break;
            default:   value += '\\'; value += e; break;   // Python keeps an unknown one
        }
    }
    return std::nullopt;   // never closed
}

struct PythonArgument {
    std::string name;    ///< empty when given in order
    std::string value;
};

void skip_space(std::string_view text, std::size_t& at) {
    while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at])) != 0) {
        ++at;
    }
}

/// Whether a value that is not a string is one a call of the model's has: a
/// number, True, False or None. Anything else (a name, a list, a call) is
/// code, like `[list(range(10))]` in a Python answer, and not a call.
bool plain_value(std::string_view value) {
    if (value == "True" || value == "False" || value == "None") {
        return true;
    }
    std::size_t at = value.size() > 1 && (value[0] == '-' || value[0] == '+') ? 1 : 0;
    bool digits = false;
    for (; at < value.size(); ++at) {
        if (std::isdigit(static_cast<unsigned char>(value[at])) != 0) {
            digits = true;
        } else if (value[at] != '.') {
            return false;
        }
    }
    return digits;
}

/// The arguments of a call whose "(" is just before `at`, up to its ")",
/// with `at` moved past that. A value that is not a string is kept as it is
/// written, when it is a plain one.
std::optional<std::vector<PythonArgument>> python_arguments(std::string_view text, std::size_t& at) {
    std::vector<PythonArgument> arguments;
    for (;;) {
        skip_space(text, at);
        if (at >= text.size()) {
            return std::nullopt;
        }
        if (text[at] == ')') {
            ++at;
            return arguments;
        }
        PythonArgument argument;
        std::size_t    name_end = at;
        while (name_end < text.size()
               && (std::isalnum(static_cast<unsigned char>(text[name_end])) != 0 || text[name_end] == '_')) {
            ++name_end;
        }
        std::size_t equals = name_end;
        skip_space(text, equals);
        if (name_end > at && equals < text.size() && text[equals] == '='
            && (equals + 1 >= text.size() || text[equals + 1] != '=')) {
            argument.name = format::to_lower(text.substr(at, name_end - at));
            at            = equals + 1;
            skip_space(text, at);
        }
        if (std::optional<std::string> first = python_string(text, at)) {
            argument.value = std::move(*first);
            // 'one' 'two' is one string in Python.
            for (std::size_t next = at;;) {
                skip_space(text, next);
                std::optional<std::string> more = python_string(text, next);
                if (!more) {
                    break;
                }
                argument.value += *more;
                at = next;
            }
        } else {
            // As written, up to the comma or bracket that ends it.
            const std::size_t start = at;
            int depth = 0;
            for (; at < text.size(); ++at) {
                const char c = text[at];
                if (c == '\'' || c == '"') {
                    if (!python_string(text, at)) {
                        return std::nullopt;
                    }
                    --at;
                } else if (c == '(' || c == '[' || c == '{') {
                    ++depth;
                } else if (c == ')' || c == ']' || c == '}') {
                    if (depth == 0) {
                        break;
                    }
                    --depth;
                } else if (c == ',' && depth == 0) {
                    break;
                }
            }
            argument.value = trim(text.substr(start, at - start));
            if (!plain_value(argument.value)) {
                return std::nullopt;
            }
        }
        arguments.push_back(std::move(argument));
        skip_space(text, at);
        if (at < text.size() && text[at] == ',') {
            ++at;
        } else if (at >= text.size() || text[at] != ')') {
            return std::nullopt;
        }
    }
}

/// The verb a function is named for, or None. WRITE, write and Write alike.
ToolKind verb_named(std::string_view name) {
    std::string upper(name);
    for (char& c : upper) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    for (const Verb& verb : kVerbs) {
        if (upper == verb.word) {
            return verb.kind;
        }
    }
    // The names it is offered them by (native_tools.hpp), when its own parser
    // could not read the call and the words are all there is.
    static constexpr std::pair<std::string_view, ToolKind> kNamed[] = {
        {"LIST_FILES", ToolKind::List},      {"READ_FILE", ToolKind::Read},     {"FIND_IN_FILES", ToolKind::Find},
        {"WRITE_FILE", ToolKind::Write},     {"EDIT_FILE", ToolKind::Edit},     {"RENDER_PAGE", ToolKind::Render},
        {"RUN_COMMAND", ToolKind::Run},      {"RUN_PYTHON", ToolKind::Python},  {"GITHUB", ToolKind::Gh},
        {"START_PROCESS", ToolKind::Start},  {"PROCESS_LOGS", ToolKind::Logs},  {"STOP_PROCESS", ToolKind::Stop},
        {"FETCH_URL", ToolKind::Fetch},      {"WEB_SEARCH", ToolKind::Search},  {"HAND_OFF", ToolKind::Handoff},
        {"TYPE_TEXT", ToolKind::Type},       {"PRESS_KEY", ToolKind::Key},      {"MOVE_MOUSE", ToolKind::Move},
        {"USE_TOOL", ToolKind::Mcp},
    };
    for (const auto& [word, kind] : kNamed) {
        if (upper == word) {
            return kind;
        }
    }
    return ToolKind::None;
}

/// One call, `NAME(arguments)`, at `at`, as the protocol's call.
std::optional<ToolCall> python_call(std::string_view text, std::size_t& at) {
    skip_space(text, at);
    std::size_t name_end = at;
    while (name_end < text.size()
           && (std::isalnum(static_cast<unsigned char>(text[name_end])) != 0 || text[name_end] == '_')) {
        ++name_end;
    }
    const ToolKind kind = verb_named(text.substr(at, name_end - at));
    if (kind == ToolKind::None || name_end >= text.size() || text[name_end] != '(') {
        return std::nullopt;
    }
    at = name_end + 1;
    std::optional<std::vector<PythonArgument>> arguments = python_arguments(text, at);
    if (!arguments) {
        return std::nullopt;
    }

    // By name first, from the names models give them, then in order.
    std::vector<bool> used(arguments->size(), false);
    const auto take = [&](std::initializer_list<std::string_view> names) -> std::optional<std::string> {
        for (const std::string_view name : names) {
            for (std::size_t i = 0; i < arguments->size(); ++i) {
                if (!used[i] && (*arguments)[i].name == name) {
                    used[i] = true;
                    return (*arguments)[i].value;
                }
            }
        }
        return std::nullopt;
    };
    const auto next = [&]() -> std::optional<std::string> {
        for (std::size_t i = 0; i < arguments->size(); ++i) {
            if (!used[i] && (*arguments)[i].name.empty()) {
                used[i] = true;
                return (*arguments)[i].value;
            }
        }
        return std::nullopt;
    };
    const auto rest = [&]() {
        std::string joined;
        for (std::size_t i = 0; i < arguments->size(); ++i) {
            if (!used[i]) {
                used[i] = true;
                joined += (joined.empty() ? "" : " ") + (*arguments)[i].value;
            }
        }
        return joined;
    };
    const std::initializer_list<std::string_view> kPath = {"path", "file", "filename", "file_path", "filepath",
                                                           "file_name", "target", "name", "page", "dir",
                                                           "directory", "folder"};
    const std::initializer_list<std::string_view> kBody = {"content", "contents", "text", "code", "body",
                                                           "data", "source", "file_content", "new_content",
                                                           "script", "arguments"};

    ToolCall call;
    call.kind = kind;
    switch (kind) {
        case ToolKind::Write:
        case ToolKind::Mcp: {
            const std::optional<std::string> path = kind == ToolKind::Mcp ? take({"tool", "name", "server"})
                                                                          : take(kPath);
            const std::optional<std::string> body = take(kBody);
            call.argument = path ? *path : next().value_or("");
            call.content  = body ? *body : next().value_or("");
            break;
        }
        case ToolKind::Python:
        case ToolKind::Type: {
            const std::optional<std::string> body = take(kBody);
            call.content = body ? *body : next().value_or("");
            if (kind == ToolKind::Type && call.content.find('\n') == std::string::npos) {
                call.argument = std::exchange(call.content, std::string());
            }
            break;
        }
        case ToolKind::Edit: {
            const std::optional<std::string> path = take(kPath);
            call.argument = path ? *path : next().value_or("");
            const std::optional<std::string> old_text =
                take({"search", "old", "old_string", "old_text", "find", "original", "before"});
            const std::optional<std::string> new_text =
                take({"replace", "new", "new_string", "new_text", "replacement", "updated", "after"});
            if (old_text && new_text) {
                call.content = "<<<<<<< SEARCH\n" + *old_text + "\n=======\n" + *new_text + "\n>>>>>>> REPLACE\n";
            } else {
                const std::optional<std::string> body = take({"content", "edits", "blocks", "diff", "changes"});
                call.content = body ? *body : next().value_or("");
            }
            break;
        }
        case ToolKind::Run:
        case ToolKind::Git:
        case ToolKind::Gh:
        case ToolKind::Start: {
            const std::optional<std::string> command = take({"command", "cmd", "args", "arguments", "line"});
            if (const std::optional<std::string> shell = take({"shell"});
                shell && known_shell(format::to_lower(*shell))) {
                call.shell = format::to_lower(*shell);
            }
            call.argument = command ? *command : rest();
            break;
        }
        case ToolKind::Render: {
            const std::optional<std::string> page = take(kPath);
            const std::optional<std::string> out  = take({"out", "output", "to", "png", "pdf", "picture", "image"});
            call.argument = page ? *page : next().value_or("");
            if (out) {
                call.argument += " to " + *out;
            }
            if (const std::string more = rest(); !more.empty()) {
                call.argument += " " + more;
            }
            break;
        }
        default: {
            const std::optional<std::string> named =
                take({"path", "file", "filename", "file_path", "dir", "directory", "folder", "query", "pattern",
                      "url", "summary", "text", "message", "question", "note", "task", "name", "keys", "key"});
            call.argument = named ? *named : rest();
            break;
        }
    }
    if (!keeps_argument_verbatim(kind)) {
        call.argument = unquote(call.argument);
    }
    return call;
}

constexpr std::string_view kToolCallOpen = "<|tool_call_start|>";

/// Whether a line opens the way such a call does, `[VERB(`, so that the lines
/// after it are only gathered up for one that might be.
bool opens_python_call(std::string_view line) {
    std::size_t at = 0;
    skip_space(line, at);
    if (line.substr(at, kToolCallOpen.size()) == kToolCallOpen) {
        at += kToolCallOpen.size();
        skip_space(line, at);
    }
    if (at >= line.size() || line[at] != '[') {
        return false;
    }
    std::size_t end = ++at;
    while (end < line.size() && (std::isalnum(static_cast<unsigned char>(line[end])) != 0 || line[end] == '_')) {
        ++end;
    }
    return end < line.size() && line[end] == '(' && verb_named(line.substr(at, end - at)) != ToolKind::None;
}

/// A call in LFM2's way that opens the text, or nothing. `consumed` is how much
/// of the text it took. A second call in the same list is named in `unrun`.
std::optional<ToolCall> python_call_list(std::string_view text, std::size_t& consumed) {
    std::size_t at = 0;
    skip_space(text, at);
    if (text.substr(at, kToolCallOpen.size()) == kToolCallOpen) {
        at += kToolCallOpen.size();
        skip_space(text, at);
    }
    if (at >= text.size() || text[at] != '[') {
        return std::nullopt;
    }
    ++at;
    std::optional<ToolCall> call = python_call(text, at);
    if (!call) {
        return std::nullopt;
    }
    skip_space(text, at);
    if (at < text.size() && text[at] == ',') {
        ++at;
        skip_space(text, at);
        const std::size_t second = at;
        std::size_t       end    = at;
        if (python_call(text, end)) {
            call->unrun = trim(text.substr(second, end - second));
            at          = end;
        }
        while (at < text.size() && text[at] != ']') {
            ++at;
        }
    }
    if (at >= text.size() || text[at] != ']') {
        return std::nullopt;
    }
    consumed = at + 1;
    return call;
}

}  // namespace

std::optional<ToolCall> parse_tool_call(std::string_view answer, std::string_view reasoning) {
    // The first call in the reply, except that a NOTE gives way to an action
    // after it. Models narrate before they act -- "NOTE: starting task 1",
    // then the WRITE -- and taking the narration as the call threw the
    // WRITE away, round after round: a 14B coder wrote eight NOTEs and no
    // file before the loop noticed. A NOTE on its own is still a NOTE.
    //
    // One call is run a reply. A second one in the answer is named in the
    // call, so the result can say it was not run and the model sends it
    // again rather than taking it as done.
    const auto scan = [](std::string_view text, bool names_the_next) -> std::optional<ToolCall> {
        const std::vector<std::string> lines = split_lines(text);
        std::optional<ToolCall> note;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            ToolCall call;
            call.kind = verb_of(lines[i], call.argument, call.shell);
            if (call.kind == ToolKind::None && opens_a_block(lines, i + 1)) {
                // The file's name and nothing else over an edit's blocks, which
                // is how some other tools have an edit written.
                if (std::string name = only_a_name(lines[i]); !name.empty()) {
                    call.kind     = ToolKind::Edit;
                    call.argument = std::move(name);
                }
            }
            if (call.kind == ToolKind::None) {
                // LFM2's own way, which runs over several lines when a
                // file's contents are in it.
                if (!opens_python_call(lines[i])) {
                    continue;
                }
                std::string from;
                for (std::size_t j = i; j < lines.size(); ++j) {
                    from += lines[j];
                    from += '\n';
                }
                std::size_t                   consumed = 0;
                const std::optional<ToolCall> own      = python_call_list(from, consumed);
                if (!own) {
                    continue;
                }
                const std::size_t through =
                    i + static_cast<std::size_t>(std::count(from.begin(), from.begin() + static_cast<std::ptrdiff_t>(consumed), '\n'));
                if (own->kind == ToolKind::Note) {
                    if (!note) {
                        note = own;
                    }
                    i = through;
                    continue;
                }
                call = *own;
                for (std::size_t j = through + 1; names_the_next && call.unrun.empty() && j < lines.size(); ++j) {
                    std::string argument;
                    std::string shell;
                    const ToolKind next = verb_of(lines[j], argument, shell);
                    if (next != ToolKind::None && next != ToolKind::Note) {
                        call.unrun = trim(lines[j]);
                    }
                }
                if (!names_the_next) {
                    call.unrun.clear();
                }
                return call;
            }
            // "RUN: RENDER: index.html to page.png" -- one of these verbs handed
            // to the shell, where it is a command not found. Taken as the verb.
            if (call.kind == ToolKind::Run) {
                ToolCall inner;
                inner.kind = verb_of(call.argument, inner.argument, inner.shell);
                if (inner.kind != ToolKind::None && inner.kind != ToolKind::Run && inner.kind != ToolKind::Note) {
                    call = inner;
                }
            }
            if (call.kind == ToolKind::Note) {
                if (!note) {
                    note = call;
                }
                continue;
            }
            if (only_says(call, lines, i + 1)) {
                continue;
            }
            std::size_t end = i + 1;
            // A WRITE with an edit's blocks after it: see as_meant.
            const bool blocks = call.kind == ToolKind::Edit
                             || (call.kind == ToolKind::Write && opens_a_block(lines, end));
            if (!blocks && (call.kind == ToolKind::Write || call.kind == ToolKind::Python || call.kind == ToolKind::Mcp
                            || (call.kind == ToolKind::Type && call.argument.empty()))) {
                call.content = collect_body(lines, end, call.kind == ToolKind::Write ? holds_fences(call.argument)
                                                                                     : call.kind != ToolKind::Python);
            }
            if (blocks) {
                // The blocks, with whatever fences a model put round them,
                // which parse_edit_blocks sets aside -- up to a call on a line
                // of its own outside a block. A second EDIT in the reply is
                // for another file, and its blocks were once tried on this one.
                bool inside = false;
                for (; end < lines.size(); ++end) {
                    const Marker marker = marker_of(lines[end]);
                    inside = marker == Marker::Search || (inside && marker != Marker::Replace);
                    std::string argument;
                    std::string shell;
                    if (!inside && marker == Marker::None
                        && verb_of(lines[end], argument, shell) != ToolKind::None) {
                        break;
                    }
                    call.content += lines[end];
                    call.content += '\n';
                }
            }
            for (; names_the_next && end < lines.size(); ++end) {
                std::string argument;
                std::string shell;
                const ToolKind next = verb_of(lines[end], argument, shell);
                if (next != ToolKind::None && next != ToolKind::Note) {
                    call.unrun = trim(lines[end]);
                    break;
                }
                // Another file with only its name over it, which is no call
                // yet: named as the one it would have to be.
                if (const std::size_t under = next_said(lines, end + 1);
                    call.kind == ToolKind::Write && next == ToolKind::None && under < lines.size()
                    && fence_of(lines[under]).length > 0) {
                    if (const std::string name = only_a_name(lines[end]); !name.empty()) {
                        call.unrun = "WRITE: " + name;
                        break;
                    }
                }
            }
            return call;
        }
        return note;
    };

    if (const std::optional<ToolCall> call = scan(answer, true)) {
        return call;
    }
    // Only when there was nothing for the user. A model that has written an
    // answer is answering, and a tool-trained model that writes its call on a
    // reasoning channel has not.
    if (trim(answer).empty()) {
        return scan(reasoning, false);
    }
    return std::nullopt;
}

std::size_t makes_up_what_it_asked_for(std::string_view answer, std::size_t from) {
    constexpr std::size_t kNone = std::string_view::npos;
    // Whether the line from `start` to `end` is one of the three, and not in a
    // fence of its own, whose end is then what comes after it.
    const auto asks = [&answer](std::size_t start, std::size_t end, bool fenced) {
        std::string argument;
        std::string shell;
        const ToolKind kind = verb_of(answer.substr(start, end - start), argument, shell);
        if (kind != ToolKind::Read && (!fenced || (kind != ToolKind::List && kind != ToolKind::Find))) {
            return false;
        }
        bool inside = false;
        if (fenced) {
            for (const std::string& line : split_lines(answer.substr(0, start))) {
                inside = inside != is_fence(line);
            }
        }
        return !inside;
    };
    // The line the piece begins in, and each after it.
    std::size_t start = from == 0 ? kNone : answer.rfind('\n', from - 1);
    for (start = start == kNone ? 0 : start + 1; start < answer.size();) {
        const std::size_t line_end = answer.find('\n', start);
        const std::size_t said     = answer.find_first_not_of(" \t\r", start);
        // Something on this line, and it is no fence, nor the start of one,
        // which says nothing yet.
        const std::string_view word = said < line_end && said != kNone ? answer.substr(said, 3) : std::string_view();
        if (start > 0 && word.find_first_not_of('`') != kNone && word.find_first_not_of('~') != kNone) {
            const bool  numbered = read_numbered(answer.substr(start));
            bool        fenced   = false;
            std::size_t end      = start - 1;
            while (end != kNone) {
                const std::size_t before = end == 0 ? kNone : answer.rfind('\n', end - 1);
                const std::size_t first  = before == kNone ? 0 : before + 1;
                const std::string above  = trim(answer.substr(first, end - first));
                if (is_fence(above) && !fenced) {
                    fenced = true;
                } else if (!above.empty()) {
                    if ((numbered || fenced) && asks(first, end, fenced)) {
                        return end;
                    }
                    break;
                }
                end = before;
            }
        }
        if (line_end == kNone) {
            break;
        }
        start = line_end + 1;
    }
    return kNone;
}

ToolKind attempted_tool_call(std::string_view answer, std::string_view reasoning) {
    const auto scan = [](std::string_view text) {
        for (const std::string& line : split_lines(text)) {
            const std::string trimmed = trim(line);
            for (const Verb& verb : kVerbs) {
                if (colon_optional(verb.kind)) {
                    continue;  // those already parse without one
                }
                if (trimmed.size() > verb.word.size() &&
                    trimmed.compare(0, verb.word.size(), verb.word) == 0 &&
                    trimmed[verb.word.size()] != ':' &&
                    // A word that merely begins with a verb -- "STOPPING the
                    // server" -- is prose, and GH alone would match "GHOST".
                    !(std::isalpha(static_cast<unsigned char>(trimmed[verb.word.size()])) != 0)) {
                    return verb.kind;
                }
                // A bare verb on a line of its own -- "DONE" -- is the same
                // mistake with nothing after it.
                if (trimmed == verb.word) {
                    return verb.kind;
                }
            }
        }
        return ToolKind::None;
    };
    if (const ToolKind kind = scan(answer); kind != ToolKind::None) {
        return kind;
    }
    return trim(answer).empty() ? scan(reasoning) : ToolKind::None;
}

ToolKind call_inside_a_line(std::string_view answer, std::string_view reasoning) {
    const auto scan = [](std::string_view text) {
        const std::vector<std::string> lines = split_lines(text);
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const std::string trimmed = trim(lines[i]);
            for (const Verb& verb : kVerbs) {
                if (verb.kind != ToolKind::Write && verb.kind != ToolKind::Edit) {
                    continue;
                }
                const std::string word = std::string(verb.word) + ":";
                const std::size_t at   = trimmed.find(word);
                // After a word and a space, "Here it is. WRITE: a.txt", and
                // naming something: not the start of the line, which is a call,
                // and not REWRITE: or a verb with nothing after it.
                if (at == std::string::npos || at == 0 || trimmed[at - 1] != ' '
                    || trim(std::string_view(trimmed).substr(at + word.size())).empty()) {
                    continue;
                }
                // And what goes with it on the lines after: a fence, or an
                // edit's first block. Without that it is a sentence about one.
                std::size_t next = i + 1;
                while (next < lines.size() && trim(lines[next]).empty()) {
                    ++next;
                }
                if (next < lines.size()
                    && (is_fence(lines[next])
                        || (verb.kind == ToolKind::Edit && marker_of(lines[next]) == Marker::Search))) {
                    return verb.kind;
                }
            }
        }
        return ToolKind::None;
    };
    if (const ToolKind kind = scan(answer); kind != ToolKind::None) {
        return kind;
    }
    return trim(answer).empty() ? scan(reasoning) : ToolKind::None;
}

namespace {

/// A line with its indentation and trailing spaces set aside, for the
/// forgiving match.
std::string bare(const std::string& line) { return trim(line); }

/// The indentation a line opens with.
std::string indent_of(const std::string& line) {
    std::size_t end = 0;
    while (end < line.size() && (line[end] == ' ' || line[end] == '\t')) {
        ++end;
    }
    return line.substr(0, end);
}

/// How many times `needle` occurs in `text`, not overlapping, and where the
/// first is.
std::size_t occurrences(const std::string& text, const std::string& needle, std::size_t& first) {
    std::size_t count = 0;
    first = std::string::npos;
    for (std::size_t at = text.find(needle); at != std::string::npos;
         at = text.find(needle, at + std::max<std::size_t>(needle.size(), 1))) {
        if (count == 0) {
            first = at;
        }
        ++count;
    }
    return count;
}

/// SEARCH lines with READ's line numbers taken off. READ shows a file as
/// "12<tab>line", and a small model copies the numbers with the lines; when
/// every line with anything on it starts with one, and they count up one at
/// a time, they are READ's and not the file's.
std::vector<std::string> without_line_numbers(const std::vector<std::string>& lines) {
    // Where each line's text starts, and for one set off by spaces alone,
    // how many: the separator is the fewest of them, and the rest of any
    // run is the line's own indentation.
    std::vector<std::size_t> starts(lines.size(), 0);
    std::vector<bool>        by_spaces(lines.size(), false);
    long        expected = -1;
    std::size_t numbered = 0;
    std::size_t fewest   = std::string::npos;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        if (trim(line).empty()) {
            continue;
        }
        std::size_t at = 0;
        while (at < line.size() && line[at] == ' ') {
            ++at;
        }
        const std::size_t digits = at;
        while (at < line.size() && std::isdigit(static_cast<unsigned char>(line[at])) != 0) {
            ++at;
        }
        if (at == digits || at - digits > 6) {
            return lines;
        }
        const long number = std::stol(line.substr(digits, at - digits));
        if (expected >= 0 && number != expected) {
            return lines;
        }
        expected = number + 1;
        // The separator: READ's tab, or what a model wrote instead -- spaces,
        // or a bar or a colon with a space either side.
        std::size_t text = at;
        if (text < line.size() && line[text] == '\t') {
            ++text;
        } else {
            while (text < line.size() && line[text] == ' ') {
                ++text;
            }
            if (text < line.size() && (line[text] == '|' || line[text] == ':')) {
                ++text;
                if (text < line.size() && line[text] == ' ') {
                    ++text;
                }
            } else if (text == at && text < line.size()) {
                return lines;   // "12px": a number that is part of the line
            } else {
                by_spaces[i] = true;
                fewest = std::min(fewest, text - at);
                text = at;
            }
        }
        ++numbered;
        starts[i] = text;
    }
    // Spaces alone are believed only of lines that count up: "20 pears" by
    // itself is a line about pears.
    const bool spaced = fewest != std::string::npos;
    if (numbered == 0 || (spaced && numbered < 2)) {
        return lines;
    }
    std::vector<std::string> out;
    out.reserve(lines.size());
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (trim(lines[i]).empty()) {
            out.push_back(lines[i]);
        } else {
            out.push_back(lines[i].substr(starts[i] + (by_spaces[i] ? fewest : 0)));
        }
    }
    return out;
}

/// `lines` joined back, with a newline after each when `ends` says the text
/// had one.
std::string joined(const std::vector<std::string>& lines, bool ends) {
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        out += lines[i];
        if (i + 1 < lines.size() || ends) {
            out += '\n';
        }
    }
    return out;
}

/// REPLACE lines with READ's numbers taken off. A model that copied them
/// into the SEARCH copies them into the lines it writes too, and they would
/// land in the file as text: "51<tab></body>". Taken off when the SEARCH had
/// them, or when every line written has one -- READ's own format, digits and
/// a tab, which no file line starts with by chance on every line.
std::string without_read_numbers(const std::string& text, bool search_had_them) {
    std::vector<std::string> lines = split_lines(text);
    bool every = false;
    for (const std::string& line : lines) {
        if (trim(line).empty()) {
            continue;
        }
        if (!read_numbered(line)) {
            every = false;
            break;
        }
        every = true;
    }
    if (!search_had_them && !every) {
        return text;
    }
    for (std::string& line : lines) {
        if (read_numbered(line)) {
            line.erase(0, line.find('\t') + 1);
        }
    }
    return joined(lines, !text.empty() && text.back() == '\n');
}

/// Where `wanted` is in `lines`, compared without indentation -- and, when
/// `skip_blank`, without the blank lines either side may have that the other
/// has not. Each match is the first line and how many lines of the file it
/// covers.
std::vector<std::pair<std::size_t, std::size_t>> find_lines(const std::vector<std::string>& lines,
                                                            const std::vector<std::string>& wanted,
                                                            bool skip_blank) {
    std::vector<std::pair<std::size_t, std::size_t>> found;
    std::vector<std::string> want;
    for (const std::string& line : wanted) {
        if (!skip_blank || !trim(line).empty()) {
            want.push_back(bare(line));
        }
    }
    if (want.empty()) {
        return found;
    }
    for (std::size_t at = 0; at < lines.size(); ++at) {
        if (bare(lines[at]) != want.front()) {
            continue;
        }
        std::size_t k = 0;
        std::size_t end = at;
        for (; end < lines.size() && k < want.size(); ++end) {
            if (skip_blank && trim(lines[end]).empty()) {
                continue;
            }
            if (bare(lines[end]) != want[k]) {
                break;
            }
            ++k;
        }
        if (k == want.size()) {
            found.emplace_back(at, end - at);
        }
    }
    return found;
}

/// The lines of the file nearest to what a model meant: the stretch the
/// size of its SEARCH sharing the most lines with it, numbered as READ shows
/// them. Said back when nothing matched, so the next try has the file's own
/// text to copy rather than the model's memory of it.
std::string nearest_lines(const std::vector<std::string>& lines, const std::vector<std::string>& wanted) {
    if (wanted.empty() || lines.empty()) {
        return {};
    }
    const std::size_t span = std::min<std::size_t>(std::max<std::size_t>(wanted.size(), 1), 20);
    std::size_t best_at = 0;
    std::size_t best = 0;
    for (std::size_t at = 0; at < lines.size(); ++at) {
        std::size_t shared = 0;
        for (std::size_t k = 0; k < span && at + k < lines.size(); ++k) {
            const std::string line = bare(lines[at + k]);
            if (line.empty()) {
                continue;
            }
            for (const std::string& one : wanted) {
                if (bare(one) == line) {
                    ++shared;
                    break;
                }
            }
        }
        if (shared > best) {
            best    = shared;
            best_at = at;
        }
    }
    if (best == 0) {
        return {};
    }
    std::string out;
    for (std::size_t k = 0; k < span && best_at + k < lines.size(); ++k) {
        out += std::to_string(best_at + k + 1) + "\t" + lines[best_at + k] + "\n";
    }
    return out;
}

/// What a block that went from SEARCH straight to >>>>>>> REPLACE meant,
/// from the lines after the marker: none, the lines are to go; lines sharing
/// one with the SEARCH, the marker was used as the divider and they are the
/// new lines. Anything else is not a guess worth making -- taking new lines
/// for a deletion once threw away the rules a model was changing.
bool settle_unmarked(EditBlock& block, std::vector<std::string> after, std::string& error) {
    while (!after.empty() && trim(after.back()).empty()) {
        after.pop_back();
    }
    while (!after.empty() && trim(after.front()).empty()) {
        after.erase(after.begin());
    }
    if (after.empty()) {
        return true;
    }
    const std::vector<std::string> old_lines = without_line_numbers(split_lines(block.search));
    bool shared = false;
    for (const std::string& line : without_line_numbers(after)) {
        for (const std::string& old : old_lines) {
            shared = shared || (!trim(line).empty() && bare(line) == bare(old));
        }
    }
    if (!shared) {
        error = "a block went from SEARCH straight to >>>>>>> REPLACE with other lines after it. "
                "Put ======= between the lines to change and the new ones, and >>>>>>> REPLACE "
                "after the new ones";
        return false;
    }
    block.replace = joined(after, false);
    return true;
}

}  // namespace

/// How far a named line may be from where the text is: it was read a step
/// ago, and an edit since may have moved it.
constexpr std::size_t kLineSlack = 2;

/// Which of the lines `found`, from 1, a block naming `wanted` means: the
/// nearest, when it is close and nearer than the others.
std::optional<std::size_t> named_line(const std::vector<std::size_t>& found, std::size_t wanted) {
    if (wanted == 0) {
        return std::nullopt;
    }
    std::optional<std::size_t> best;
    std::size_t gap  = std::numeric_limits<std::size_t>::max();
    bool        tied = false;
    for (std::size_t k = 0; k < found.size(); ++k) {
        const std::size_t away = found[k] > wanted ? found[k] - wanted : wanted - found[k];
        if (away < gap) {
            gap  = away;
            best = k;
            tied = false;
        } else if (away == gap) {
            tied = true;
        }
    }
    return tied || gap > kLineSlack ? std::nullopt : best;
}

/// What a model is told of text the file has more than once: where it is, so
/// that it can say which instead of reading the file again to find out.
std::string in_many_places(const std::string& which, const std::vector<std::size_t>& found) {
    const std::size_t shown = std::min<std::size_t>(found.size(), 6);
    std::string where;
    for (std::size_t k = 0; k < shown; ++k) {
        if (k > 0) {
            where += k + 1 == shown && shown == found.size() ? " and " : ", ";
        }
        where += std::to_string(found[k]);
    }
    if (shown < found.size()) {
        where += " and more";
    }
    return which + "those lines are in the file " + std::to_string(found.size()) + " times, at lines " + where
         + ": give at_line for the one to change, or include more of the lines around it";
}

/// New lines with no >>>>>>> REPLACE after them, in a reply whose ``` block
/// closed there: they end where it does. False, and left alone, unless there is
/// one fence and it can only be the closing one.
bool ends_at_its_fence(std::string& replace) {
    std::vector<std::string> lines = split_lines(replace);
    std::size_t at = lines.size();
    for (std::size_t k = 0; k < lines.size(); ++k) {
        if (is_fence(lines[k])) {
            if (at != lines.size()) {
                return false;
            }
            at = k;
        }
    }
    if (at == lines.size() || trim(lines[at]).find_first_not_of("`~") != std::string::npos) {
        return false;
    }
    lines.resize(at);
    replace = joined(lines, false);
    return true;
}

/// Git's "<<<<<<< HEAD", which a file being merged has in it.
bool opens_a_conflict(const std::string& line) {
    const std::string text = trim(line);
    return text.rfind("<<<<<<< ", 0) == 0
        && (marker_of(line) == Marker::None || format::to_lower(trim(text.substr(7))) == "head");
}

/// ">>>>>>> REPLACE", by that word: the end of a block and of no conflict.
bool ends_a_block(const std::string& line) {
    const std::string text = trim(line);
    const std::string word = format::to_lower(trim(text.substr(std::min(text.find_first_not_of('>'), text.size()))));
    return text.rfind(">>>>>", 0) == 0 && (word == "replace" || word == "updated");
}

std::vector<EditBlock> parse_edit_blocks(std::string_view body, std::string& error) {
    std::vector<EditBlock> blocks;
    // After: a SEARCH went straight to >>>>>>> REPLACE, and the lines up to
    // the next marker or fence say whether that was a deletion.
    enum class Part { Outside, Search, Replace, After } part = Part::Outside;
    EditBlock current;
    std::vector<std::string> after;
    bool search_started = false;
    bool replace_started = false;
    bool conflict = false;   // among the lines of a merge conflict the file has in it
    for (const std::string& line : split_lines(body)) {
        Marker marker = marker_of(line);
        if (part == Part::Search || part == Part::Replace) {
            // Its own markers are what is being taken out, and end nothing.
            conflict = conflict || opens_a_conflict(line);
            if (conflict && marker != Marker::None && !ends_a_block(line)) {
                conflict = marker != Marker::Replace;
                marker   = Marker::None;
            }
        }
        if (part == Part::After) {
            if (marker == Marker::None && !is_fence(line)) {
                after.push_back(line);
                continue;
            }
            if (!settle_unmarked(current, std::move(after), error)) {
                return {};
            }
            blocks.push_back(std::move(current));
            after.clear();
            part = Part::Outside;
        }
        if (part == Part::Outside) {
            if (marker == Marker::Search) {
                part = Part::Search;
                conflict = false;
                current = EditBlock{};
                current.line = line_on_marker(line);
                search_started = false;
            }
            continue;   // a fence, a sentence, a blank line: not part of a block
        }
        if (part == Part::Search) {
            if (marker == Marker::Divider) {
                part = Part::Replace;
                replace_started = false;
                continue;
            }
            if (marker == Marker::Replace) {
                part = Part::After;
                continue;
            }
            current.search += (search_started ? "\n" : "") + line;
            search_started = true;
            continue;
        }
        if (marker == Marker::Replace) {
            blocks.push_back(std::move(current));
            part = Part::Outside;
            continue;
        }
        current.replace += (replace_started ? "\n" : "") + line;
        replace_started = true;
    }
    if (part == Part::After) {
        if (!settle_unmarked(current, std::move(after), error)) {
            return {};
        }
        blocks.push_back(std::move(current));
        part = Part::Outside;
    }
    if (part == Part::Replace && ends_at_its_fence(current.replace)) {
        blocks.push_back(std::move(current));
        part = Part::Outside;
    }
    if (part != Part::Outside) {
        error = part == Part::Search ? "a SEARCH block has no ======= line after it"
                                     : "a block has no >>>>>>> REPLACE line to end it";
        return {};
    }
    if (blocks.empty()) {
        error = "EDIT needs SEARCH/REPLACE blocks on the lines after it, like this:\n"
                "EDIT: style.css\n<<<<<<< SEARCH\n  color: red;\n=======\n  color: blue;\n>>>>>>> REPLACE";
    }
    return blocks;
}

std::optional<std::string> apply_edit_blocks(const std::string& text, const std::vector<EditBlock>& blocks,
                                             std::string& error) {
    // Windows line ends are set aside and given back: the blocks come a line
    // at a time, as the model wrote them, and a file edited on a Mac must
    // not come back from it converted.
    const bool  windows = ends_lines_as_windows(text);
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (!(windows && text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n')) {
            out += text[i];
        }
    }
    for (std::size_t n = 0; n < blocks.size(); ++n) {
        const EditBlock& block = blocks[n];
        const std::string which = blocks.size() > 1 ? "block " + std::to_string(n + 1) + ": " : "";

        // An empty SEARCH: the replacement is the file, when there is none yet.
        if (trim(block.search).empty()) {
            if (!trim(out).empty()) {
                error = which + "the SEARCH part is empty, and the file is not. Copy the lines "
                                "to change into it";
                return std::nullopt;
            }
            out = block.replace + (block.replace.empty() || block.replace.back() == '\n' ? "" : "\n");
            continue;
        }

        // As written.
        std::size_t first = 0;
        const std::size_t exact = occurrences(out, block.search, first);
        if (exact == 1) {
            out.replace(first, block.search.size(), without_read_numbers(block.replace, false));
            continue;
        }
        if (exact > 1) {
            std::vector<std::size_t> places;
            std::vector<std::size_t> found;
            std::size_t line = 1;
            std::size_t read = 0;
            for (std::size_t at = out.find(block.search); at != std::string::npos;
                 at = out.find(block.search, at + block.search.size())) {
                line += static_cast<std::size_t>(std::count(out.begin() + static_cast<std::ptrdiff_t>(read),
                                                            out.begin() + static_cast<std::ptrdiff_t>(at), '\n'));
                read = at;
                places.push_back(at);
                found.push_back(line);
            }
            const std::optional<std::size_t> chosen = named_line(found, block.line);
            if (!chosen) {
                error = in_many_places(which, found);
                return std::nullopt;
            }
            out.replace(places[*chosen], block.search.size(), without_read_numbers(block.replace, false));
            continue;
        }

        // Line by line, with the indentation set aside. A blank last line is
        // a line of the file, and stays.
        std::vector<std::string> lines = split_lines(out);
        const bool ends = !out.empty() && out.back() == '\n';
        const std::vector<std::string> written = split_lines(block.search);
        std::vector<std::string> wanted = without_line_numbers(written);
        const bool numbered = wanted != written;
        while (!wanted.empty() && trim(wanted.back()).empty()) {
            wanted.pop_back();
        }
        while (!wanted.empty() && trim(wanted.front()).empty()) {
            wanted.erase(wanted.begin());
        }
        // Then with the blank lines set aside, which a model adds and drops
        // without noticing.
        std::vector<std::pair<std::size_t, std::size_t>> starts = find_lines(lines, wanted, false);
        if (starts.empty()) {
            starts = find_lines(lines, wanted, true);
        }
        if (starts.empty()) {
            error = which + "those lines are not in the file. Copy the lines to change exactly as they are, "
                            "without the line numbers";
            if (const std::string near = nearest_lines(lines, wanted); !near.empty()) {
                error += ". The nearest lines in it are:\n" + near;
            } else if (lines.size() <= 200) {
                // Nothing like them at all: the model is working from a file
                // it remembers rather than the one there. A file this short
                // is better written whole than patched from memory.
                error += ". READ it again, or WRITE the whole file, which for one of "
                       + std::to_string(lines.size()) + " lines is simpler";
            } else {
                error += ". READ it again first";
            }
            return std::nullopt;
        }
        if (starts.size() > 1) {
            std::vector<std::size_t> found;
            found.reserve(starts.size());
            for (const auto& start : starts) {
                found.push_back(start.first + 1);
            }
            const std::optional<std::size_t> chosen = named_line(found, block.line);
            if (!chosen) {
                error = in_many_places(which, found);
                return std::nullopt;
            }
            starts = {starts[*chosen]};
        }
        // The replacement moved to where the lines it replaces sit: the
        // difference between the first SEARCH line's indentation and the
        // file's is added to, or taken from, every replacement line.
        const std::size_t at      = starts.front().first;
        const std::size_t covered = starts.front().second;
        const std::string had  = indent_of(lines[at]);
        const std::string gave = indent_of(wanted.front());
        // Numbered the way the SEARCH lines were, when they were.
        std::vector<std::string> replacement = split_lines(block.replace);
        if (const std::vector<std::string> bare_lines = without_line_numbers(replacement);
            numbered && bare_lines != replacement) {
            replacement = bare_lines;
        } else {
            replacement = split_lines(without_read_numbers(block.replace, numbered));
        }
        while (!replacement.empty() && trim(replacement.back()).empty()) {
            replacement.pop_back();
        }
        for (std::string& line : replacement) {
            if (trim(line).empty()) {
                continue;
            }
            if (line.compare(0, gave.size(), gave) == 0) {
                line = had + line.substr(gave.size());
            }
        }
        lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(at),
                    lines.begin() + static_cast<std::ptrdiff_t>(at + covered));
        lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(at), replacement.begin(), replacement.end());
        out = joined(lines, ends);
    }
    return windows ? with_windows_ends(out) : out;
}

namespace {

/// How much of a file has to be in what an EDIT gives with no SEARCH in it for
/// that to be the file written out again, change and all.
constexpr double kWrittenOutAgain = 0.7;

/// Whether `text` begins as an HTML page, and with `whole` ends as one too.
bool is_a_page(const std::string& text, bool whole) {
    const std::string page = format::to_lower(trim(text));
    constexpr std::string_view end = "</html>";
    return (page.rfind("<!doctype html", 0) == 0 || page.rfind("<html", 0) == 0)
        && (!whole || (page.size() > end.size() && page.compare(page.size() - end.size(), end.size(), end) == 0));
}

/// The whole new file, from an EDIT that is only a ``` block. Nothing when it is
/// a part of one, which says nothing about where it goes: most of what the file
/// has is not in it. A page from its first tag to its last is all of one, however
/// little it has in common with the page that is there.
std::optional<std::string> written_out_again(const std::string& body, const std::optional<std::string>& before) {
    std::vector<std::string> inside;
    std::size_t fences = 0;
    for (const std::string& line : split_lines(body)) {
        if (is_fence(line)) {
            ++fences;
        } else if (fences == 1) {
            inside.push_back(line);
        }
    }
    if (fences != 2 || inside.empty()) {
        return std::nullopt;
    }
    if (before && !(is_a_page(*before, false) && is_a_page(joined(inside, true), true))) {
        std::map<std::string, std::size_t> there;
        for (const std::string& line : inside) {
            ++there[trim(line)];
        }
        std::size_t lines = 0;
        std::size_t kept  = 0;
        for (const std::string& line : split_lines(*before)) {
            const std::string text = trim(line);
            if (text.empty()) {
                continue;
            }
            ++lines;
            if (const auto found = there.find(text); found != there.end() && found->second > 0) {
                --found->second;
                ++kept;
            }
        }
        if (static_cast<double>(kept) < kWrittenOutAgain * static_cast<double>(lines)) {
            return std::nullopt;
        }
    }
    return joined(inside, true);
}

}  // namespace

namespace {

/// A WRITE's contents without READ's line numbers. READ shows a file as
/// "12<tab>line", and a small model writes the numbers into it. They are READ's
/// where the file has just that line at just that number, and so are the ones
/// that count on from there or up to it, which are the lines it changed. And
/// where they come under the line that READ starts with, "notes.txt:", which is
/// no line of the file either: Llama 3.1 8B wrote both over a file it had just
/// changed.
std::string without_reads_numbers(const std::string& content, const std::string& there, std::string_view name) {
    struct Numbered {
        std::size_t line   = 0;
        std::size_t number = 0;
        std::size_t text   = 0;   // where the line's own text starts
        bool        same   = false;
    };
    const std::vector<std::string> old = split_lines(there);
    std::vector<std::string>       lines = split_lines(content);
    std::vector<Numbered>          found;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const std::size_t from = lines[i].find_first_not_of(' ');
        std::size_t       at   = from;
        while (at < lines[i].size() && std::isdigit(static_cast<unsigned char>(lines[i][at])) != 0) {
            ++at;
        }
        if (at >= lines[i].size() || lines[i][at] != '\t' || at == from || at - from > 6) {
            continue;
        }
        Numbered one{i, std::stoul(lines[i].substr(from, at - from)), at + 1, false};
        const std::string text = trim(std::string_view(lines[i]).substr(one.text));
        one.same = !text.empty() && one.number > 0 && one.number <= old.size() && trim(old[one.number - 1]) == text;
        found.push_back(one);
    }
    const bool listed = !found.empty() && found.front().line == 1 && trim(lines.front()) == trim(name) + ":";
    bool       any    = false;
    for (std::size_t from = 0, to = 0; from < found.size(); from = to) {
        bool same = listed && from == 0;
        for (to = from; to < found.size() && found[to].number == found[from].number + (to - from); ++to) {
            same = same || found[to].same;
        }
        for (std::size_t k = from; same && k < to; ++k) {
            lines[found[k].line].erase(0, found[k].text);
            any = true;
        }
    }
    if (listed) {
        lines.erase(lines.begin());
    }
    return any ? joined(lines, !content.empty() && content.back() == '\n') : content;
}

}  // namespace

ToolCall as_meant(const ToolCall& call, const WorkshopSettings& settings) {
    if (call.kind != ToolKind::Write) {
        return call;
    }
    const std::optional<std::filesystem::path> file =
        plausible_path(call.argument) ? resolve_in_root(settings.root, call.argument) : std::nullopt;
    const std::optional<std::string> there = file ? read_file(*file) : std::nullopt;
    ToolCall meant = call;
    if (!opens_a_block(split_lines(call.content), 0)) {
        if (there) {
            meant.content = without_reads_numbers(call.content, *there, call.argument);
        }
        return meant;
    }
    meant.kind = ToolKind::Edit;
    if (!file || (there && !trim(*there).empty())) {
        return meant;
    }
    // Nothing to find those lines in. The file is what they were to become, or
    // the lines themselves when that is all there is.
    std::string error;
    std::string whole;
    for (const EditBlock& block : parse_edit_blocks(call.content, error)) {
        whole += (whole.empty() ? "" : "\n") + (trim(block.replace).empty() ? block.search : block.replace);
    }
    if (trim(whole).empty()) {
        return meant;
    }
    meant.kind    = ToolKind::Write;
    meant.content = std::move(whole);
    return meant;
}

std::optional<std::string> edited_contents(const ToolCall& call, const WorkshopSettings& settings,
                                           std::string& error) {
    if (!plausible_path(call.argument)) {
        error = not_a_path("EDIT", call.argument, "the SEARCH/REPLACE blocks on the lines after it");
        return std::nullopt;
    }
    const std::optional<std::filesystem::path> file = resolve_in_root(settings.root, call.argument);
    if (!file) {
        error = outside(settings.root, call.argument);
        return std::nullopt;
    }
    const std::optional<std::string> before = read_file(*file);
    const std::vector<EditBlock> blocks = parse_edit_blocks(call.content, error);
    if (blocks.empty()) {
        const bool marked = call.content.find("<<<<<") != std::string::npos;
        std::optional<std::string> whole = marked ? std::nullopt : written_out_again(call.content, before);
        if (whole) {
            error.clear();
        }
        return whole;
    }
    std::optional<std::string> after = apply_edit_blocks(before.value_or(""), blocks, error);
    if (!after) {
        error = call.argument + ": " + error;
    }
    return after;
}

namespace {

/// A glob as the body of a regular expression: no anchors, so a brace's
/// alternatives can be made the same way as the whole.
std::string glob_body(std::string_view glob) {
    std::string pattern;
    for (std::size_t i = 0; i < glob.size(); ++i) {
        const char c = glob[i];
        if (c == '*') {
            if (i + 1 < glob.size() && glob[i + 1] == '*') {
                pattern += ".*";
                ++i;
                if (i + 1 < glob.size() && glob[i + 1] == '/') {
                    ++i;   // "**/" also matches no folder at all
                    pattern += "/?";
                }
            } else {
                pattern += "[^/]*";
            }
        } else if (c == '?') {
            pattern += "[^/]";
        } else if (c == '{') {
            // {ts,tsx}: one of them. Braces with no comma are just braces.
            const std::size_t close = glob.find('}', i);
            const std::string_view inner =
                close == std::string_view::npos ? std::string_view() : glob.substr(i + 1, close - i - 1);
            if (inner.find(',') == std::string_view::npos || inner.find('{') != std::string_view::npos) {
                pattern += "\\{";
                continue;
            }
            pattern += "(?:";
            std::size_t from = 0;
            for (std::size_t comma = inner.find(','); ; comma = inner.find(',', from)) {
                pattern += glob_body(inner.substr(from, comma == std::string_view::npos ? std::string_view::npos
                                                                                       : comma - from));
                if (comma == std::string_view::npos) {
                    break;
                }
                pattern += '|';
                from = comma + 1;
            }
            pattern += ')';
            i = close;
        } else if (std::string_view(".+()^$|{}[]\\").find(c) != std::string_view::npos) {
            pattern += '\\';
            pattern += c;
        } else {
            pattern += c;
        }
    }
    return pattern;
}

}  // namespace

Glob::Glob(std::string_view glob) : whole_path_(glob.find('/') != std::string_view::npos) {
    try {
        pattern_ = std::regex("^" + glob_body(glob) + "$", std::regex::icase);
        valid_   = true;
    } catch (const std::regex_error&) {
        valid_ = false;
    }
}

bool Glob::matches(std::string_view path) const {
    if (!valid_) {
        return false;
    }
    // A glob with no slash is about the name, wherever the file is.
    std::string_view subject = path;
    if (!whole_path_) {
        const std::size_t slash = path.rfind('/');
        subject = slash == std::string_view::npos ? path : path.substr(slash + 1);
    }
    return std::regex_match(subject.begin(), subject.end(), pattern_);
}

bool glob_matches(std::string_view glob, std::string_view path) {
    return Glob(glob).matches(path);
}

std::optional<std::filesystem::path> resolve_in_root(const std::filesystem::path& root,
                                                     std::string_view relative) {
    if (root.empty()) {
        return std::nullopt;
    }
    std::error_code ec;
    const std::filesystem::path base = std::filesystem::weakly_canonical(root, ec);
    if (ec) {
        return std::nullopt;
    }

    // Compared component by component rather than as strings: "/home/matt/proj"
    // is a prefix of "/home/matt/project-two" as text and is not a parent of it
    // as a path, and that difference is the whole containment guarantee.
    const auto inside = [&base](const std::filesystem::path& path) {
        auto base_it = base.begin();
        auto path_it = path.begin();
        for (; base_it != base.end(); ++base_it, ++path_it) {
            if (path_it == path.end() || *path_it != *base_it) {
                return false;
            }
        }
        return true;
    };

    std::filesystem::path candidate(relative);
    if (candidate.has_root_directory()) {
        // An absolute path inside the root is fine and is what a model produces
        // after reading its own file listing. One outside is not, and falls out
        // of the containment check below, unless nothing on the disk has that
        // name and it is the project that was meant: see below_project.
        const std::filesystem::path written = candidate;
        candidate = std::filesystem::weakly_canonical(candidate, ec);
        if (ec) {
            return std::nullopt;
        }
        std::error_code missing;
        if (!inside(candidate) && !std::filesystem::exists(candidate, missing) && !written.has_root_name()) {
            bool                  made_up = false;
            std::filesystem::path below   = below_project(base, written, made_up);
            bool meant = made_up || below.empty() || std::filesystem::is_directory(base / *below.begin(), missing);
            if (!std::filesystem::exists(base / below, missing)
                && std::filesystem::is_regular_file(base / below.filename(), missing)) {
                below = below.filename();   // a file it has at its top, with a folder made up round it
                meant = true;
            }
            if (meant) {
                const std::filesystem::path there = std::filesystem::weakly_canonical(base / below, ec);
                if (!ec) {
                    candidate = there;
                }
                ec.clear();
            }
        }
    } else {
        candidate = std::filesystem::weakly_canonical(base / candidate, ec);
    }
    if (ec || !inside(candidate)) {
        return std::nullopt;
    }

    // A link whose target is missing is not resolved by weakly_canonical --
    // there is nothing there to resolve -- so it passed as the path inside the
    // root it is, and a WRITE through it made its target, wherever that was.
    // Followed here instead, a few hops at most, and the last one checked.
    std::filesystem::path end = candidate;
    for (int hops = 0; std::filesystem::is_symlink(std::filesystem::symlink_status(end, ec)); ++hops) {
        if (hops == 8) {
            return std::nullopt;
        }
        const std::filesystem::path target = std::filesystem::read_symlink(end, ec);
        if (ec) {
            return std::nullopt;
        }
        end = std::filesystem::weakly_canonical(target.is_absolute() ? target : end.parent_path() / target, ec);
        if (ec || !inside(end)) {
            return std::nullopt;
        }
    }
    return candidate;
}

std::string clamp_output(std::string_view text, std::size_t limit) {
    if (text.size() <= limit || limit == 0) {
        return std::string(text);
    }
    // Head and tail, because a compiler puts the first error at the top and the
    // summary at the bottom, and the middle of a long log is the part nobody
    // reads.
    const std::size_t half = limit / 2;
    const std::size_t dropped = text.size() - (half * 2);

    std::string out(text.substr(0, half));
    out += "\n\n... (" + std::to_string(dropped) + " bytes not shown) ...\n\n";
    out += std::string(text.substr(text.size() - half));
    return out;
}

namespace {
ToolResult run_tool_as_is(const ToolCall& call, const WorkshopSettings& settings,
                          const SearchSettings& search, const CancelCallback& cancel);
}  // namespace

ToolResult run_tool(const ToolCall& call, const WorkshopSettings& settings,
                    const SearchSettings& search, const CancelCallback& cancel) {
    // Whatever a tool brought in -- a Latin-1 file, a listing of names that
    // are bytes, output cut at the size limit in the middle of a character --
    // leaves here as UTF-8, because it is about to be kept as JSON: in the
    // session, and in what the window is sent.
    ToolResult result = run_tool_as_is(call, settings, search, cancel);
    if (!call.unrun.empty()) {
        result.output += "\n\nOne call per reply: \"" + call.unrun + "\" after it was not run. "
                         "Send it again on its own.";
    }
    result.output  = crucible::detail::scrub_utf8(result.output);
    result.summary = crucible::detail::scrub_utf8(result.summary);
    result.detail  = crucible::detail::scrub_utf8(result.detail);
    for (std::string& path : result.changed) {
        path = crucible::detail::scrub_utf8(path);
    }
    return result;
}

namespace {

ToolResult run_tool_as_is(const ToolCall& call, const WorkshopSettings& settings,
                          const SearchSettings& search, const CancelCallback& cancel) {
    if (!settings.enabled) {
        return failure("the workshop is switched off");
    }
    switch (call.kind) {
        case ToolKind::List:   return do_list(call, settings);
        case ToolKind::Read:   return do_read(call, settings);
        case ToolKind::Write: {
            const ToolCall meant = as_meant(call, settings);
            return meant.kind == ToolKind::Edit ? do_edit(meant, settings) : do_write(meant, settings);
        }
        case ToolKind::Edit:   return do_edit(call, settings);
        case ToolKind::Find:   return do_find(call, settings);
        case ToolKind::Render: return do_render(call, settings);
        case ToolKind::Mcp:    return do_mcp(call, settings);
        case ToolKind::Run:    return do_run(call, settings, cancel);
        case ToolKind::Search: return do_search(call, search);
        case ToolKind::Fetch:  return do_fetch(call, settings);
        case ToolKind::Git:    return do_git(call, settings, false, cancel);
        case ToolKind::Gh:     return do_git(call, settings, true, cancel);
        case ToolKind::Python: return do_python(call, settings, cancel);
        case ToolKind::Start:
        case ToolKind::Stop:
        case ToolKind::Logs:   return do_processes(call, settings);
        case ToolKind::Screenshot:
        case ToolKind::Click:
        case ToolKind::Move:
        case ToolKind::Type:
        case ToolKind::Key:
        case ToolKind::Scroll: return do_computer(call, settings);
        case ToolKind::Note: {
            ToolResult result;
            result.ok      = true;
            result.summary = call.argument;
            result.output  = "noted";
            return result;
        }
        case ToolKind::Ask:
        case ToolKind::Done:
        case ToolKind::Handoff:
        case ToolKind::None:
            break;
    }
    // Ask, Done and Handoff are answers to the loop rather than actions, and
    // are never run.
    return failure("nothing to do");
}

}  // namespace

std::string workshop_instructions(const WorkshopSettings& settings) {
    if (!settings.enabled) {
        return {};
    }
    std::string text =
        "\n\nYou can act on the project, not only describe it. To do so, write ONE "
        "of these on a line of its own and then stop -- you will be given the result "
        "and can continue:\n"
        "LIST: <directory>          what is in it (\".\" is the project root)\n"
        "READ: <file>               its contents, with line numbers (READ: <file> 120-180 for "
        "those lines); a PDF or Office file as its text; a picture as itself\n"
        "FIND: <text> [in <files>]  the lines of the project's files that have it: "
        "FIND: color in *.css\n"
        "WRITE: <path>              then the file's whole new contents in a ``` block\n"
        "EDIT: <file>               change part of a file, with SEARCH/REPLACE blocks (below)\n"
        "RENDER: <page> to <file>   draw an HTML page or an SVG into a .pdf, or a .png "
        "(add: at 1280x800)\n";
    if (settings.allow_run) {
        text += "RUN: <command>             run it in the project root and see the output; "
                "RUN bash: or RUN powershell: picks the shell\n"
                "PYTHON:                    then Python code in a ``` block, run in the project root\n"
                "GIT: <arguments>           git, in the project: GIT: status, GIT: log --oneline -5, "
                "GIT: commit -am \"message\"\n";
        if (git::gh_available()) {
            text += "GH: <arguments>            GitHub's command line: GH: pr list, GH: repo create, "
                    "GH: release create v1.0\n";
        }
        if (settings.processes != nullptr) {
            text += "START: <command>           run it and leave it running (a server), named p1, p2...\n"
                    "LOGS: <name>               what it has printed so far; LOGS: alone lists them\n"
                    "STOP: <name>               stop it\n";
        }
    }
    if (settings.web) {
        text += "SEARCH: <query>            search the web; the results come back to you\n"
                "FETCH: <url>               read a web page as text\n";
    }
    if (settings.computer_control) {
        text += settings.sees_pictures ? "SCREENSHOT:                a picture of the screen\n"
                                       : "SCREENSHOT:                a picture of the screen, with its text read off it\n";
        text += "CLICK: <x> <y>             click a pixel of the last screenshot; add right, middle or double\n"
                "MOVE: <x> <y>              move the mouse\n"
                "TYPE: <text>               type it into whatever has the focus\n"
                "KEY: <keys>                press enter, tab, escape, ctrl+c, cmd+s, alt+f4...\n"
                "SCROLL: up|down <notches>  scroll at the mouse\n";
    }
    if (settings.mcp != nullptr) {
        const std::vector<mcp::Tool> offered = settings.mcp->tools();
        if (!offered.empty()) {
            text += "TOOL: <server>/<tool>      a tool another program offers, then its arguments "
                    "as JSON in a ``` block. These:\n";
            std::size_t shown = 0;
            for (const mcp::Tool& tool : offered) {
                if (++shown > 40) {
                    text += "                           (and " + std::to_string(offered.size() - 40) + " more)\n";
                    break;
                }
                text += "                           " + mcp::detail::describe(tool) + "\n";
            }
        }
    }
    text += "NOTE: <what you are doing>  recorded in the log, no other effect\n"
            "HANDOFF: <the next step>   the next step needs another kind of expertise --\n"
            "                           say what it is, in one line, and an expert for it\n"
            "                           takes over from here\n";
    text +=
        "\nThe colon is required. One call per reply, on its own line, and nothing "
        "after it. Paths are relative to the project root and cannot leave it.\n";
    // Said when it is so, because a model told it may look at a project looks
    // -- and a new chat's folder has nothing in it. Listing it is a round
    // spent learning nothing, and an empty listing drawn in the transcript
    // reads as the interface showing a blank box.
    {
        std::error_code ec;
        if (std::filesystem::is_directory(settings.root, ec)
            && std::filesystem::directory_iterator(settings.root, ec)
                   == std::filesystem::directory_iterator()
            && !ec) {
            text += "\nThe project folder is empty: there is nothing in it to list, read or "
                    "run yet. Answer from what you know, and make a file only when what "
                    "was asked for is something to be made.\n";
        }
    }
    // Said plainly, because the alternative failure is the visible one: an
    // expert that has finished the work and then writes "DONE: fixed it",
    // leaving the person who asked with a status line instead of an answer.
    text +=
        "\nKeep going, one action a reply, until what was asked is done. When it is,"
        " write the answer for the person who asked -- no verb, no status line. If"
        " you need something from them, just ask it in the reply.\n";
    // A worked example, because the rules alone are not enough. Told only the
    // shape, models write `WRITE path "a description of the change"` and expect
    // that to be applied -- which would put the description into the file in
    // place of the code. A small one put the description where the path goes,
    // so the line is said to hold the path alone.
    text +=
        "\nWRITE makes a file, or replaces one whole. Its line holds the file's path and "
        "nothing else, never a sentence about the change, and the new contents go in a "
        "fenced block on the following lines. Like this:\n"
        "\nWRITE: src/calc.py\n"
        "```\n"
        "def add(a, b):\n"
        "    return a + b\n"
        "```\n"
        "\nTo change part of a file that exists, use EDIT: copy the lines as they are "
        "now, then what they become. Like this:\n"
        "\nEDIT: style.css\n"
        "<<<<<<< SEARCH\n"
        "  color: red;\n"
        "=======\n"
        "  color: blue;\n"
        ">>>>>>> REPLACE\n"
        "\nThe SEARCH lines must be in the file exactly once; READ it first. Several "
        "blocks may follow one EDIT line.\n"
        // gpt-oss was trained with an apply_patch tool and reaches for it as a
        // command, in a here-document RUN cannot carry: its build failed with
        // nothing changed, re-reading the page it could not edit.
        "\nFiles change through WRITE and EDIT only. There is no apply_patch here, and "
        "RUN takes one line, so a here-document never reaches the shell.\n";
    if (settings.computer_control) {
        text += "\nTo use the screen: SCREENSHOT: first, find what you want in the picture, "
                "then CLICK: its pixel, then SCREENSHOT: again to see the result. One "
                "action at a time.\n";
    }
    return text;
}

}  // namespace crucible::tools
