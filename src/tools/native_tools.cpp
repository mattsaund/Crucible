// SPDX-License-Identifier: MIT
//
// See native_tools.hpp.
#include "crucible/tools/native_tools.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <system_error>
#include <utility>
#include <vector>

#include "crucible/llm/bare_calls.hpp"
#include "crucible/tools/git.hpp"
#include "crucible/tools/mcp.hpp"

namespace crucible::tools {
namespace {

using json = nlohmann::json;
using ordered = nlohmann::ordered_json;

struct Field {
    const char* name;
    const char* type;
    const char* about;
    bool        required = true;
};

ordered tool(const char* name, const char* about, std::initializer_list<Field> fields) {
    ordered properties = ordered::object();
    ordered required   = ordered::array();
    for (const Field& field : fields) {
        properties[field.name] = ordered{{"type", field.type}, {"description", field.about}};
        if (field.required) {
            required.push_back(field.name);
        }
    }
    return ordered{{"type", "function"},
                   {"function",
                    {{"name", name},
                     {"description", about},
                     {"parameters", {{"type", "object"}, {"properties", properties}, {"required", required}}}}}};
}

/// The first of `names` the call has, as text. Models trained on other
/// people's tools reach for their names for the same thing: file_path for
/// path, old_string for search.
std::optional<std::string> text_of(const json& arguments, std::initializer_list<const char*> names) {
    for (const char* const name : names) {
        const auto found = arguments.find(name);
        if (found == arguments.end() || found->is_null()) {
            continue;
        }
        return found->is_string() ? found->get<std::string>() : found->dump();
    }
    return std::nullopt;
}

std::string path_of(const json& arguments) {
    return text_of(arguments, {"path", "file_path", "filepath", "file", "filename", "directory", "dir"}).value_or("");
}

/// A whole number the call has, written as one or as a string of one.
std::optional<long> number_of(const json& arguments, std::initializer_list<const char*> names) {
    const std::optional<std::string> text = text_of(arguments, names);
    if (!text || text->empty()) {
        return std::nullopt;
    }
    char*      end   = nullptr;
    const long value = std::strtol(text->c_str(), &end, 10);
    return end != text->c_str() ? std::optional<long>(value) : std::nullopt;
}

/// `text`, an object of JSON, with the quotes escaped that a model left as they
/// are in its last string: {"code": "print("Hello")"}. Empty where what is in
/// that string may be another argument, and there are two ways to read it.
std::string with_quotes_escaped(std::string_view text) {
    constexpr std::size_t kNone = std::string_view::npos;
    const auto next = [text](std::size_t at) { return std::min(text.find_first_not_of(" \t\r\n", at), text.size()); };
    const auto is   = [text](std::size_t at, char c) { return at < text.size() && text[at] == c; };
    // Where the value starts of the key at `at`, or kNone when there is none.
    const auto value_of = [&](std::size_t at) {
        std::size_t end = at + 1;
        while (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) != 0 || text[end] == '_')) {
            ++end;
        }
        return is(at, '"') && end > at + 1 && is(end, '"') && is(next(end + 1), ':') ? next(next(end + 1) + 1) : kNone;
    };
    std::string out;
    std::size_t done = 0;   // how much of the text is in `out`
    for (std::size_t at = is(next(0), '{') ? value_of(next(next(0) + 1)) : kNone; at != kNone;) {
        if (!is(at, '"')) {
            const std::size_t end = text.find_first_of(",[{", at);   // a number, or true
            at = is(end, ',') ? value_of(next(end + 1)) : kNone;
            continue;
        }
        const std::size_t before = done;
        for (++at; at < text.size(); ++at) {
            if (text[at] == '\\') {
                ++at;
            } else if (text[at] == '"') {
                const std::size_t after = next(at + 1);
                if (is(after, '}') && next(after + 1) == text.size()) {
                    return out + std::string(text.substr(done));
                }
                if (const std::size_t value = is(after, ',') ? value_of(next(after + 1)) : kNone; value != kNone) {
                    if (done != before) {
                        return {};
                    }
                    at = value;
                    break;
                }
                out.append(text.substr(done, at - done)).append("\\\"");
                done = at + 1;
            }
        }
        if (at >= text.size()) {
            break;
        }
    }
    return {};
}

}  // namespace

ordered native_tools(const WorkshopSettings& settings, bool search) {
    ordered list = ordered::array();
    if (!settings.enabled) {
        return list;
    }
    list.push_back(tool("list_files", "List what is in a folder of the project.",
                        {{"path", "string", "The folder, relative to the project root. \".\" is the root."}}));
    list.push_back(tool("read_file",
                        "Read a file of the project, with line numbers. A PDF or Office file comes back as its "
                        "text, and a picture as itself.",
                        {{"path", "string", "The file, relative to the project root."},
                         {"start_line", "integer", "The first line to read, for a long file.", false},
                         {"end_line", "integer", "The last line to read.", false}}));
    list.push_back(tool("find_in_files", "Find the lines of the project's files that have some text.",
                        {{"text", "string", "The text to find."},
                         {"files", "string", "Which files to look in, as a pattern like *.css.", false}}));
    list.push_back(tool("write_file",
                        "Create a file, or replace a whole file, with exactly these contents. This is how a file "
                        "gets made: showing its contents in a reply writes nothing.",
                        {{"path", "string", "The file, relative to the project root."},
                         {"content", "string", "The complete contents of the file."}}));
    list.push_back(tool("edit_file",
                        "Change part of a file that exists: replace text that is in it. Read the file first and "
                        "copy the text as it is.",
                        {{"path", "string", "The file, relative to the project root."},
                         {"search", "string", "The exact text to replace, with enough lines to be unique."},
                         {"replace", "string", "What it becomes."},
                         {"at_line", "integer", "For text the file has more than once, the line of the one to "
                                                "change.", false}}));
    list.push_back(tool("render_page",
                        "Draw an HTML page or an SVG of the project into a PNG or PDF, to see how it looks.",
                        {{"page", "string", "The page, relative to the project root."},
                         {"output", "string", "The .png or .pdf to write, relative to the project root."},
                         {"size", "string", "The window size for a PNG, like 1280x800.", false}}));
    if (settings.allow_run) {
        list.push_back(tool("run_command", "Run a shell command in the project root and see what it prints.",
                            {{"command", "string", "The command, on one line."},
                             {"shell", "string", "The shell to use, like bash or powershell.", false}}));
        list.push_back(tool("run_python", "Run Python code in the project root and see what it prints.",
                            {{"code", "string", "The code."}}));
        list.push_back(tool("git", "Run git in the project.",
                            {{"arguments", "string", "What follows `git`, like: status, or log --oneline -5."}}));
        if (git::gh_available()) {
            list.push_back(tool("github", "Run GitHub's command line in the project.",
                                {{"arguments", "string", "What follows `gh`, like: pr list."}}));
        }
        if (settings.processes != nullptr) {
            list.push_back(tool("start_process",
                                "Run a command and leave it running, like a server. It is named p1, p2 and so on.",
                                {{"command", "string", "The command."}}));
            list.push_back(tool("process_logs", "See what a started process has printed, or list them.",
                                {{"name", "string", "Its name, like p1. Leave it out to list them.", false}}));
            list.push_back(tool("stop_process", "Stop a started process.",
                                {{"name", "string", "Its name, like p1."}}));
        }
    }
    if (settings.web) {
        list.push_back(tool("fetch_url", "Read a web page as text.", {{"url", "string", "The address."}}));
    }
    if (search || settings.web) {
        list.push_back(tool("web_search",
                            "Search the web for what is current or what you are not sure of: the weather, the news, "
                            "a score, a price, the newest version of something. The results come back to you.",
                            {{"query", "string", "What to search for."}}));
    }
    if (settings.computer_control) {
        list.push_back(tool("screenshot", "Take a picture of the screen.", {}));
        list.push_back(tool("click", "Click a pixel of the last screenshot.",
                            {{"x", "integer", "Across."},
                             {"y", "integer", "Down."},
                             {"button", "string", "right or middle, for those.", false},
                             {"double", "boolean", "A double click.", false}}));
        list.push_back(tool("move_mouse", "Move the mouse.", {{"x", "integer", "Across."}, {"y", "integer", "Down."}}));
        list.push_back(tool("type_text", "Type into whatever has the focus.", {{"text", "string", "The text."}}));
        list.push_back(tool("press_key", "Press a key or a combination.",
                            {{"keys", "string", "Like enter, tab, escape or ctrl+c."}}));
        list.push_back(tool("scroll", "Scroll at the mouse.",
                            {{"direction", "string", "up, down, left or right."},
                             {"notches", "integer", "How far.", false}}));
    }
    if (settings.mcp != nullptr) {
        const std::vector<mcp::Tool> offered = settings.mcp->tools();
        if (!offered.empty()) {
            std::string about = "Use a tool another program offers. These:";
            std::size_t shown = 0;
            for (const mcp::Tool& one : offered) {
                if (++shown > 40) {
                    about += "\n(and " + std::to_string(offered.size() - 40) + " more)";
                    break;
                }
                about += "\n" + mcp::detail::describe(one);
            }
            ordered entry = tool("use_tool", about.c_str(),
                                 {{"tool", "string", "The server and the tool, like github/create_issue."},
                                  {"arguments", "object", "Its arguments.", false}});
            list.push_back(std::move(entry));
        }
    }
    list.push_back(tool(kHandOffTool.data(),
                        "Pass the next step to an expert with the right expertise, who takes over from here. Only "
                        "when the next step needs a different kind of expertise.",
                        {{"next_step", "string", "The next step, in one line."}}));
    return list;
}

std::string native_instructions(const WorkshopSettings& settings) {
    if (!settings.enabled) {
        return {};
    }
    const bool beyond = settings.web || settings.computer_control
                        || (settings.mcp != nullptr && !settings.mcp->tools().empty());
    std::string text =
        "\n\nYou are working in the person's project, and you can act on it with your tools: look through its "
        "files, read them, write and edit them"
        + std::string(settings.allow_run ? ", and run things" : "")
        + ". Paths are relative to the project root and cannot leave it.\n"
          "\nWhen you are asked to make or change something, do it with the tools, one step at a time, until all "
          "of what was asked is done. A file changes only through write_file or edit_file: showing its contents "
          "in your reply writes nothing. Read a file before you edit it. Check your work when you can.\n"
          "\nWhen it is all done, or when you were only asked a question, answer the person in plain words. "
        // A small model takes its tools for all it may talk about. Not said
        // to one that can look beyond the project: it would not look.
        + (settings.web ? "What is not about the project, a fact or a greeting, you answer too, from what you know, "
                          "or from what web_search finds when it may have changed since you learned it. "
           : beyond     ? ""
                        : "What is not about the project, a fact or a greeting, you answer from what you know, with "
                          "no tool. ")
        + "If you need something from them, just ask.\n";
    std::error_code ec;
    if (std::filesystem::is_directory(settings.root, ec)
        && std::filesystem::directory_iterator(settings.root, ec) == std::filesystem::directory_iterator() && !ec) {
        text += "\nThe project folder is empty: there is nothing in it to list, read or run yet. Make a file only "
                "when what was asked for is something to be made.\n";
    }
    return text;
}

std::optional<ToolCall> call_from_native(std::string_view name, std::string_view arguments, std::string& why) {
    json given = json::object();
    if (!arguments.empty()) {
        given = json::parse(arguments, nullptr, false);
        if (given.is_discarded()) {
            given = json::parse(with_quotes_escaped(arguments), nullptr, false);
        }
        if (given.is_discarded() || !given.is_object()) {
            why = "the arguments of " + std::string(name) + " were not a JSON object";
            return std::nullopt;
        }
    }
    const auto needs = [&](const char* what) {
        why = std::string(name) + " needs " + what;
        return std::nullopt;
    };

    ToolCall call;
    if (name == "list_files") {
        call.kind     = ToolKind::List;
        call.argument = path_of(given);
        if (call.argument.empty()) {
            call.argument = ".";
        }
    } else if (name == "read_file") {
        call.kind     = ToolKind::Read;
        call.argument = path_of(given);
        if (call.argument.empty()) {
            return needs("a path");
        }
        const std::optional<long> first = number_of(given, {"start_line", "start", "offset", "from"});
        const std::optional<long> last  = number_of(given, {"end_line", "end", "to"});
        if (first || last) {
            const long from = std::max(1L, first.value_or(1));
            call.argument += " " + std::to_string(from) + "-" + std::to_string(std::max(from, last.value_or(from + 399)));
        }
    } else if (name == "find_in_files") {
        call.kind     = ToolKind::Find;
        call.argument = text_of(given, {"text", "query", "pattern", "search"}).value_or("");
        if (call.argument.empty()) {
            return needs("the text to find");
        }
        if (const std::optional<std::string> files = text_of(given, {"files", "glob", "include", "path"});
            files && !files->empty() && *files != ".") {
            call.argument += " in " + *files;
        }
    } else if (name == "write_file") {
        call.kind     = ToolKind::Write;
        call.argument = path_of(given);
        const std::optional<std::string> content = text_of(given, {"content", "contents", "text", "body", "data"});
        if (call.argument.empty()) {
            return needs("a path");
        }
        if (!content) {
            return needs("the contents of the file");
        }
        call.content = *content;
    } else if (name == "edit_file") {
        call.kind     = ToolKind::Edit;
        call.argument = path_of(given);
        const std::optional<std::string> search =
            text_of(given, {"search", "old_string", "old_text", "old_str", "find"});
        const std::optional<std::string> replace =
            text_of(given, {"replace", "new_string", "new_text", "new_str", "replacement"});
        if (call.argument.empty()) {
            return needs("a path");
        }
        if (!search || search->empty()) {
            return needs("the text to replace");
        }
        if (!replace) {
            return needs("what it becomes");
        }
        const std::optional<long> line = number_of(given, {"at_line", "line", "line_number"});
        call.content = "<<<<<<< SEARCH" + (line && *line > 0 ? " line " + std::to_string(*line) : std::string())
                     + "\n" + *search + "\n=======\n" + *replace + "\n>>>>>>> REPLACE\n";
    } else if (name == "render_page") {
        call.kind = ToolKind::Render;
        const std::string page   = text_of(given, {"page", "path", "file", "input"}).value_or("");
        const std::string output = text_of(given, {"output", "out", "to", "output_path"}).value_or("");
        if (page.empty() || output.empty()) {
            return needs("a page and an output file");
        }
        call.argument = page + " to " + output;
        if (const std::optional<std::string> size = text_of(given, {"size"}); size && !size->empty()) {
            call.argument += " at " + *size;
        }
    } else if (name == "run_command") {
        call.kind     = ToolKind::Run;
        call.argument = text_of(given, {"command", "cmd", "script"}).value_or("");
        if (call.argument.empty()) {
            return needs("a command");
        }
        call.shell = text_of(given, {"shell"}).value_or("");
    } else if (name == "run_python") {
        call.kind    = ToolKind::Python;
        call.content = text_of(given, {"code", "script", "source"}).value_or("");
        if (call.content.empty()) {
            return needs("the code");
        }
    } else if (name == "git" || name == "github") {
        call.kind     = name == "git" ? ToolKind::Git : ToolKind::Gh;
        call.argument = text_of(given, {"arguments", "args", "command"}).value_or("");
        if (call.argument.empty()) {
            return needs("its arguments");
        }
    } else if (name == "start_process") {
        call.kind     = ToolKind::Start;
        call.argument = text_of(given, {"command", "cmd"}).value_or("");
        if (call.argument.empty()) {
            return needs("a command");
        }
    } else if (name == "process_logs") {
        call.kind     = ToolKind::Logs;
        call.argument = text_of(given, {"name"}).value_or("");
    } else if (name == "stop_process") {
        call.kind     = ToolKind::Stop;
        call.argument = text_of(given, {"name"}).value_or("");
        if (call.argument.empty()) {
            return needs("the process's name");
        }
    } else if (name == "fetch_url") {
        call.kind     = ToolKind::Fetch;
        call.argument = text_of(given, {"url", "address"}).value_or("");
        if (call.argument.empty()) {
            return needs("an address");
        }
    } else if (name == "web_search") {
        call.kind     = ToolKind::Search;
        call.argument = text_of(given, {"query", "q", "text"}).value_or("");
        if (call.argument.empty()) {
            return needs("a query");
        }
    } else if (name == "screenshot") {
        call.kind = ToolKind::Screenshot;
    } else if (name == "click" || name == "move_mouse") {
        const std::optional<long> x = number_of(given, {"x"});
        const std::optional<long> y = number_of(given, {"y"});
        if (!x || !y) {
            return needs("x and y");
        }
        call.kind     = name == "click" ? ToolKind::Click : ToolKind::Move;
        call.argument = std::to_string(*x) + " " + std::to_string(*y);
        if (name == "click") {
            if (const std::optional<std::string> button = text_of(given, {"button"});
                button && (*button == "right" || *button == "middle")) {
                call.argument += " " + *button;
            }
            if (given.value("double", false)) {
                call.argument += " double";
            }
        }
    } else if (name == "type_text") {
        call.kind    = ToolKind::Type;
        call.content = text_of(given, {"text", "content"}).value_or("");
        if (call.content.empty()) {
            return needs("the text");
        }
    } else if (name == "press_key") {
        call.kind     = ToolKind::Key;
        call.argument = text_of(given, {"keys", "key"}).value_or("");
        if (call.argument.empty()) {
            return needs("the keys");
        }
    } else if (name == "scroll") {
        call.kind     = ToolKind::Scroll;
        call.argument = text_of(given, {"direction"}).value_or("");
        if (call.argument.empty()) {
            return needs("a direction");
        }
        if (const std::optional<long> notches = number_of(given, {"notches", "amount"})) {
            call.argument += " " + std::to_string(*notches);
        }
    } else if (name == "use_tool") {
        call.kind     = ToolKind::Mcp;
        call.argument = text_of(given, {"tool", "name"}).value_or("");
        if (call.argument.empty()) {
            return needs("the server and the tool");
        }
        if (const auto inner = given.find("arguments"); inner != given.end()) {
            call.content = inner->is_string() ? inner->get<std::string>() : inner->dump();
        }
    } else if (name == kHandOffTool) {
        call.kind     = ToolKind::Handoff;
        call.argument = text_of(given, {"next_step", "step", "task"}).value_or("");
        if (call.argument.empty()) {
            return needs("the next step");
        }
    } else {
        why = "there is no tool called " + std::string(name);
        return std::nullopt;
    }
    return call;
}

namespace {

std::string_view trimmed(std::string_view text) {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!text.empty() && space(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && space(text.back())) {
        text.remove_suffix(1);
    }
    return text;
}

/// A value between tags, without the one line break a template puts on each
/// side of it. Any others are the value's.
std::string_view unwrapped(std::string_view value) {
    if (!value.empty() && value.front() == '\n') {
        value.remove_prefix(1);
    }
    if (!value.empty() && value.back() == '\n') {
        value.remove_suffix(1);
    }
    return value;
}

/// `<open>key</close>value` pairs and the like: every `start ... end` in `text`.
std::vector<std::string_view> between(std::string_view text, std::string_view start, std::string_view end) {
    std::vector<std::string_view> found;
    for (std::size_t at = text.find(start); at != std::string_view::npos; at = text.find(start, at)) {
        at += start.size();
        const std::size_t stop = text.find(end, at);
        if (stop == std::string_view::npos) {
            break;
        }
        found.push_back(text.substr(at, stop - at));
        at = stop + end.size();
    }
    return found;
}

constexpr std::string_view kBlockOpen  = "<tool_call>";
constexpr std::string_view kBlockClose = "</tool_call>";

/// The tags inside a call and after it. A model that starts one of its own
/// calls and writes something else in it closes it with whichever of these
/// comes to mind, once or twice or not at all.
constexpr std::string_view kCallTags[] = {kBlockClose,    "<|tool_call_end|>", "<arg_key>",    "</arg_key>",
                                          "<arg_value>",  "</arg_value>",      "</parameter>", "</function>"};

/// How long the tag `text` starts with is, or ends with, and 0 for none.
std::size_t tag_at_start(std::string_view text) {
    for (const std::string_view tag : kCallTags) {
        if (text.substr(0, tag.size()) == tag) {
            return tag.size();
        }
    }
    return 0;
}

std::size_t tag_at_end(std::string_view text) {
    for (const std::string_view tag : kCallTags) {
        if (text.size() >= tag.size() && text.substr(text.size() - tag.size()) == tag) {
            return tag.size();
        }
    }
    return 0;
}

/// How long the tag that closes a call at the end of `text` is. A "</function>"
/// is not one where the text opens a function as well: a file of XML may.
std::size_t closing_tag(std::string_view text) {
    const std::size_t      size = tag_at_end(text);
    const std::string_view tag  = text.substr(text.size() - size);
    const char* const opens = tag == "</function>" ? "<function" : tag == "</parameter>" ? "<parameter" : nullptr;
    return opens != nullptr && text.find(opens) != std::string_view::npos ? 0 : size;
}

/// `text` without the tags that close a call at its end, and the space round it.
std::string_view without_closing_tags(std::string_view text) {
    text = trimmed(text);
    while (const std::size_t tag = closing_tag(text)) {
        text.remove_suffix(tag);
        text = trimmed(text);
    }
    return text;
}

/// The function that does what a verb of the workshop's own does, for a model
/// that writes one where its format has the other's name. Any other name is
/// left as it is.
std::string function_named(std::string_view name) {
    static constexpr std::pair<std::string_view, const char*> kFunctions[] = {
        {"LIST", "list_files"},   {"READ", "read_file"},      {"WRITE", "write_file"},
        {"EDIT", "edit_file"},    {"FIND", "find_in_files"},  {"RENDER", "render_page"},
        {"TOOL", "use_tool"},     {"RUN", "run_command"},     {"SEARCH", "web_search"},
        {"HANDOFF", "hand_off"},  {"FETCH", "fetch_url"},     {"GIT", "git"},
        {"GH", "github"},         {"PYTHON", "run_python"},   {"START", "start_process"},
        {"STOP", "stop_process"}, {"LOGS", "process_logs"},   {"SCREENSHOT", "screenshot"},
        {"CLICK", "click"},       {"MOVE", "move_mouse"},     {"TYPE", "type_text"},
        {"KEY", "press_key"},     {"SCROLL", "scroll"},
    };
    if (!name.empty() && name.back() == ':') {
        name = trimmed(name.substr(0, name.size() - 1));
    }
    for (const auto& [verb, function] : kFunctions) {
        if (name == verb) {
            return function;
        }
    }
    return std::string(name);
}

constexpr std::string_view kFunctionOpen   = "<function=";
constexpr std::string_view kFunctionClose  = "</function>";
constexpr std::string_view kParameterOpen  = "<parameter=";
constexpr std::string_view kParameterClose = "</parameter>";

/// Past the tag that closes the function `at` is in, and past what its
/// arguments hold, which may have such a tag in it. npos when none does.
std::size_t function_end(std::string_view text, std::size_t at) {
    for (;;) {
        const std::size_t close    = text.find(kFunctionClose, at);
        const std::size_t argument = text.find(kParameterOpen, at);
        if (argument == std::string_view::npos || close < argument) {
            return close == std::string_view::npos ? close : close + kFunctionClose.size();
        }
        at = text.find(kParameterClose, argument);
        if (at == std::string_view::npos) {
            return at;
        }
    }
}

/// Past the object `text` starts with, or npos when it has no end.
std::size_t object_end(std::string_view text) {
    int  depth  = 0;
    bool quoted = false;
    for (std::size_t at = 0; at < text.size(); ++at) {
        const char c = text[at];
        if (quoted) {
            at += c == '\\' ? 1 : 0;
            quoted = c != '"';
        } else if (c == '"') {
            quoted = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}' && --depth == 0) {
            return at + 1;
        }
    }
    return std::string_view::npos;
}

/// The call an object of JSON is: {"name": "read_file", "arguments": {...}},
/// which Llama 3 has "parameters" in.
std::optional<ToolCall> call_in_object(std::string_view text) {
    std::string why;
    if (const BareCall call = bare_call(text); !call.name.empty()) {
        const std::string_view arguments = text.substr(call.arguments);
        return call_from_native(function_named(call.name), arguments.substr(0, object_end(arguments)), why);
    }
    // The other way round, or with no arguments.
    const json given = json::parse(text, nullptr, false);
    if (!given.is_object() || !given.contains("name")) {
        return std::nullopt;
    }
    const json arguments = given.value("arguments", json::object());
    return call_from_native(function_named(given["name"].is_string() ? given["name"].get<std::string>() : std::string()),
                            arguments.is_string() ? arguments.get<std::string>() : arguments.dump(), why);
}

/// The call inside a <tool_call> block, as a name and arguments.
std::optional<ToolCall> call_in_block(std::string_view body) {
    body = trimmed(body);
    std::string why;
    // Hermes: {"name": "read_file", "arguments": {...}}
    if (!body.empty() && body.front() == '{') {
        return call_in_object(body);
    }
    // Qwen: <function=read_file><parameter=path>app.js</parameter></function>
    if (const std::size_t named = body.find(kFunctionOpen); named != std::string_view::npos) {
        body = body.substr(0, function_end(body, named));   // another one after it has arguments of its own
        const std::size_t close = body.find('>', named);
        if (close == std::string_view::npos) {
            return std::nullopt;
        }
        const std::size_t      from = named + kFunctionOpen.size();
        const std::string_view name = body.substr(from, close - from);
        json                   arguments = json::object();
        for (std::size_t at = body.find(kParameterOpen, close); at != std::string_view::npos;
             at = body.find(kParameterOpen, at)) {
            const std::size_t key     = at + kParameterOpen.size();
            const std::size_t key_end = body.find('>', at);
            const std::size_t end     = key_end == std::string_view::npos ? key_end : body.find(kParameterClose, key_end);
            if (end == std::string_view::npos) {
                return std::nullopt;
            }
            arguments[std::string(body.substr(key, key_end - key))] =
                std::string(unwrapped(body.substr(key_end + 1, end - key_end - 1)));
            at = end;
        }
        return call_from_native(function_named(name), arguments.dump(), why);
    }
    // flint: read_file<arg_key>path</arg_key><arg_value>app.js</arg_value>
    const std::size_t first = body.find("<arg_key>");
    const std::string_view name = trimmed(body.substr(0, first));
    json arguments = json::object();
    if (first != std::string_view::npos) {
        const std::vector<std::string_view> keys   = between(body, "<arg_key>", "</arg_key>");
        const std::vector<std::string_view> values = between(body, "<arg_value>", "</arg_value>");
        if (keys.empty() || keys.size() != values.size()) {
            return std::nullopt;
        }
        for (std::size_t i = 0; i < keys.size(); ++i) {
            arguments[std::string(trimmed(keys[i]))] = std::string(values[i]);
        }
    }
    return call_from_native(function_named(name), arguments.dump(), why);
}

/// Whether what a verb is followed by names something or is a command, which a
/// closing tag of any kind is no part of. The others take words.
bool names_something(ToolKind kind) {
    switch (kind) {
        case ToolKind::List:
        case ToolKind::Read:
        case ToolKind::Write:
        case ToolKind::Edit:
        case ToolKind::Render:
        case ToolKind::Run:
        case ToolKind::Fetch:
        case ToolKind::Git:
        case ToolKind::Gh:
        case ToolKind::Start:
        case ToolKind::Stop:
        case ToolKind::Logs:
            return true;
        default:
            return false;
    }
}

/// Where a tag of the model's own making starts that ends `line` and closes
/// nothing on it, `READ: index.html</READ>`, or the end of the line.
std::size_t stray_tag(std::string_view line) {
    const std::size_t tag = line.rfind("</");
    if (tag == std::string_view::npos || line.find_first_of(" \t\"'/<>", tag + 2) != line.size() - 1 || line.back() != '>'
        || line.find("<" + std::string(line.substr(tag + 2, line.size() - tag - 3))) != std::string_view::npos) {
        return line.size();
    }
    return tag;
}

/// `text` past the tags it starts with, and the name of an argument between
/// two of them: `<arg_key>content</arg_key><arg_value>`.
std::string_view past_tags(std::string_view text) {
    std::string_view next = trimmed(text);
    while (const std::size_t tag = tag_at_start(next)) {
        const std::size_t named = next.substr(0, tag) == "<arg_key>" ? next.find("</arg_key>") : std::string_view::npos;
        next = text = trimmed(next.substr(named == std::string_view::npos ? tag : named));
    }
    return text;
}

/// The call in a block that holds a line of the workshop's rather than a
/// function and its arguments: `<tool_call>READ: index.html</arg_value>`, as
/// flint wrote every call of a build whose turns all ended with nothing done.
/// What goes with the line is on the lines after it, as it is without the
/// tags. Nothing unless the block opens with one.
std::optional<ToolCall> line_in_block(std::string_view body) {
    body = without_closing_tags(body);
    const std::size_t             end   = std::min(body.find('\n'), body.size());
    const std::string_view        line  = without_closing_tags(body.substr(0, end));
    const std::optional<ToolCall> opens = parse_tool_call(line, {});
    if (!opens) {
        return std::nullopt;
    }
    const std::size_t colon = line.find(':');
    const std::string verb(line.substr(0, colon == std::string_view::npos ? 0 : colon + 1));
    std::string_view  named = past_tags(line.substr(verb.size()));
    std::string       with(body.substr(std::min(end + 1, body.size())));
    // A tag after a name is where its line ends, and what follows it goes
    // with the call: `WRITE: a.html</arg_key><arg_value><p>`. A command may
    // have one in it, and is kept as written.
    const bool verbatim = opens->kind == ToolKind::Run || opens->kind == ToolKind::Git || opens->kind == ToolKind::Gh
                       || opens->kind == ToolKind::Start || opens->kind == ToolKind::Type || opens->kind == ToolKind::Python;
    for (std::size_t at = 0; !verbatim && at < named.size(); ++at) {
        if (tag_at_start(named.substr(at)) > 0) {
            with  = std::string(named.substr(at)) + "\n" + with;
            named = named.substr(0, at);
        }
    }
    if (names_something(opens->kind)) {
        named = named.substr(0, stray_tag(named));
    }
    return parse_tool_call(verb + " " + std::string(named) + "\n" + std::string(past_tags(with)), {});
}

/// The function a block calls in the model's own format, whichever tag it is
/// closed with.
std::optional<ToolCall> function_in_block(std::string_view block) {
    std::string_view body = trimmed(block);
    while (body.size() >= kBlockClose.size() && body.substr(body.size() - kBlockClose.size()) == kBlockClose) {
        body = trimmed(body.substr(0, body.size() - kBlockClose.size()));
    }
    // flint's last value ends in a tag of its own, which the call needs.
    std::optional<ToolCall> call = call_in_block(body);
    if (!call) {
        call = call_in_block(without_closing_tags(body));
    }
    return call ? call : call_in_block(body.substr(0, body.find(kBlockClose)));
}

/// A line that opens or closes a fence. Only a bare one closes one.
struct FenceLine {
    std::size_t at   = 0;
    bool        bare = false;
};

std::vector<FenceLine> fence_lines(std::string_view text) {
    std::vector<FenceLine> fences;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t      stop = std::min(text.find('\n', at), text.size());
        const std::string_view line = without_closing_tags(text.substr(at, stop - at));
        if (line.substr(0, 3) == "```" || line.substr(0, 3) == "~~~") {
            fences.push_back({at, line.find_first_not_of(line.front()) == std::string_view::npos});
        }
        at = stop + 1;
    }
    return fences;
}

/// Whether `at` is in a fence opened after `from` and closed further on. One
/// that is never closed, which a model leaves off now and then, holds nothing,
/// or all the rest of the reply would be part of the file in it.
bool in_a_fence(const std::vector<FenceLine>& fences, std::size_t from, std::size_t at) {
    int depth = 0;
    int here  = -1;
    for (const FenceLine& fence : fences) {
        if (fence.at < from) {
            continue;
        }
        if (here < 0 && fence.at >= at) {
            here = depth;
        }
        if (here == 0) {
            return false;
        }
        depth += fence.bare && depth > 0 ? -1 : 1;
        if (here > 0 && depth < here) {
            return true;
        }
    }
    return false;
}

/// One <tool_call> as a reply has it.
struct Block {
    std::string_view text;     // up to the next one
    std::string_view inside;   // up to the tags that close it
    std::string_view after;    // and what is said after those
};

/// Every block from the one at `at` to the end of the reply. The next one
/// starts a line, or comes after a closing tag, or on the line the last one is
/// on. Anywhere else, or in a fence, the tag is part of what a file is to hold.
std::vector<Block> blocks_from(std::string_view text, const std::vector<FenceLine>& fences, std::size_t at) {
    std::vector<Block> blocks;
    while (at != std::string_view::npos) {
        const std::size_t start = at + kBlockOpen.size();
        for (at = text.find(kBlockOpen, start); at != std::string_view::npos; at = text.find(kBlockOpen, at + kBlockOpen.size())) {
            const std::string_view before = text.substr(start, at - start);
            const std::size_t      line   = before.rfind('\n');
            if ((line == std::string_view::npos || trimmed(before.substr(line)).empty() || tag_at_end(trimmed(before)) > 0)
                && !in_a_fence(fences, start, at)) {
                break;
            }
        }
        // It is closed on the last line that ends in one of the tags, past the
        // first line. What a model says after that is not part of the file.
        const std::string_view block = text.substr(start, at == std::string_view::npos ? at : at - start);
        std::size_t            close = block.size();
        for (std::size_t line = std::min(block.find('\n'), block.size()); line < block.size();) {
            line = std::min(block.find('\n', line + 1), block.size());
            if (closing_tag(trimmed(block.substr(0, line))) > 0 && !in_a_fence(fences, start, start + line)) {
                close = line;
            }
        }
        blocks.push_back({block, block.substr(0, close), block.substr(close)});
    }
    return blocks;
}

/// Add the call after `call` to it: the first that does anything is the one,
/// and the one after it is named in its `unrun`, as parse_tool_call takes the
/// lines of a reply.
void take(std::optional<ToolCall>& call, std::optional<ToolCall> one) {
    if (!one || (call && one->kind == ToolKind::Note)) {
        return;
    }
    if (!call || call->kind == ToolKind::Note) {
        call = std::move(one);
    } else if (call->unrun.empty()) {
        std::string verb(tool_kind_name(one->kind));
        for (char& c : verb) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        call->unrun = std::string(trimmed(verb + ": " + one->argument));
    }
}

/// `text` past the space it starts with and any <tool_call> or </tool_call>.
std::string_view past_block_tags(std::string_view text) {
    for (text = trimmed(text);; text = trimmed(text)) {
        const std::string_view tag = text.substr(0, kBlockOpen.size()) == kBlockOpen ? kBlockOpen : kBlockClose;
        if (text.substr(0, tag.size()) != tag) {
            return text;
        }
        text.remove_prefix(tag.size());
    }
}

/// The call the functions from the one at `at` ask for, each of them closed
/// and nothing but the tags of a block round them to the end of the reply.
std::optional<ToolCall> call_in_functions(std::string_view text, std::size_t at) {
    std::optional<ToolCall> call;
    for (std::string_view rest = text.substr(at); !rest.empty();) {
        const std::size_t end = rest.substr(0, kFunctionOpen.size()) == kFunctionOpen ? function_end(rest, 0) : std::string_view::npos;
        std::optional<ToolCall> one = end == std::string_view::npos ? std::nullopt : call_in_block(rest.substr(0, end));
        if (!one) {
            return std::nullopt;
        }
        take(call, std::move(one));
        rest = past_block_tags(rest.substr(end));
    }
    return call;
}

/// Whether nothing but space is before `at` on its line.
bool starts_a_line(std::string_view text, std::size_t at) {
    const std::size_t said = text.substr(0, at).find_last_not_of(" \t");
    return said == std::string_view::npos || text[said] == '\n';
}

/// The tools that nothing else is called: all but the ones named by a single
/// word.
constexpr std::string_view kToolNames[] = {
    "list_files",  "read_file",  "find_in_files", "write_file",   "edit_file",    "render_page",
    "run_command", "run_python", "start_process", "process_logs", "stop_process", "fetch_url",
    "web_search",  "move_mouse", "type_text",     "press_key",    "use_tool",     "hand_off"};

/// The tool whose name the tag at `at` has, or empty. A page may have a
/// <click> in it, and a <git>.
std::string_view tool_tag(std::string_view text, std::size_t at) {
    if (text.substr(at, 1) != "<") {
        return {};
    }
    const std::string_view rest = text.substr(at + 1);
    for (const std::string_view name : kToolNames) {
        const std::string_view after = rest.substr(0, name.size()) == name ? rest.substr(name.size()) : std::string_view("?");
        if (after.empty() || std::string_view(" \t\r\n/>").find(after.front()) != std::string_view::npos) {
            return name;
        }
    }
    return {};
}

/// Where the first tag of a tool's name starts a line, outside a fence, from
/// `from` on.
std::size_t tool_tag_from(std::string_view text, const std::vector<FenceLine>& fences, std::size_t from) {
    for (std::size_t at = text.find('<', from); at != std::string_view::npos; at = text.find('<', at + 1)) {
        if (!tool_tag(text, at).empty() && starts_a_line(text, at) && !in_a_fence(fences, 0, at)) {
            return at;
        }
    }
    return std::string_view::npos;
}

/// The call the tag at `at` is, to the end of the reply:
/// `<write_file path="a.txt" content="Hello">`, with a slash at its end, a tag
/// that closes it, or neither. Only one that can be taken in one way. A quote,
/// a backslash or an entity in a value may stand for itself or for another
/// character, and what is written would be wrong half the time.
std::optional<ToolCall> call_in_a_tag(std::string_view text, std::size_t at) {
    const std::string_view name   = tool_tag(text, at);
    const std::string      closes = "</" + std::string(name) + ">";
    std::string_view       rest   = trimmed(text.substr(at + 1 + name.size()));
    if (rest.size() > closes.size() && rest.substr(rest.size() - closes.size()) == closes) {
        rest = trimmed(rest.substr(0, rest.size() - closes.size()));
    }
    if (rest.empty() || rest.back() != '>') {
        return std::nullopt;
    }
    rest.remove_suffix(1);
    if (!rest.empty() && rest.back() == '/') {
        rest.remove_suffix(1);
    }
    json arguments = json::object();
    for (rest = trimmed(rest); !rest.empty(); rest = trimmed(rest)) {
        const std::size_t      equals = rest.find('=');
        const std::string_view key    = trimmed(rest.substr(0, equals));
        const std::string_view given  = equals == std::string_view::npos ? std::string_view() : trimmed(rest.substr(equals + 1));
        const std::size_t      end    = !given.empty() && (given.front() == '"' || given.front() == '\'')
                                            ? given.find(given.front(), 1)
                                            : std::string_view::npos;
        if (end == std::string_view::npos || key.empty() || key.find_first_of(" \t\r\n\"'<>/") != std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view value = given.substr(1, end - 1);
        rest                         = given.substr(end + 1);
        if (value.find_first_of("\\&") != std::string_view::npos || (!rest.empty() && trimmed(rest.substr(0, 1)).size() == 1)
            || !arguments.emplace(std::string(key), std::string(value)).second) {
            return std::nullopt;
        }
    }
    std::string why;
    return call_from_native(name, arguments.dump(), why);
}

/// Where the first call with nothing to mark it starts a line, outside a
/// fence: Llama 3's, see bare_calls.hpp.
std::size_t bare_call_at(std::string_view text, const std::vector<FenceLine>& fences) {
    for (std::size_t at = text.find('{'); at != std::string_view::npos; at = text.find('{', at + 1)) {
        if (!bare_call(text.substr(at)).name.empty() && starts_a_line(text, at) && !in_a_fence(fences, 0, at)) {
            return at;
        }
    }
    return std::string_view::npos;
}

/// The call the objects from the one at `at` ask for, with nothing but a mark
/// between them to the end of the reply.
std::optional<ToolCall> call_in_objects(std::string_view text, std::size_t at) {
    std::optional<ToolCall> call;
    for (std::string_view rest = text.substr(std::min(at, text.size())); !rest.empty();) {
        const std::size_t end = bare_call(rest).name.empty() ? std::string_view::npos : object_end(rest);
        std::optional<ToolCall> one = end == std::string_view::npos ? std::nullopt : call_in_object(rest.substr(0, end));
        if (!one) {
            return std::nullopt;
        }
        take(call, std::move(one));
        rest = trimmed(rest.substr(end));
        if (!rest.empty() && (rest.front() == ';' || rest.front() == ',')) {
            rest = trimmed(rest.substr(1));
        }
    }
    return call;
}

/// Whether nothing is said after the last tag in `block`.
bool ends_with_its_tags(std::string_view block) {
    const std::string_view text = trimmed(block);
    return tag_at_end(text) > 0 || std::none_of(std::begin(kCallTags), std::end(kCallTags), [&](std::string_view tag) {
               return text.find(tag) != std::string_view::npos;
           });
}

/// The call the blocks from the one at `at` ask for.
///
/// A function in the model's own format is a call only when the reply ends on
/// one, since a reply may show one while explaining it. A line of the
/// workshop's is a call wherever the tag starts a line, as it is without the
/// tag, or follows a sentence. In the middle of one it is being written about,
/// unless the reply ends on it.
std::optional<ToolCall> call_in_blocks(std::string_view text, const std::vector<FenceLine>& fences, std::size_t at) {
    const std::vector<Block> blocks = blocks_from(text, fences, at);
    const std::size_t        said   = text.substr(0, at).find_last_not_of(" \t");
    const bool begins = said == std::string_view::npos || std::string_view("\n.!?").find(text[said]) != std::string_view::npos;
    const bool ends   = ends_with_its_tags(blocks.back().text);
    std::optional<ToolCall> call;
    for (const Block& block : blocks) {
        const bool whole = ends && ends_with_its_tags(block.text);
        std::optional<ToolCall> one;
        if (call || begins || (whole && tag_at_end(text) > 0)) {
            one = line_in_block(block.inside);
        }
        // A verb with nothing after it may be where the function's name goes.
        if ((!one || one->argument.empty()) && (whole || (ends && (call || begins)))) {
            if (std::optional<ToolCall> function = function_in_block(block.text)) {
                one = std::move(function);
            }
        }
        if (!one && !call && !without_closing_tags(block.text).empty()) {
            return std::nullopt;
        }
        take(call, std::move(one));
        take(call, parse_tool_call(block.after, {}));
    }
    return call;
}

}  // namespace

std::optional<CallInText> call_in_text(std::string_view answer) {
    const std::string_view text = trimmed(answer);

    // LFM: <|tool_call_start|>[read_file(path='app.js')]<|tool_call_end|>
    constexpr std::string_view kListOpen  = "<|tool_call_start|>";
    constexpr std::string_view kListClose = "<|tool_call_end|>";
    if (const std::size_t at = text.rfind(kListOpen); at != std::string_view::npos) {
        std::string_view rest = text.substr(at);
        if (rest.size() >= kListClose.size() && rest.substr(rest.size() - kListClose.size()) == kListClose) {
            rest.remove_suffix(kListClose.size());
        }
        // Whole, and the last thing in the reply.
        if (!rest.empty() && trimmed(rest).back() == ']') {
            if (std::optional<ToolCall> call = parse_tool_call(rest, {})) {
                return CallInText{std::move(*call), std::string(trimmed(text.substr(0, at)))};
            }
        }
    }

    const std::vector<FenceLine> fences = fence_lines(text);
    std::size_t                  block  = text.find(kBlockOpen);

    // Qwen without the tag it goes in: <function=read_file>...</function>, and
    // then nothing or the closing tag alone. Its coders leave it off now and
    // then, and whatever looks for the tag passes the call on as words.
    for (std::size_t at = text.find(kFunctionOpen); at < block; at = text.find(kFunctionOpen, at + 1)) {
        if (starts_a_line(text, at) && !in_a_fence(fences, 0, at)) {
            if (std::optional<ToolCall> call = call_in_functions(text, at)) {
                return CallInText{std::move(*call), std::string(trimmed(text.substr(0, at)))};
            }
        }
    }

    // And a tag of the tool's own name, which is nobody's format and what the
    // smallest models make of theirs now and then.
    if (const std::size_t at = tool_tag_from(text, fences, 0); at < block) {
        if (std::optional<ToolCall> call = call_in_a_tag(text, at)) {
            return CallInText{std::move(*call), std::string(trimmed(text.substr(0, at)))};
        }
    }

    // Qwen, flint and Hermes: <tool_call>...</tool_call>. A reply may write
    // about the tag before it makes a call, a few times at most.
    constexpr int kMentions = 8;
    for (int tried = 0; tried < kMentions && block != std::string_view::npos; ++tried) {
        if (std::optional<ToolCall> call = call_in_blocks(text, fences, block)) {
            return CallInText{std::move(*call), std::string(trimmed(text.substr(0, block)))};
        }
        block = text.find(kBlockOpen, block + kBlockOpen.size());
    }

    // Llama 3, whose calls have no mark, on a server that takes one for a call
    // only where the reply starts with it.
    if (const std::size_t at = bare_call_at(text, fences); at != std::string_view::npos) {
        if (std::optional<ToolCall> call = call_in_objects(text, at)) {
            return CallInText{std::move(*call), std::string(trimmed(text.substr(0, at)))};
        }
    }

    // gpt-oss: ...to=functions.read_file <|constrain|>json<|message|>{...}<|call|>
    constexpr std::string_view kChannel = "to=functions.";
    constexpr std::string_view kMessage = "<|message|>";
    constexpr std::string_view kCall    = "<|call|>";
    if (const std::size_t at = text.rfind(kChannel); at != std::string_view::npos) {
        const std::size_t name_at = at + kChannel.size();
        std::size_t       name_end = name_at;
        while (name_end < text.size() && (std::isalnum(static_cast<unsigned char>(text[name_end])) != 0
                                          || text[name_end] == '_')) {
            ++name_end;
        }
        const std::size_t message = text.find(kMessage, name_end);
        if (message != std::string_view::npos) {
            std::string_view arguments = text.substr(message + kMessage.size());
            if (arguments.size() >= kCall.size() && arguments.substr(arguments.size() - kCall.size()) == kCall) {
                arguments.remove_suffix(kCall.size());
            }
            std::string why;
            if (json::accept(arguments)) {
                if (std::optional<ToolCall> call = call_from_native(text.substr(name_at, name_end - name_at), arguments, why)) {
                    std::size_t start = text.rfind("<|start|>", at);
                    if (start == std::string_view::npos) {
                        start = text.rfind("<|channel|>", at);
                    }
                    return CallInText{std::move(*call), std::string(trimmed(text.substr(0, start == std::string_view::npos ? at : start)))};
                }
            }
        }
    }
    return std::nullopt;
}

std::size_t start_of_a_call(std::string_view answer) {
    const std::vector<FenceLine> fences = fence_lines(answer);
    std::size_t                  first  = tool_tag_from(answer, fences, 0);
    if (const std::size_t at = bare_call_at(answer, fences); at < first) {
        const std::string_view name = bare_call(answer.substr(at)).name;
        if (std::find(std::begin(kToolNames), std::end(kToolNames), name) != std::end(kToolNames)) {
            first = at;
        }
    }
    for (const std::string_view mark : {kBlockOpen, std::string_view("<|tool_call_start|>"), kFunctionOpen}) {
        first = std::min(first, answer.find(mark));
    }
    // gpt-oss names the tool in the header of a message, which starts before it.
    if (const std::size_t named = answer.find("to=functions."); named < first) {
        const std::size_t header = std::min(answer.rfind("<|start|>", named), answer.rfind("<|channel|>", named));
        first = std::min(named, header);
    }
    return first;
}

namespace {

/// `code` as UTF-8, for a \u escape.
void append_utf8(std::string& out, std::uint32_t code) {
    if (code < 0x80) {
        out += static_cast<char>(code);
    } else if (code < 0x800) {
        out += static_cast<char>(0xC0 | (code >> 6));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else if (code < 0x10000) {
        out += static_cast<char>(0xE0 | (code >> 12));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (code >> 18));
        out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    }
}

/// Four hex digits at `at`, or -1 when there are not four there yet.
long hex4(std::string_view text, std::size_t at) {
    if (at + 4 > text.size()) {
        return -1;
    }
    long value = 0;
    for (std::size_t i = at; i < at + 4; ++i) {
        const char c = text[i];
        const int  digit = c >= '0' && c <= '9' ? c - '0'
                         : c >= 'a' && c <= 'f' ? c - 'a' + 10
                         : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                : -1;
        if (digit < 0) {
            return -1;
        }
        value = value * 16 + digit;
    }
    return value;
}

/// The JSON string whose opening quote is at `at`, decoded as far as it goes,
/// and `at` moved past its closing quote. `closed` says whether it had one.
/// An escape cut off at the end is left out until the rest of it comes.
std::string read_string(std::string_view text, std::size_t& at, bool& closed) {
    std::string out;
    closed = false;
    ++at;   // the opening quote
    while (at < text.size()) {
        const char c = text[at];
        if (c == '"') {
            ++at;
            closed = true;
            return out;
        }
        if (c != '\\') {
            out += c;
            ++at;
            continue;
        }
        if (at + 1 >= text.size()) {
            break;
        }
        const char e = text[at + 1];
        if (e == 'u') {
            long code = hex4(text, at + 2);
            if (code < 0) {
                break;
            }
            std::size_t used = 6;
            // A surrogate pair is one character in two escapes.
            if (code >= 0xD800 && code < 0xDC00) {
                if (at + 12 > text.size()) {
                    break;
                }
                const long low = text[at + 6] == '\\' && text[at + 7] == 'u' ? hex4(text, at + 8) : -1;
                if (low >= 0xDC00 && low < 0xE000) {
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    used = 12;
                }
            }
            append_utf8(out, static_cast<std::uint32_t>(code));
            at += used;
            continue;
        }
        switch (e) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            default:  out += e;    break;   // \" \\ \/
        }
        at += 2;
    }
    return out;
}

}  // namespace

std::optional<std::string> partial_argument(std::string_view text, std::string_view key) {
    std::size_t at = 0;
    const auto skip_space = [&] {
        while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at])) != 0) {
            ++at;
        }
    };
    skip_space();
    if (at >= text.size() || text[at] != '{') {
        return std::nullopt;
    }
    ++at;
    for (;;) {
        skip_space();
        if (at >= text.size() || text[at] == '}') {
            return std::nullopt;
        }
        if (text[at] == ',') {
            ++at;
            continue;
        }
        if (text[at] != '"') {
            return std::nullopt;   // not the JSON a model writes
        }
        bool              closed = false;
        const std::string name   = read_string(text, at, closed);
        if (!closed) {
            return std::nullopt;
        }
        skip_space();
        if (at >= text.size() || text[at] != ':') {
            return std::nullopt;
        }
        ++at;
        skip_space();
        if (at >= text.size()) {
            return name == key ? std::optional<std::string>(std::string()) : std::nullopt;
        }
        if (text[at] == '"') {
            std::string value = read_string(text, at, closed);
            if (name == key) {
                return value;
            }
            if (!closed) {
                return std::nullopt;
            }
            continue;
        }
        // A number, a word, an object or a list: passed over to the comma
        // after it, and its text for the key wanted.
        const std::size_t start     = at;
        int               depth     = 0;
        bool              in_string = false;
        for (; at < text.size(); ++at) {
            const char c = text[at];
            if (in_string) {
                if (c == '\\') {
                    ++at;
                } else if (c == '"') {
                    in_string = false;
                }
                continue;
            }
            if (c == '"') {
                in_string = true;
            } else if (c == '{' || c == '[') {
                ++depth;
            } else if (c == '}' || c == ']') {
                if (depth == 0) {
                    break;
                }
                --depth;
            } else if (c == ',' && depth == 0) {
                break;
            }
        }
        if (name == key) {
            return std::string(trimmed(text.substr(start, at - start)));
        }
    }
}

std::optional<WritingInText> writing_in_text(std::string_view answer) {
    // The last WRITE or EDIT at the start of a line, as the lines a model is
    // told to write put them.
    std::size_t found = std::string_view::npos;
    std::string verb;
    for (const auto& [word, name] : {std::pair<std::string_view, const char*>{"WRITE:", "write"},
                                     std::pair<std::string_view, const char*>{"EDIT:", "edit"}}) {
        for (std::size_t at = answer.rfind(word); at != std::string_view::npos;
             at = at == 0 ? std::string_view::npos : answer.rfind(word, at - 1)) {
            std::size_t line = at;
            while (line > 0 && (answer[line - 1] == ' ' || answer[line - 1] == '\t')) {
                --line;
            }
            // Or straight after a model's own tag, which is read the same.
            if (line == 0 || answer[line - 1] == '\n'
                || (line >= kBlockOpen.size() && answer.substr(line - kBlockOpen.size(), kBlockOpen.size()) == kBlockOpen)) {
                if (found == std::string_view::npos || at > found) {
                    found = at;
                    verb  = name;
                }
                break;
            }
        }
    }
    if (found == std::string_view::npos) {
        return std::nullopt;
    }
    const std::size_t colon = answer.find(':', found);
    std::size_t       end   = answer.find('\n', colon);
    WritingInText     writing;
    writing.verb = verb;
    writing.path = std::string(
        without_closing_tags(answer.substr(colon + 1, (end == std::string_view::npos ? answer.size() : end) - colon - 1)));
    if (writing.path.empty() || end == std::string_view::npos) {
        return writing.path.empty() ? std::nullopt : std::optional<WritingInText>(writing);
    }
    std::string_view body = answer.substr(end + 1);
    // A WRITE's contents are in a fenced block: what is inside it, and the
    // fence that closes it says it is done.
    if (verb == "write") {
        const std::size_t fence = body.find("```");
        if (fence == std::string_view::npos) {
            return writing;
        }
        const std::size_t open_end = body.find('\n', fence);
        if (open_end == std::string_view::npos) {
            return writing;
        }
        body = body.substr(open_end + 1);
        if (const std::size_t close = body.find("\n```"); close != std::string_view::npos) {
            body         = body.substr(0, close + 1);
            writing.done = true;
        } else if (body.rfind("```", 0) == 0) {
            body         = {};
            writing.done = true;
        }
    } else {
        // An EDIT's last block has closed when its REPLACE marker comes after
        // the last SEARCH.
        const std::size_t search  = body.rfind("<<<<<<< SEARCH");
        const std::size_t replace = body.rfind(">>>>>>> REPLACE");
        writing.done = replace != std::string_view::npos && (search == std::string_view::npos || replace > search);
    }
    writing.text = std::string(body);
    return writing;
}

}  // namespace crucible::tools
