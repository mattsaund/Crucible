// SPDX-License-Identifier: MIT
#include "crucible/llm/bare_calls.hpp"

#include <algorithm>
#include <initializer_list>
#include <utility>

#include <nlohmann/json.hpp>

namespace crucible {
namespace {

/// What a brace is put away as: U+FDD0, which Unicode keeps out of all text.
constexpr std::string_view kPutAway = "\xEF\xB7\x90";

constexpr std::string_view kBlank = " \t\r\n";

/// How the names of `functions` begin, as far as tells one from a word: "read"
/// is read_file, and "reac" may be the name of anything.
std::vector<std::string> starts_of(const std::vector<std::string>& functions) {
    constexpr std::size_t    kLetters = 4;
    std::vector<std::string> out;
    for (const std::string& function : functions) {
        std::string start = function.substr(0, kLetters);
        if (!start.empty() && std::find(out.begin(), out.end(), start) == out.end()) {
            out.push_back(std::move(start));
        }
    }
    return out;
}

/// A text gone along a word at a time, whatever room is left between them.
class Along {
public:
    explicit Along(std::string_view text) : text_(text) {}

    bool past(std::string_view word) {
        at_ = std::min(text_.find_first_not_of(kBlank, at_), text_.size());
        const std::string_view here = text_.substr(at_, word.size());
        if (here == word) {
            at_ += word.size();
            return true;
        }
        cut_ = cut_ || (at_ + here.size() == text_.size() && word.starts_with(here));
        return false;
    }
    bool past_all(std::initializer_list<std::string_view> words) {
        return std::all_of(words.begin(), words.end(), [this](std::string_view word) { return past(word); });
    }
    void skip(std::size_t size) { at_ += size; }

    std::string_view rest() const { return text_.substr(at_); }
    std::size_t      at() const { return at_; }

    /// It ended where one of the words could still have come.
    bool cut() const { return cut_; }

private:
    std::string_view text_;
    std::size_t      at_  = 0;
    bool             cut_ = false;
};

/// Letters, digits and the like as they are, and the rest escaped.
std::string escaped(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (std::string_view(".^$|()*+?[]{}\\").find(c) != std::string_view::npos) {
            out += '\\';
        }
        out += c;
    }
    return out;
}

}  // namespace

bool detail::calls_are_bare(std::string_view source) {
    return source.find("\"parameters\": dictionary of argument name and its value") != std::string_view::npos;
}

BareCall bare_call(std::string_view text) {
    constexpr std::size_t kLongestName = 64;
    Along                 on(text);
    if (!on.past("{") || (on.past("\"type\"") && !on.past_all({":", "\"function\"", ","}))
        || (on.past("\"function\"") && !on.past_all({":", "{"})) || !on.past_all({"\"name\"", ":", "\""})) {
        return {{}, 0, on.cut()};
    }
    const std::string_view name = on.rest().substr(0, on.rest().find('"'));
    if (name.empty() || name.size() > kLongestName || name.find_first_of(kBlank) != std::string_view::npos) {
        return {{}, 0, on.rest().empty()};
    }
    on.skip(name.size());
    if (on.past_all({"\"", ","}) && (on.past("\"parameters\"") || on.past("\"arguments\"")) && on.past_all({":", "{"})) {
        return {name, on.at() - 1, false};
    }
    return {{}, 0, on.cut()};
}

// ---------------------------------------------------------------------------
// For llama.cpp's parser
// ---------------------------------------------------------------------------

BareCalls::BareCalls(std::string field, const std::vector<std::string>& functions)
    : field_(std::move(field)), starts_(starts_of(functions)) {}

std::string BareCalls::field_in(std::string_view pattern) {
    const std::size_t first = pattern.find('"');
    const std::size_t last  = pattern.rfind('"');
    if (!pattern.starts_with("\\{") || first == last || last == std::string_view::npos) {
        return {};
    }
    std::string field(pattern.substr(first + 1, last - first - 1));
    field.erase(std::remove(field.begin(), field.end(), '\\'), field.end());
    return field;
}

std::string BareCalls::pattern() const {
    std::string names;
    for (const std::string& start : starts_) {
        names += (names.empty() ? "" : "|") + escaped(start);
    }
    // Spaced as the grammar has it, which is given what matched and takes
    // nothing else.
    const std::string space = "(?: |\\n{1,2}[ \\t]{0,20})?";
    const auto        words = [&space](const std::vector<std::string>& of) {
        std::string out;
        for (const std::string& word : of) {
            out += space + word;
        }
        return out;
    };
    return "\\{(?:" + words({"\"type\"", ":", "\"function\"", ","}) + "|"
         + words({"\"" + escaped(field_) + "\"", ":", "\"(?:" + names + ")"}) + ")";
}

BareCalls::Opens BareCalls::opens(std::string_view text) const {
    Along on(text);
    on.skip(1);
    if (on.past("\"type\"")) {
        return on.past_all({":", "\"function\"", ","}) ? Opens::Yes : on.cut() ? Opens::Perhaps : Opens::No;
    }
    if (!on.past_all({"\"" + field_ + "\"", ":", "\""})) {
        return on.cut() ? Opens::Perhaps : Opens::No;
    }
    Opens best = Opens::No;
    for (const std::string& start : starts_) {
        if (on.rest().starts_with(start)) {
            return Opens::Yes;
        }
        best = std::string_view(start).starts_with(on.rest()) ? Opens::Perhaps : best;
    }
    return best;
}

std::string BareCalls::feed(std::string_view text) {
    if (called_) {
        return std::string(text);
    }
    held_ += text;
    std::string out;
    std::size_t done = 0;
    for (std::size_t at = held_.find('{'); at != std::string::npos; at = held_.find('{', done)) {
        out.append(held_, done, at - done);
        const Opens here = opens(std::string_view(held_).substr(at));
        if (here == Opens::No) {
            out += kPutAway;
            done = at + 1;
            continue;
        }
        held_.erase(0, at);
        if (here == Opens::Yes) {
            called_ = true;
            out += held_;
            held_.clear();
        }
        return out;
    }
    out.append(held_, done);
    held_.clear();
    return out;
}

std::string BareCalls::flush() {
    std::string out;
    if (!held_.empty()) {   // the start of a call that was never one
        out = std::string(kPutAway) + held_.substr(1);
        held_.clear();
    }
    return out;
}

std::string BareCalls::put_back(std::string text) {
    std::size_t kept = 0;
    for (std::size_t at = 0; at < text.size();) {
        const bool away = text.compare(at, kPutAway.size(), kPutAway) == 0;
        text[kept++]    = away ? '{' : text[at];
        at += away ? kPutAway.size() : 1;
    }
    text.resize(kept);
    return text;
}

// ---------------------------------------------------------------------------
// For a server that is told of no tools
// ---------------------------------------------------------------------------

BareCallReader::BareCallReader(const std::vector<std::string>& functions) : starts_(starts_of(functions)) {}

std::string BareCallReader::told(const std::string& tools) {
    // As the templates of Llama 3.1, 3.2 and 3.3 have it, run together there
    // as it is here.
    std::string out = "You have access to the following functions. To call a function, please respond with JSON for a "
                      "function call.Respond in the format {\"name\": function name, \"parameters\": dictionary of "
                      "argument name and its value}.Do not use variables.\n\n";
    const nlohmann::ordered_json list = nlohmann::ordered_json::parse(tools, nullptr, /*allow_exceptions=*/false);
    if (list.is_array()) {
        for (const auto& tool : list) {
            out += tool.dump(4) + "\n\n";
        }
    }
    return out;
}

std::vector<OpenChatDelta> BareCallReader::feed(std::string_view text) {
    std::vector<OpenChatDelta> out;
    if (!over_) {
        held_ += text;
        read(out, false);
    }
    return out;
}

std::vector<OpenChatDelta> BareCallReader::flush() {
    std::vector<OpenChatDelta> out;
    read(out, true);
    return out;
}

void BareCallReader::read(std::vector<OpenChatDelta>& out, bool last) {
    const auto say = [&out](std::string words) {
        if (!words.empty()) {
            out.push_back({{}, std::move(words), -1, {}});
        }
    };
    std::size_t done = 0;   // of what is held, how much has been handed on
    while (done < held_.size()) {
        const std::string_view rest = std::string_view(held_).substr(done);
        if (depth_ > 0) {
            // The arguments, to the brace that closes them.
            std::size_t at = 0;
            while (at < rest.size() && depth_ > 0) {
                const char c = rest[at++];
                if (quoted_) {
                    quoted_  = escaped_ || c != '"';
                    escaped_ = !escaped_ && c == '\\';
                } else if (c == '"') {
                    quoted_ = true;
                } else {
                    depth_ += c == '{' ? 1 : c == '}' ? -1 : 0;
                }
            }
            out.push_back({{}, {}, calls_ - 1, ToolCall{{}, {}, std::string(rest.substr(0, at))}});
            done += at;
            continue;
        }
        // Words to the next brace, or after a call what is between it and
        // another: the braces round it, and a mark.
        const std::size_t next = std::min(calls_ > 0 ? rest.find_first_not_of(" \t\r\n;,}") : rest.find('{'), rest.size());
        if (calls_ == 0) {
            say(std::string(rest.substr(0, next)));
        }
        done += next;
        const std::string_view here = rest.substr(next);
        if (here.empty()) {
            break;
        }
        const BareCall call  = here.front() == '{' ? bare_call(here) : BareCall{};
        const bool     known = std::any_of(starts_.begin(), starts_.end(),
                                           [&call](const std::string& start) { return call.name.starts_with(start); });
        if (known) {
            out.push_back({{}, {}, calls_++, ToolCall{detail::new_call_id(), std::string(call.name), "{"}});
            depth_ = 1;
            done += call.arguments + 1;
        } else if (call.cut && !last) {
            break;
        } else if (calls_ > 0) {
            over_ = true;
            done  = held_.size();
        } else {
            say("{");
            ++done;
        }
    }
    held_.erase(0, done);
}

}  // namespace crucible
