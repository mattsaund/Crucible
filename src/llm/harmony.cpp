// SPDX-License-Identifier: MIT
//
// See harmony.hpp for what this is for.
#include "crucible/llm/harmony.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <utility>

#include "crucible/llm/response_filter.hpp"

namespace crucible {
namespace {

constexpr std::string_view kStart     = "<|start|>";
constexpr std::string_view kEnd       = "<|end|>";
constexpr std::string_view kMessage   = "<|message|>";
constexpr std::string_view kChannel   = "<|channel|>";
constexpr std::string_view kConstrain = "<|constrain|>";
constexpr std::string_view kAssistant = "assistant";
constexpr std::string_view kTo        = "to=";
constexpr std::string_view kFunctions = "functions.";

constexpr std::array<std::string_view, 3> kChannels{{"analysis", "commentary", "final"}};

/// The longest a header gets: a function's name, which OpenAI holds to 64
/// characters, and a few words around it.
constexpr std::size_t kLongestHeader = 200;

/// The most of a word on the way that waits for what comes after it: about a
/// second of writing. Past that it is no aside, and goes to the person as it
/// comes.
constexpr std::size_t kLongestAside = 400;

bool is_space(char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }

bool starts(std::string_view text, std::string_view with) { return text.substr(0, with.size()) == with; }

bool is_blank(std::string_view text) { return std::all_of(text.begin(), text.end(), is_space); }

bool is_marker(std::string_view piece) {
    return piece == kStart || piece == kEnd || piece == kMessage || piece == kChannel || piece == kConstrain;
}

std::string_view skip_blanks(std::string_view text) {
    while (!text.empty() && is_space(text.front())) {
        text.remove_prefix(1);
    }
    return text;
}

/// What a message is written in, as a header says it: json, code, xml.
bool is_type(std::string_view word) {
    return std::all_of(word.begin(), word.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-';
    });
}

/// A header, as far as it has come.
struct Header {
    std::vector<std::string> to;        ///< who it is for, as often as it says
    std::string              channel;   ///< the last channel it names, of the three there are
    bool                     other = false;   ///< it names one there is not
    bool                     bare  = false;   ///< words, and no sign of a header
    bool                     line  = false;   ///< one of Crucible's own lines where a channel's name goes

    /// Where the words start that belong to no header. npos while what is
    /// there may still turn into one.
    std::size_t words = std::string_view::npos;

    bool broken() const { return words != std::string_view::npos; }

    /// Whether those words are for the person: they are when it named the
    /// final channel, and a line in Crucible's own protocol is, which gpt-oss
    /// puts straight after <|channel|>. So are the words of a reply with no
    /// header at its start (`first`), which is how a fine-tune of gpt-oss may
    /// have been taught to answer. Later on they are a header gone wrong like
    /// any other.
    bool answers(bool first) const { return channel == "final" || line || (bare && first); }
};

/// `text` read as the header it should be: a recipient or none, a channel,
/// a recipient if there was none before it, and what the message is written
/// in. All of it when `whole`. Otherwise the last word may not be.
Header read_header(std::string_view text, bool whole) {
    Header      header;
    bool        channel = false;   // a <|channel|> has come
    bool        named   = false;   // and the word after it
    bool        typed   = false;   // and what its message is written in
    std::size_t sure    = 0;       // everything before this is a header's
    for (std::size_t at = 0; at < text.size();) {
        if (is_space(text[at])) {
            ++at;
            continue;
        }
        const std::string_view rest = text.substr(at);
        if (starts(rest, kChannel)) {
            // Twice in one header, which gpt-oss does, and the last is meant.
            channel      = true;
            named        = false;
            typed        = false;
            header.other = false;
            at += kChannel.size();
            sure = at;
            continue;
        }
        if (starts(rest, kConstrain)) {
            at += kConstrain.size();
            continue;
        }
        std::size_t length = 1;
        while (length < rest.size() && !is_space(rest[length]) && !starts(rest.substr(length), "<|")) {
            ++length;
        }
        const std::string_view word    = rest.substr(0, length);
        const bool             growing = !whole && length == rest.size();
        if (starts(word, kTo)) {
            header.to.emplace_back(word.substr(kTo.size()));
            at += length;
            sure = at;
            continue;
        }
        if (growing && starts(kTo, word)) {
            return header;   // the "to" of a "to="
        }
        if (!channel) {
            header.bare  = header.to.empty();
            header.words = sure;
            return header;
        }
        if (!named) {
            if (detail::starts_with_verb(rest)) {
                header.line  = true;
                header.words = at;
                return header;
            }
            if (growing) {
                break;
            }
            named = true;
            at += length;
            if (std::find(kChannels.begin(), kChannels.end(), word) != kChannels.end()) {
                header.channel = word;
                sure           = at;
            } else {
                header.other = true;   // a word, and only a message after it makes it a name
            }
            continue;
        }
        if (growing) {
            break;
        }
        if (header.other || typed || !is_type(word)) {
            header.words = sure;
            return header;
        }
        typed = true;
        at += length;
    }
    if (text.size() > kLongestHeader) {
        header.words = sure;
    }
    return header;
}

/// Where the line of `grammar` that makes the rule `name` ends. npos for none.
std::size_t end_of_rule(const std::string& grammar, std::string_view name) {
    const std::string opening = std::string(name) + " ::= ";
    std::size_t       at      = starts(grammar, opening) ? 0 : grammar.find("\n" + opening);
    return at == std::string::npos ? at : std::min(grammar.find('\n', at + 1), grammar.size());
}

/// The marker a type may follow, in a grammar: its token, <[200003]>, or its
/// text where the vocabulary has no token for it.
bool is_constrain(std::string_view text) {
    if (text == "\"<|constrain|>\"") {
        return true;
    }
    return text.size() > 4 && starts(text, "<[") && text.substr(text.size() - 2) == "]>"
        && std::all_of(text.begin() + 2, text.end() - 2, [](char c) { return c >= '0' && c <= '9'; });
}

}  // namespace

std::string harmony_grammar(std::string grammar) {
    for (const std::string_view rule : {"analysis", "message-content", "start", "end", "root"}) {
        if (end_of_rule(grammar, rule) == std::string::npos) {
            return {};
        }
    }
    // ([ ]+ <[200003]>? [A-Za-z0-9_-]+)? as it is at the end of every header.
    // Known by the marker: a function's own arguments may be held to the same
    // letters.
    constexpr std::string_view kBlanks = "[ ]+ ";
    constexpr std::string_view kWord   = "? [A-Za-z0-9_-]+";
    for (std::size_t at = 0; (at = grammar.find(kBlanks, at)) != std::string::npos;) {
        const std::size_t marker = at + kBlanks.size();
        const std::size_t word   = grammar.find(kWord, marker);
        const std::string named  = word == std::string::npos ? std::string() : grammar.substr(marker, word - marker);
        if (!is_constrain(named)) {
            at = marker;
            continue;
        }
        const std::string type = "(\" \"? " + named + " | \" \") (\"json\" | \"code\")";
        grammar.replace(at, word + kWord.size() - at, type);
        at += type.size();
    }
    if (const std::size_t end = end_of_rule(grammar, "final"); end != std::string::npos) {
        grammar.insert(end, " end?");
    }
    constexpr std::string_view kUnasked = "(final | unsolicited)";
    if (const std::size_t at = grammar.find(kUnasked); at != std::string::npos) {
        grammar.replace(at, kUnasked.size(), "final");
    }
    return grammar;
}

HarmonyMessages::HarmonyMessages(HarmonyReader reader, bool in_header)
    : reader_(std::move(reader)), state_(in_header ? State::Header : State::Body), first_(in_header) {}

std::string HarmonyMessages::feed(std::string_view piece) {
    std::string out;
    if (!piece.empty() && !over_) {
        take(piece, out);
    }
    return out;
}

void HarmonyMessages::take(std::string_view piece, std::string& out) {
    switch (state_) {
    case State::Header: {
        if (piece == kMessage) {
            begin(out);
            return;
        }
        const bool over = piece == kEnd || piece == kStart;   // before its message began
        if (!over) {
            held_ += piece;
        }
        const Header header = read_header(held_, /*whole=*/over);
        if (over || header.broken()) {
            const std::string written = std::exchange(held_, {});
            speak(std::string_view(written).substr(std::min(header.words, written.size())), header.answers(first_), out);
        }
        if (over) {
            take(piece, out);
        }
        return;
    }
    case State::Body:
        if (piece == kEnd) {
            close(out);
        } else if (piece == kStart || piece == kChannel) {
            // The next message, with the end of this one left out.
            close(out);
            if (!over_) {
                take(piece, out);
            }
        } else if (piece == kMessage || piece == kConstrain) {
            // A mark with nothing to mark here, and no words of an answer.
        } else if (elsewhere_) {
            body_ += piece;
        } else {
            words(piece, out);
        }
        return;
    case State::Between:
        if (piece == kStart) {
            state_ = State::Role;
            held_.clear();
        } else if (piece != kEnd && !is_blank(piece)) {
            open(out);
            take(piece, out);
        }
        return;
    case State::Role: {
        if (is_marker(piece)) {
            open(out);   // nobody's name, which leaves the assistant's
            take(piece, out);
            return;
        }
        held_ += piece;
        const std::string_view role = skip_blanks(held_);
        if (role.size() < kAssistant.size() && starts(kAssistant, role)) {
            return;
        }
        if (!starts(role, kAssistant)) {
            over_ = true;   // the person's next question, or a tool's answer, made up
            return;
        }
        const std::string rest(role.substr(kAssistant.size()));
        open(out);
        if (!rest.empty()) {
            take(rest, out);
        }
        return;
    }
    }
}

void HarmonyMessages::begin(std::string& out) {
    const Header header = read_header(std::exchange(held_, {}), /*whole=*/true);
    // Who it is for, and of several the one who is there. To the assistant is
    // to nobody: gpt-oss says it of its own thinking.
    std::string to;
    for (const std::string& one : header.to) {
        if (one != kAssistant && offered(to).empty()) {
            to = one;
        }
    }
    std::string channel = !header.channel.empty()      ? header.channel
                        : header.other || header.bare ? "analysis"
                                                      : "final";   // half the convention: a message, and no channel
    first_  = false;
    answer_ = false;
    state_  = State::Body;
    if (!to.empty() && !reader_.parser) {
        // In the channel's name, wherever it was: a filter reads a reply from
        // its first <|channel|>, and shows what is before that.
        out += "<|channel|>commentary to=" + to + "<|message|>";
        return;
    }
    if (!to.empty() && channel != "final") {
        if (const std::string name = offered(to); !name.empty()) {
            // However it was put, it is clear which function it is.
            settle_aside(/*thinking=*/false, out);
            out += " to=functions." + name + "<|channel|>commentary <|constrain|>json<|message|>";
            return;
        }
        if (reader_.lines) {
            settle_aside(/*thinking=*/false, out);
            elsewhere_ = std::move(to);
            body_.clear();
            return;
        }
        channel = "analysis";   // to nobody who is here
    }
    next(channel, out);
}

void HarmonyMessages::next(std::string_view channel, std::string& out) {
    if (aside_ && channel == "final") {
        answer_ = true;
        answer_after_.emplace();
        return;
    }
    settle_aside(/*thinking=*/false, out);
    if (reader_.parser && channel == "commentary") {
        answer_ = false;
        aside_.emplace();
        return;
    }
    start(channel, out);
}

void HarmonyMessages::settle_aside(bool thinking, std::string& out) {
    if (!aside_) {
        return;
    }
    const std::string                aside  = *std::exchange(aside_, std::nullopt);
    const std::optional<std::string> answer = std::exchange(answer_after_, std::nullopt);
    start(thinking ? "analysis" : "commentary", out);
    words(aside, out);
    out += std::exchange(between_, {});
    if (answer) {
        start("final", out);
        words(*answer, out);
    }
}

void HarmonyMessages::start(std::string_view channel, std::string& out) {
    out += kChannel;
    out += channel;
    out += kMessage;
    answer_ = channel == "final";
    // Commentary to nobody is for the person as the parser reads a reply, and
    // the model working as the filter does.
    thinking_ = channel == "analysis" || (channel == "commentary" && !reader_.parser);
    if (thinking_ ? thought_ : said_) {
        // A paragraph of its own: run together, two of them read "look
        // first.Now the page", and "Done.Here is the page".
        out += "\n\n";
    }
}

void HarmonyMessages::words(std::string_view text, std::string& out) {
    if (answer_after_) {
        *answer_after_ += text;
        if (answer_after_->size() > aside_->size()) {
            settle_aside(/*thinking=*/true, out);
        }
        return;
    }
    if (aside_) {
        *aside_ += text;
        if (aside_->size() > kLongestAside) {
            settle_aside(/*thinking=*/false, out);
        }
        return;
    }
    out += text;
    if (!is_blank(text)) {
        (thinking_ ? thought_ : said_) = true;
    }
}

void HarmonyMessages::speak(std::string_view words, bool answer, std::string& out) {
    first_ = false;
    state_ = State::Body;
    next(answer ? "final" : "analysis", out);
    this->words(skip_blanks(words), out);
}

void HarmonyMessages::close(std::string& out) {
    settle(out);
    if (answer_after_) {
        settle_aside(/*thinking=*/false, out);   // it says no more than the aside did, so both are said
    }
    (aside_ ? between_ : out) += kEnd;
    state_ = State::Between;
    over_  = reader_.parser && answer_;
}

void HarmonyMessages::open(std::string& out) {
    std::string& to = aside_ ? between_ : out;
    to += kStart;
    to += kAssistant;
    state_ = State::Header;
    held_.clear();
}

void HarmonyMessages::settle(std::string& out) {
    if (!elsewhere_) {
        return;
    }
    const std::string said = std::exchange(body_, {});
    const std::string line = harmony_call_line(*elsewhere_, said);
    elsewhere_.reset();
    // What no line means was the model working, as the filter has it too.
    speak(line.empty() ? said : line, !line.empty(), out);
}

std::string HarmonyMessages::offered(std::string_view to) const {
    if (starts(to, kFunctions)) {
        to.remove_prefix(kFunctions.size());
    }
    const auto found = std::find(reader_.functions.begin(), reader_.functions.end(), to);
    return found == reader_.functions.end() ? std::string() : *found;
}

std::string HarmonyMessages::flush() {
    std::string out;
    if (over_) {
        return out;
    }
    if (state_ == State::Header) {
        // Cut off inside a header, which is nothing said, unless it turns out
        // to have been words after all.
        const std::string written = std::exchange(held_, {});
        if (const Header header = read_header(written, /*whole=*/true); header.broken()) {
            speak(std::string_view(written).substr(header.words), header.answers(first_), out);
        }
    }
    settle(out);
    settle_aside(/*thinking=*/false, out);
    return out;
}

}  // namespace crucible
