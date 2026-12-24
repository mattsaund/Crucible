// SPDX-License-Identifier: MIT
//
// Finding what ends a turn, by rendering a conversation and looking.
//
// The template is a program, so it is run rather than read, as
// reasoning::from_template runs it: a question, an answer and another
// question, and what stands between the answer and the next question is how
// the turn ended. Only a marker counts, something in angle or square
// brackets. A template that puts a new line there, or "User: ", or nothing,
// has no end to look for, and its model stops at its vocabulary's.
//
// Two mistakes would each be worse than the one this mends.
//
// The first is ending a reply that has not ended. gpt-oss closes every
// message of a turn with <|end|>, its thinking among them, and Inkling's
// <|end_message|> and Nemotron's <SPECIAL_12> come between a sentence and the
// call after it. So the template is also asked to write a turn that thinks
// and one that calls a tool, and a marker found inside one of those is not an
// end. Nor is one token believed over a vocabulary that already ends this
// template's calls: Solar Open closes its thinking and its answers with the
// same <|end|> and does not show the first, and llama.cpp, which stops at the
// <|calls|> after a call, leaves <|end|> alone for that reason.
//
// The second is cutting off a reply about the marker. Ask a coding model for
// a function that writes ChatML and <|im_end|> belongs in the answer. A model
// that has the marker as a token says it with the token, so where the
// vocabulary has one, only that token ends the reply, and the letters of it
// are the model writing about it. That includes the token llama.cpp stops at
// already, which leaves nothing to do here for almost every model there is.
// Only where the vocabulary has no such token does the text end the reply,
// because there it is all the model has to end one with. Such a model asked
// about its own marker is cut off at it: nothing tells the two apart, and a
// reply that never ends is the worse of them. And only its own marker counts,
// never another family's.
#include "crucible/llm/turn_end.hpp"

#include <algorithm>
#include <cctype>
#include <exception>
#include <optional>
#include <utility>

#include <common/chat.h>
#include <llama.h>

namespace crucible {

bool TurnEnd::is(std::int32_t token) const {
    return std::find(tokens.begin(), tokens.end(), token) != tokens.end();
}

std::string ReplyText::feed(std::string_view piece) {
    if (harmony_) {
        pending_ += messages_.feed(piece);
    } else {
        pending_ += piece;
    }
    return stops_.feed(detail::take_complete_utf8(pending_));
}

std::string ReplyText::flush() {
    if (stops_.met()) {
        return {};
    }
    if (harmony_) {
        pending_ += messages_.flush();
    }
    return stops_.flush() + std::exchange(pending_, {});
}

namespace detail {
namespace {

/// The longest thing taken for a marker. Kimi's and DeepSeek's come to a
/// little over thirty bytes.
constexpr std::size_t kLongestMark = 64;

/// The words of the conversation the template is shown: ones no template
/// writes itself, and none that one would change.
constexpr const char* kQuestion = "firstquestion";
constexpr const char* kAnswer   = "givenanswer";
constexpr const char* kNext     = "nextquestion";
constexpr const char* kThought  = "giventhought";
constexpr const char* kTool     = "toolcalled";
constexpr const char* kArgument = "givenplace";

/// The marker `text` starts with, or an empty view. In brackets, with no
/// blank in it and at least two letters or a slash: "<s>" opens a turn in
/// some templates and strikes text out in HTML, and "[1]" is a footnote.
std::string_view mark_at_start(std::string_view text) {
    if (text.empty() || (text.front() != '<' && text.front() != '[')) {
        return {};
    }
    const char        close = text.front() == '<' ? '>' : ']';
    const std::size_t end   = text.substr(0, kLongestMark).find(close);
    if (end == std::string_view::npos) {
        return {};
    }
    const std::string_view mark    = text.substr(0, end + 1);
    int                    letters = 0;
    for (const char c : mark.substr(1, mark.size() - 2)) {
        const auto byte = static_cast<unsigned char>(c);
        if (std::isspace(byte) != 0 || c == text.front()) {
            return {};
        }
        // A byte of a character past ASCII counts as a letter, since
        // DeepSeek's markers are partly written in those.
        letters += c == '/' ? 2 : std::isalpha(byte) != 0 || byte >= 0x80 ? 1 : 0;
    }
    return letters >= 2 ? mark : std::string_view{};
}

std::string_view skip_blanks(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    return text;
}

/// What `text` has after the last `from`, up to the next `to`, or to its end
/// for none. Empty when either is not there.
std::string between(const std::string& text, std::string_view from, std::string_view to) {
    const std::size_t at = text.rfind(from);
    if (at == std::string::npos) {
        return {};
    }
    const std::size_t start = at + from.size();
    if (to.empty()) {
        return text.substr(start);
    }
    const std::size_t end = text.find(to, start);
    return end == std::string::npos ? std::string() : text.substr(start, end - start);
}

/// The markers `text` opens with that are not in `within`.
std::vector<std::string> ends_in(std::string_view text, const std::string& within) {
    std::vector<std::string> marks = opening_marks(text);
    marks.erase(std::remove_if(marks.begin(), marks.end(),
                               [&within](const std::string& mark) { return within.find(mark) != std::string::npos; }),
                marks.end());
    return marks;
}

common_chat_msg message(const char* role, const char* content) {
    common_chat_msg made;
    made.role    = role;
    made.content = content;
    return made;
}

/// `messages` as `templates` writes them, or nothing when it will not.
std::optional<common_chat_params> rendered(const common_chat_templates* templates,
                                           std::vector<common_chat_msg> messages, bool opening, bool calling) {
    common_chat_templates_inputs inputs;
    inputs.messages              = std::move(messages);
    inputs.add_generation_prompt = opening;
    inputs.reasoning_format      = COMMON_REASONING_FORMAT_AUTO;
    if (calling) {
        inputs.tools.push_back({kTool, "Look.", R"({"type":"object","properties":{"at":{"type":"string"}}})"});
    }
    try {
        return common_chat_templates_apply(templates, inputs);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

/// Whether the template says it can write a call.
bool writes_calls(const common_chat_templates* templates) {
    const common_json caps = common_chat_templates_get_caps(templates);
    return caps.contains("supports_tool_calls") && caps.at("supports_tool_calls").is_boolean()
        && caps.at("supports_tool_calls").get<bool>();
}

}  // namespace

std::vector<std::string> opening_marks(std::string_view text) {
    std::vector<std::string> marks;
    for (text = skip_blanks(text); !text.empty(); text = skip_blanks(text)) {
        const std::string_view mark = mark_at_start(text);
        if (mark.empty()) {
            break;
        }
        marks.emplace_back(mark);
        text.remove_prefix(mark.size());
    }
    return marks;
}

TemplateEnds ends_of(const std::string& source, const std::string& bos, const std::string& eos) {
    TemplateEnds ends;
    if (source.empty()) {
        return ends;   // llama.cpp takes no text to mean the model's own, and there is no model here
    }
    // From the text rather than the model. llama.cpp hands every special token
    // of a model's vocabulary round with each render of its template, and
    // Youtu-VL, with 150,000 of them for pictures, took a third of a second.
    common_chat_templates_ptr read;
    try {
        read = common_chat_templates_init(nullptr, source, bos, eos);
    } catch (const std::exception&) {
        return ends;
    }
    const common_chat_templates* templates = read.get();
    // Asked for a reply, for how one opens and what its thinking is written
    // between. A template that will not write even this says nothing.
    const std::optional<common_chat_params> asked =
        rendered(templates, {message("user", kQuestion)}, /*opening=*/true, /*calling=*/false);
    if (!asked) {
        return ends;
    }
    ends.read = true;

    // The end of a conversation, which some templates leave open for a reply
    // to go on from, and the end of a turn with another after it, which some
    // refuse to go without.
    std::vector<std::string> after;           // what each writes after the answer
    std::string              to_the_answer;   // and between the question and that
    for (const char* next : {static_cast<const char*>(nullptr), kNext}) {
        std::vector<common_chat_msg> talk{message("user", kQuestion), message("assistant", kAnswer)};
        if (next != nullptr) {
            talk.push_back(message("user", next));
        }
        if (const auto written = rendered(templates, std::move(talk), false, false)) {
            const std::string text = written->prompt.str();
            after.push_back(between(text, kAnswer, next != nullptr ? next : ""));
            to_the_answer = between(text, kQuestion, kAnswer);
        }
    }

    // What asking for a reply adds is how one opens. A ChatML that went round
    // with a few hundred fine-tunes closes the question only then, though, and
    // what it adds starts with the very marker being looked for.
    std::string                    opening = asked->generation_prompt;
    const std::vector<std::string> added   = opening_marks(opening);
    const std::vector<std::string> closed  = opening_marks(to_the_answer);
    if (added.size() > 1 && !closed.empty() && closed.front() == added.front()) {
        opening.erase(0, opening.find(added.front()) + added.front().size());
    }
    ends.within = opening + '\n' + asked->thinking_start_tag;
    for (const std::string& close : asked->thinking_end_tags) {
        ends.within += '\n' + close;
    }
    // And inside a turn, once it has thought, and once it has said something
    // before a call.
    common_chat_msg thought   = message("assistant", kAnswer);
    thought.reasoning_content = kThought;
    if (const auto written = rendered(templates, {message("user", kQuestion), thought}, false, false)) {
        ends.within += '\n' + between(written->prompt.str(), kThought, kAnswer);
    }
    if (writes_calls(templates)) {
        common_chat_msg called = message("assistant", kAnswer);
        called.tool_calls.push_back({kTool, std::string(R"({"at":")") + kArgument + "\"}", "call00001"});
        if (const auto written = rendered(templates, {message("user", kQuestion), called}, false, true)) {
            const std::string text = written->prompt.str();
            ends.within += '\n' + between(text, kAnswer, kTool);
            ends.after_a_call = between(text, kArgument, "");
        }
    }

    for (const std::string& text : after) {
        ends.runs.push_back(ends_in(text, ends.within));
    }
    return ends;
}

std::vector<std::string> ends_written_by(const ConversationWriter& written, const std::string& within) {
    const std::vector<ChatMessage> talk{{"user", kQuestion}, {"assistant", kAnswer}, {"user", kNext}};
    // How a reply opens: what asking for one adds to the question.
    const std::vector<ChatMessage> question{talk.front()};
    const std::string              asked   = written(question, true);
    const std::string              closed  = written(question, false);
    const std::string              opening = asked.compare(0, closed.size(), closed) == 0 ? asked.substr(closed.size())
                                                                                         : asked;
    return ends_in(between(written(talk, false), kAnswer, kNext), within + '\n' + opening);
}

}  // namespace detail

TurnEnd turn_end_of(const llama_model* model, const ConversationWriter& written) {
    const llama_vocab* vocab  = llama_model_get_vocab(model);
    const char*        source = llama_model_chat_template(model, nullptr);
    const auto spelled = [vocab](llama_token token) {
        return token == LLAMA_TOKEN_NULL ? std::string() : common_token_to_piece(vocab, token, /*special=*/true);
    };
    // ChatML for a model with no template, as format_chat and llama.cpp both
    // have it.
    const detail::TemplateEnds own = detail::ends_of(source != nullptr ? source : "chatml",
                                                     spelled(llama_vocab_bos(vocab)), spelled(llama_vocab_eos(vocab)));
    std::vector<std::vector<std::string>> runs = own.runs;
    if (written) {
        runs.push_back(detail::ends_written_by(written, own.within));
    }

    const auto tokens_of = [vocab](const std::string& text) -> std::vector<llama_token> {
        try {
            return common_tokenize(vocab, text, /*add_special=*/false, /*parse_special=*/true);
        } catch (const std::exception&) {
            return {};   // it cannot even spell it, so it has no token for it
        }
    };
    const auto stops_in = [vocab, &tokens_of](const std::string& text) {
        const std::vector<llama_token> tokens = tokens_of(text);
        return std::any_of(tokens.begin(), tokens.end(),
                           [vocab](llama_token token) { return llama_vocab_is_eog(vocab, token); });
    };
    // Whether one token may be believed over the vocabulary, which says a
    // reply goes on after it.
    const bool believed = own.read && !stops_in(own.after_a_call);
    TurnEnd end;
    for (const std::vector<std::string>& run : runs) {
        if (run.empty()) {
            continue;
        }
        // The first is what comes right after the message, and it decides.
        const std::string&             mark   = run.front();
        const std::vector<llama_token> tokens = tokens_of(mark);
        if (tokens.size() != 1) {
            if (std::find(end.texts.begin(), end.texts.end(), mark) == end.texts.end()) {
                end.texts.push_back(mark);
            }
            continue;
        }
        // One token. Nothing to add when a reply ends at it, or at one that
        // comes after it: Command R writes <|END_RESPONSE|> and then its end
        // of turn, and is let write both.
        if (believed && std::none_of(run.begin(), run.end(), stops_in) && !end.is(tokens.front())) {
            end.tokens.push_back(tokens.front());
        }
    }
    return end;
}

}  // namespace crucible
