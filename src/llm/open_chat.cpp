// SPDX-License-Identifier: MIT
//
// The API server's chat and embeddings, for a model on this machine. See
// open_chat.hpp for what a conversation in OpenAI's shape is, and why it goes
// through the model's own template.
//
// The chat is llama-server's: the template renders the conversation and its
// tools, the parser that goes with it reads the answer back as it comes --
// reasoning, content, calls -- and the plan the template makes holds the
// answer to a grammar where it must be held. All three are llama.cpp's
// `common`, compiled in (see cmake/CrucibleDependencies.cmake). What is
// Crucible's is the rest: the sampling (sample_shaped), the context the
// prompt is read into, which is the one the chat keeps its cache in, and the
// pictures, which go through the projector as chat_with_pictures sends them.
#include "crucible/llm/loaded_model.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <exception>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <utility>

#include <common/chat.h>
#include <common/json-schema-to-grammar.h>
#include <common/peg-parser.h>
#include <llama.h>

#if defined(CRUCIBLE_HAS_MTMD)
#include <mtmd.h>
#endif

#include "crucible/llm/bare_calls.hpp"
#include "crucible/llm/decode.hpp"
#include "crucible/llm/harmony.hpp"
#include "crucible/llm/response_filter.hpp"
#include "crucible/llm/sampling.hpp"
#include "crucible/llm/turn_end.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/text.hpp"

namespace crucible {
namespace {

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

/// What a picture left out of the prompt is called in its place, as
/// chat_with_pictures calls one.
constexpr const char* kLeftOut = "[a picture from earlier, left out]";

/// How many texts embed() reads in one decode, each a sequence of its own.
constexpr int kEmbedAtOnce = 32;

/// The longest text embed() reads, in tokens. See embed.
constexpr int kEmbedLongest = 8192;

/// A token's text. A special token is its text when `special`, and nothing
/// otherwise, as the chat's own sampling writes one.
std::string piece_of(const llama_vocab* vocab, llama_token token, bool special) {
    std::string piece(16, '\0');
    int written = llama_token_to_piece(vocab, token, piece.data(), static_cast<int32_t>(piece.size()), 0, special);
    if (written < 0) {
        piece.resize(static_cast<std::size_t>(-written));
        written = llama_token_to_piece(vocab, token, piece.data(), static_cast<int32_t>(piece.size()), 0, special);
    }
    piece.resize(written > 0 ? static_cast<std::size_t>(written) : 0);
    return piece;
}

/// The grammar gpt-oss's whole reply is held to, with `opening` written
/// already. Empty when there is none that takes it, which leaves the reply to
/// what the session hands out.
std::string whole_reply(const common_chat_session& session, const llama_vocab* vocab, const std::string& opening) {
    try {
        std::string grammar = harmony_grammar(build_grammar(
            [&session](const common_grammar_builder& builder) { session.parser().build_grammar(builder, /*lazy=*/false); }));
        llama_sampler* reads = grammar.empty() ? nullptr : llama_sampler_init_grammar(vocab, grammar.c_str(), "root");
        if (reads == nullptr) {
            return {};
        }
        bool taken = true;
        for (const llama_token token : common_tokenize(vocab, opening, false, true)) {
            llama_token_data       one{token, 1.0F, 0.0F};
            llama_token_data_array asked{&one, 1, -1, false};
            llama_sampler_apply(reads, &asked);
            taken = std::isfinite(one.logit);
            if (!taken) {
                break;
            }
            llama_sampler_accept(reads, token);
        }
        llama_sampler_free(reads);
        return taken ? grammar : std::string();
    } catch (const std::exception&) {
        return {};
    }
}

/// `text` with every character a regular expression reads as more than
/// itself escaped: a trigger word, matched as the words it is.
std::string regex_escaped(const std::string& text) {
    std::string out;
    for (const char c : text) {
        if (c != '\0' && std::strchr(".^$|()*+?[]{}\\", c) != nullptr) {
            out += '\\';
        }
        out += c;
    }
    return out;
}

/// Whether `text` ends on a whole character, not partway through one.
bool whole_characters(const std::string& text) {
    std::string rest = text;
    detail::take_complete_utf8(rest);
    return rest.empty();
}

/// Whether `tag` ends somewhere in the last `added` bytes of `text`.
bool arrived(const std::string& text, std::size_t added, const std::string& tag) {
    if (tag.empty() || text.size() < tag.size()) {
        return false;
    }
    const std::size_t from = text.size() > added + tag.size() ? text.size() - added - tag.size() : 0;
    return text.find(tag, from) != std::string::npos;
}

/// What has been handed on of an answer, given the answer as the parser
/// reads it each time more of it comes: llama-server's deltas, worked out
/// the way it works them out.
class Handing {
public:
    explicit Handing(const OpenChatSink& sink) : sink_(sink) { shown_.role = "assistant"; }

    /// A thinking block has closed, though none of it may have been read as
    /// reasoning: an empty one, or one the prompt closed (see
    /// LoadedModel::open_chat).
    void thought() { thought_ = true; }

    /// The answer so far is `now`: what is new of it goes to the sink.
    /// `last` once nothing more is coming.
    void update(common_chat_msg now, bool last) {
        // The content from its first word when it follows a thinking block:
        // a model puts a line or two between its thinking and its answer,
        // and a client shows the content as it comes, blank lines first.
        // Settled before any of it goes out, and taken off every reading
        // after alike, so each is still the one before and more.
        trimming_ = trimming_ || (shown_.content.empty() && (thought_ || !now.reasoning_content.empty()));
        if (trimming_) {
            now.content.erase(0, std::min(now.content.find_first_not_of(" \t\r\n"), now.content.size()));
        }
        now.set_tool_call_ids(ids_, detail::new_call_id);
        std::vector<common_chat_msg_diff> diffs;
        try {
            diffs = common_chat_msg_diff::compute_diffs(shown_, now);
        } catch (const std::exception&) {
            return;   // a reading that takes back what was handed on: the next one will not
        }
        shown_ = std::move(now);
        for (common_chat_msg_diff& diff : diffs) {
            // A call's name goes out once, whole: held until its arguments
            // start or the answer ends, since a name read partway is a
            // prefix of what it will be, and a client puts the pieces of a
            // name together as it does the arguments.
            for (std::size_t i = 0; i < shown_.tool_calls.size(); ++i) {
                if (said_.count(i) == 0 && !shown_.tool_calls[i].name.empty()
                    && (diff.tool_call_index != i || !diff.tool_call_delta.arguments.empty())) {
                    begin(i, {});
                }
            }
            if (diff.tool_call_index == std::string::npos) {
                OpenChatDelta delta;
                delta.reasoning = std::move(diff.reasoning_content_delta);
                delta.content   = std::move(diff.content_delta);
                if (!delta.reasoning.empty() || !delta.content.empty()) {
                    give(delta);
                }
                continue;
            }
            const std::size_t i = diff.tool_call_index;
            if (said_.count(i) != 0) {
                if (!diff.tool_call_delta.arguments.empty()) {
                    OpenChatDelta delta;
                    delta.call           = static_cast<int>(i);
                    delta.tool.arguments = std::move(diff.tool_call_delta.arguments);
                    give(delta);
                }
            } else if (!diff.tool_call_delta.arguments.empty() || last) {
                begin(i, std::move(diff.tool_call_delta.arguments));
            }
        }
        if (last) {
            for (std::size_t i = 0; i < shown_.tool_calls.size(); ++i) {
                if (said_.count(i) == 0 && !shown_.tool_calls[i].name.empty()) {
                    begin(i, {});
                }
            }
        }
    }

    const common_chat_msg& shown() const { return shown_; }

private:
    void begin(std::size_t i, std::string arguments) {
        said_.insert(i);
        OpenChatDelta delta;
        delta.call           = static_cast<int>(i);
        delta.tool.id        = shown_.tool_calls[i].id;
        delta.tool.name      = shown_.tool_calls[i].name;
        delta.tool.arguments = std::move(arguments);
        give(delta);
    }

    void give(const OpenChatDelta& delta) const {
        if (sink_.on_delta) {
            sink_.on_delta(delta);
        }
    }

    const OpenChatSink&      sink_;
    common_chat_msg          shown_;
    std::vector<std::string> ids_;     ///< each call's id, by its place in the answer
    std::set<std::size_t>    said_;    ///< the calls whose id and name have gone out
    bool                     thought_  = false;
    bool                     trimming_ = false;   ///< the content's leading blanks are not the answer
};

}  // namespace

namespace detail {

std::string template_said(std::string_view what, bool* raised) {
    std::string_view said;
    if (const auto at = what.rfind("\nError: ");
        at != std::string_view::npos && what.find("While executing ") != std::string_view::npos) {
        said = what.substr(at + 8);   // a run's error, after the source it quotes
    } else if (what.rfind("\nError executing ", 0) == 0) {
        const auto colon = what.find(": ");
        said = colon == std::string_view::npos ? std::string_view() : what.substr(colon + 2);
    } else if (what.rfind("parser: ", 0) == 0 || what.rfind("lexer: ", 0) == 0) {
        said = what.substr(0, what.find('\n'));   // a reading's error, before the source it quotes
        said.remove_prefix(said.find(": ") + 2);
    } else {
        return {};
    }
    constexpr std::string_view kRaised = "Jinja Exception: ";
    if (raised != nullptr) {
        *raised = said.rfind(kRaised, 0) == 0;
    }
    for (const std::string_view tag : {kRaised, std::string_view("Parser Error: ")}) {
        if (said.rfind(tag, 0) == 0) {
            said.remove_prefix(tag.size());
        }
    }
    while (!said.empty() && std::isspace(static_cast<unsigned char>(said.front())) != 0) {
        said.remove_prefix(1);
    }
    while (!said.empty() && std::isspace(static_cast<unsigned char>(said.back())) != 0) {
        said.remove_suffix(1);
    }
    return std::string(said);
}

namespace {

/// An exception's reason: in a template's own words where it is a
/// template's, and nothing where it says only what type it is.
std::string reason_of(const std::exception& e) {
    std::string said = template_said(e.what());
    if (said.empty() && std::string_view(e.what()) != "std::exception") {
        said = e.what();
    }
    return said;
}

}  // namespace

std::string why_unreadable(const std::string& source) {
    try {
        const common_chat_template read(source, "", "");
    } catch (const std::exception& e) {
        return reason_of(e);
    }
    return {};
}

bool inside_thinking(const std::string& opening, const std::string& open, const std::vector<std::string>& closes) {
    const std::size_t at = open.empty() ? std::string::npos : opening.rfind(open);
    if (at == std::string::npos) {
        return false;
    }
    return std::none_of(closes.begin(), closes.end(), [&](const std::string& close) {
        return !close.empty() && opening.find(close, at + open.size()) != std::string::npos;
    });
}

}  // namespace detail

namespace {

/// Tell a template how hard to think, in the variables it reads: the level
/// `profile` takes nearest `effort`, since a template can refuse the rest
/// outright (Qwen 3.8's takes low, medium and xhigh, and raises on max), or to
/// leave its thinking out, for "none" and for `thinking` "off". True when it
/// is to be left out.
bool tell(common_chat_templates_inputs& inputs, const reasoning::Profile& profile, std::string_view effort,
          std::string_view thinking) {
    const bool none = effort == "none" || thinking == "off";
    if (none && profile.thinking != reasoning::Thinking::Always) {
        // Read by a template that can leave its thinking out (Qwen3's writes
        // an empty block), and by one that takes "none" as its effort
        // (Inkling 2 Mini's). One that opens a block whatever it is told has
        // it shut after the prompt instead: see `closing` in open_chat.
        inputs.enable_thinking = false;
        if (profile.off_is_none) {
            inputs.chat_template_kwargs["reasoning_effort"] = nlohmann::json("none").dump();
        }
    } else if (const std::string level = reasoning::nearest(profile.levels, effort); !level.empty()) {
        // The template's own variable, which gpt-oss's writes into its
        // system message.
        inputs.chat_template_kwargs["reasoning_effort"] = nlohmann::json(level).dump();
    }
    return none;
}

/// `messages`, of words alone, as a template is given them, and a reply opened
/// at the end or not.
common_chat_templates_inputs conversation(const std::vector<ChatMessage>& messages, bool opening = true) {
    common_chat_templates_inputs inputs;
    for (const ChatMessage& message : messages) {
        common_chat_msg one;
        one.role    = message.role;
        one.content = message.content;
        inputs.messages.push_back(std::move(one));
    }
    inputs.add_generation_prompt = opening;
    inputs.reasoning_format      = COMMON_REASONING_FORMAT_AUTO;
    return inputs;
}

/// `messages` as `templates` writes them, told as `tell` says. See
/// detail::told_prompt.
std::string told(const common_chat_templates* templates, const reasoning::Profile& profile,
                 const std::vector<ChatMessage>& messages, std::string_view effort, std::string_view thinking,
                 std::string& opened, bool opening = true) {
    opened.clear();
    common_chat_templates_inputs inputs = conversation(messages, opening);
    const bool                   none   = tell(inputs, profile, effort, thinking);
    try {
        const common_chat_params made   = common_chat_templates_apply(templates, inputs);
        std::string              prompt = made.prompt.str();
        if (opening && !made.thinking_end_tags.empty()
            && detail::inside_thinking(made.generation_prompt, made.thinking_start_tag, made.thinking_end_tags)) {
            if (none) {
                prompt += made.thinking_end_tags.front();
            } else {
                opened = made.thinking_start_tag;
            }
        }
        return prompt;
    } catch (const std::exception&) {
        return {};
    }
}

/// Whether only `templates` can write a conversation for the model they are
/// of, or only their reader can tell its thinking from its answer. `listed`
/// when llama.cpp's list of formats has the one they write. See
/// LoadedModel::by_its_template.
bool only_theirs(const common_chat_templates* templates, bool listed) {
    if (templates == nullptr) {
        return false;
    }
    try {
        const common_chat_params made = common_chat_templates_apply(templates, conversation({{"user", "Hello"}}));
        const std::string        mark = format::trim(made.thinking_start_tag);
        return !listed || (!mark.empty() && !ResponseFilter::knows(mark));
    } catch (const std::exception&) {
        return false;   // not even that much of a conversation, so neither can they
    }
}

/// `reply`, all of one, as `session` reads it: its thinking and its answer.
ResponseFilter::Piece read_whole(common_chat_session& session, const llama_vocab* vocab, const std::string& reply) {
    ResponseFilter::Piece piece;
    const auto            take = [&piece](const common_chat_msg& read) {
        piece.reasoning = read.reasoning_content;
        piece.answer    = read.content;
    };
    try {
        take(session.feed(common_chat_input_tokenize(vocab, reply)));
        take(session.finish());
    } catch (const std::exception&) {
        // One cut off by its limit ends in no shape the reader knows as a
        // whole reply. What it made of it as one still being written stands.
    }
    if (piece.reasoning.empty() && piece.answer.empty()) {
        ResponseFilter filter;
        piece = filter.feed(reply);
        const ResponseFilter::Piece rest = filter.flush();
        piece.reasoning += rest.reasoning;
        piece.answer += rest.answer;
    }
    return piece;
}

}  // namespace

namespace detail {

bool goes_by_its_template(const std::string& source) {
    if (source.empty() || is_harmony(source)) {
        return false;   // llama.cpp takes no text to mean the model's own, and there is no model here
    }
    try {
        return only_theirs(common_chat_templates_init(nullptr, source, "", "").get(), listed_format(source.c_str()));
    } catch (const std::exception&) {
        return false;
    }
}

std::string told_prompt(const std::string& source, const std::vector<ChatMessage>& messages, std::string_view effort,
                        std::string_view thinking, std::string* opened) {
    common_chat_templates_ptr templates;
    try {
        templates = common_chat_templates_init(nullptr, source, "", "");
    } catch (const std::exception&) {
        return {};
    }
    std::string       tag;
    const std::string prompt = templates ? told(templates.get(), reasoning::from_template(source), messages, effort,
                                                thinking, tag)
                                         : std::string();
    if (opened != nullptr) {
        *opened = tag;
    }
    return prompt;
}

}  // namespace detail

nlohmann::json open_message(const ChatMessage& message, std::vector<ChatImage>& images) {
    if (message.images.empty()) {
        return nlohmann::json{{"role", message.role}, {"content", message.content}};
    }
    nlohmann::json parts = nlohmann::json::array();
    for (const ChatImage& image : message.images) {
        parts.push_back(nlohmann::json{{"type", "media_marker"}});
        images.push_back(image);
    }
    parts.push_back(nlohmann::json{{"type", "text"}, {"text", message.content}});
    return nlohmann::json{{"role", message.role}, {"content", std::move(parts)}};
}

std::optional<ChatResult> LoadedModel::chat_as_told(const ChatRequest& request, const ChatSink& sink) {
    OpenChat asked;
    for (const ChatMessage& message : request.messages) {
        // A model that reads no pictures is asked in the words alone, which
        // say what they were.
        asked.messages.push_back(sees_images() ? open_message(message, asked.images)
                                               : nlohmann::json{{"role", message.role}, {"content", message.content}});
    }
    asked.effort      = std::string(request.effort);
    asked.thinking    = std::string(request.thinking);
    asked.reads_lines = true;
    asked.passing     = request.passing;
    asked.params      = request.params;
    OpenChatSink to;
    to.cancel     = sink.cancel;
    to.on_reading = sink.on_reading;
    to.on_delta   = [&sink](const OpenChatDelta& delta) {
        if (!delta.reasoning.empty() && sink.on_reasoning) {
            sink.on_reasoning(delta.reasoning);
        }
        if (!delta.content.empty() && sink.on_text) {
            sink.on_text(delta.content);
        }
    };
    const OpenChatResult answered = open_chat(asked, to);
    if (answered.refused || answered.untemplated) {
        return std::nullopt;
    }
    ChatResult result;
    result.stats    = answered.stats;
    result.error    = answered.error;
    result.too_long = answered.too_long;
    return result;
}

LoadedModel::Question LoadedModel::question(const std::vector<ChatMessage>& messages, const std::string& effort) {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    Question                     made;
    std::string                  why;
    const reasoning::Profile     profile   = reasoning();
    const std::string            level     = reasoning::nearest(profile.levels, effort);
    const common_chat_templates* templates = chat_templates(why);
    if (by_its_template()) {
        common_chat_templates_inputs inputs = conversation(messages);
        const bool                   none   = tell(inputs, profile, effort, {});
        try {
            const llama_vocab* vocab   = llama_model_get_vocab(model_);
            const auto         session = std::make_shared<common_chat_session>(templates, vocab, inputs);
            // A thinking block it opens whatever it is told is shut after the
            // prompt, and read as though the model had shut it: see `closing`
            // in open_chat.
            std::string closing;
            if (none && !session->thinking_end_tags().empty()
                && detail::inside_thinking(session->generation_prompt(), session->thinking_start_tag(),
                                           session->thinking_end_tags())) {
                closing = session->thinking_end_tags().front();
            }
            common_params_sampling sampling;
            session->apply_sampling(sampling);
            made.shown.assign(sampling.preserved_tokens.begin(), sampling.preserved_tokens.end());
            made.prompt = session->prompt().str() + closing;
            made.read   = [session, vocab, closing](const std::string& reply) {
                return read_whole(*session, vocab, closing + reply);
            };
            return made;
        } catch (const std::exception&) {
            made = Question{};   // it will not write this one
        }
    }
    if (level.empty()) {
        made.prompt = format_chat(messages, /*add_assistant_prefix=*/true);
        return made;
    }
    // gpt-oss reads its effort from the system message as well, and has been
    // asked there for as long as the Bench's board has had results: written
    // its own way now, a new result could not stand beside an old one. No
    // other template reads the line, so those are told in their own variable.
    const char* source = llama_model_chat_template(model_, nullptr);
    if (templates != nullptr && source != nullptr && !detail::is_harmony(source)) {
        made.prompt = told(templates, profile, messages, level, {}, made.opened);
    }
    if (made.prompt.empty()) {
        made.prompt = format_chat(detail::with_effort(messages, level), /*add_assistant_prefix=*/true);
    }
    return made;
}

bool LoadedModel::by_its_template() const {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    if (!by_its_template_) {
        std::string why;
        const char* source = llama_model_chat_template(model_, nullptr);
        by_its_template_   = source != nullptr && *source != '\0' && !detail::is_harmony(source)
                          && only_theirs(chat_templates(why), detail::listed_format(source));
    }
    return *by_its_template_;
}

std::string LoadedModel::in_its_template(const std::vector<ChatMessage>& messages, bool opening) const {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    const llama_vocab* vocab   = llama_model_get_vocab(model_);
    const auto         spelled = [vocab](llama_token token) {
        return token == LLAMA_TOKEN_NULL ? std::string() : piece_of(vocab, token, true);
    };
    const std::string first = spelled(llama_vocab_bos(vocab));
    if (!writer_tried_) {
        writer_tried_ = true;
        try {
            // No text would be taken to mean the model's own, and none is given.
            if (const char* source = llama_model_chat_template(model_, nullptr); source != nullptr && *source != '\0') {
                common_chat_templates_ptr made =
                    common_chat_templates_init(nullptr, source, first, spelled(llama_vocab_eos(vocab)));
                writer_ = std::shared_ptr<common_chat_templates>(made.release(), common_chat_templates_free);
            }
        } catch (const std::exception&) {
            // One that cannot be read writes nothing.
        }
    }
    if (writer_ == nullptr) {
        return {};
    }
    std::string opened;
    std::string written = told(writer_.get(), reasoning(), messages, {}, "off", opened, opening);
    // Where the vocabulary puts the first token of a text there itself, a
    // template that writes it too would have it twice.
    if (llama_vocab_get_add_bos(vocab) && !first.empty() && written.compare(0, first.size(), first) == 0) {
        written.erase(0, first.size());
    }
    return written;
}

const common_chat_templates* LoadedModel::chat_templates(std::string& error) const {
    if (!templates_tried_) {
        templates_tried_ = true;
        try {
            common_chat_templates_ptr made = common_chat_templates_init(model_, "");
            templates_ = std::shared_ptr<common_chat_templates>(made.release(), common_chat_templates_free);
        } catch (const std::exception& e) {
            // llama.cpp passes on what it caught as a bare std::exception,
            // which says only that, so the template is read again here for
            // the reason itself.
            const char* source = llama_model_chat_template(model_, nullptr);
            templates_error_   = source != nullptr ? detail::why_unreadable(source) : std::string();
            if (templates_error_.empty()) {
                templates_error_ = detail::reason_of(e);
            }
        }
    }
    error = templates_error_;
    return templates_.get();
}

namespace {

/// "auto", "none" or "required", the three a request comes down to by here
/// (see serve/server.cpp). Read here and not by llama.cpp's function for it,
/// which takes other things from one version to the next, where these values
/// stay: a runtime with a newer llama.cpp is built from this same source.
common_chat_tool_choice tool_choice_of(const std::string& said) {
    if (said == "required") {
        return COMMON_CHAT_TOOL_CHOICE_REQUIRED;
    }
    if (said == "none") {
        return COMMON_CHAT_TOOL_CHOICE_NONE;
    }
    if (said != "auto") {
        throw std::invalid_argument("Invalid tool_choice: " + said);
    }
    return COMMON_CHAT_TOOL_CHOICE_AUTO;
}

/// Whether a chat template says it can do `what`, one of the capabilities
/// llama.cpp reads off it ("supports_tools" and the like).
bool template_can(const common_chat_templates* templates, const char* what) {
    const common_json caps = common_chat_templates_get_caps(templates);
    return caps.contains(what) && caps.at(what).is_boolean() && caps.at(what).get<bool>();
}

/// Whether a chat template writes a tool, and a call made to one, into what it
/// makes of a conversation that has both.
bool writes_tools(const common_chat_templates* templates) {
    common_chat_msg ask;
    ask.role    = "user";
    ask.content = "Hello";
    common_chat_msg call;
    call.role = "assistant";
    call.tool_calls.push_back({"the_call", R"({"path":"a.txt"})", "call00001"});
    common_chat_templates_inputs inputs;
    inputs.messages = {ask, call, ask};
    inputs.tools.push_back({"the_tool", "What it does",
                            R"({"type":"object","properties":{"path":{"type":"string","description":"A file"}},"required":["path"]})"});
    const std::string written = common_chat_templates_apply(templates, inputs).prompt.str();
    return written.find("the_tool") != std::string::npos && written.find("the_call") != std::string::npos;
}

}  // namespace

std::string detail::does_not_fit(int context, int asked) {
    return "This model's context is " + std::to_string(context) + " tokens, and the request is " + std::to_string(asked);
}

bool detail::speaks_tools(const std::string& source) {
    if (source.empty()) {
        return false;   // llama.cpp takes no text to mean the model's own, and there is no model here
    }
    try {
        const common_chat_templates_ptr templates = common_chat_templates_init(nullptr, source, "", "");
        if (templates == nullptr) {
            return false;
        }
        if (template_can(templates.get(), "supports_tools")
            && (template_can(templates.get(), "supports_tool_calls") || leaves_calls_out(source))) {
            return true;
        }
        // llama.cpp finds that out with messages that are strings. A template
        // that reads a message as a list of parts and nothing else, as those
        // in LiteRT's files do, fails there whatever it writes.
        return template_can(templates.get(), "supports_typed_content")
            && !template_can(templates.get(), "supports_string_content") && writes_tools(templates.get());
    } catch (const std::exception&) {
        return false;
    }
}

bool detail::turns_questions_down(std::string_view source) {
    return source.find("List of tools: [") != std::string_view::npos;
}

bool detail::leaves_calls_out(std::string_view source) {
    return source.find("List of tools: [") != std::string_view::npos && source.find("tool_calls") == std::string_view::npos;
}

namespace {

/// A value of a call's arguments as Python writes it, which is how LFM does.
std::string in_python(const nlohmann::ordered_json& value) {
    if (value.is_boolean()) {
        return value.get<bool>() ? "True" : "False";
    }
    if (value.is_null()) {
        return "None";
    }
    if (!value.is_string()) {
        return value.dump();
    }
    std::string out = "'";
    for (const char c : value.get_ref<const std::string&>()) {
        if (c == '\n' || c == '\r') {
            out += c == '\n' ? "\\n" : "\\r";
        } else {
            out += c == '\\' || c == '\'' ? "\\" : "";
            out += c;
        }
    }
    return out + "'";
}

}  // namespace

nlohmann::json detail::with_calls_in_words(nlohmann::json messages) {
    for (nlohmann::json& message : messages) {
        const auto calls = message.find("tool_calls");
        if (calls == message.end() || !calls->is_array() || calls->empty()) {
            continue;
        }
        std::string written;
        for (const nlohmann::json& call : *calls) {
            const nlohmann::json function  = call.value("function", nlohmann::json::object());
            const std::string    arguments = function.value("arguments", std::string());
            const auto           given     = nlohmann::ordered_json::parse(arguments, nullptr, /*allow_exceptions=*/false);
            written += (written.empty() ? "" : ", ") + function.value("name", std::string()) + "(";
            if (given.is_object()) {
                for (auto at = given.begin(); at != given.end(); ++at) {
                    written += (at == given.begin() ? "" : ", ") + at.key() + "=" + in_python(at.value());
                }
            }
            written += ")";
        }
        written = "<|tool_call_start|>[" + written + "]<|tool_call_end|>";
        nlohmann::json& content = message["content"];
        if (content.is_array()) {
            content.push_back({{"type", "text"}, {"text", written}});
        } else {
            content = (content.is_string() ? content.get<std::string>() : std::string()) + written;
        }
        message.erase("tool_calls");
    }
    return messages;
}

std::string detail::new_call_id() {
    static constexpr char kLetters[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    thread_local std::mt19937_64 dice{std::random_device{}()};
    std::string id = "call_";
    for (int i = 0; i < 24; ++i) {
        id += kLetters[dice() % (sizeof(kLetters) - 1)];
    }
    return id;
}

OpenChatResult ChatModel::open_chat(const OpenChat&, const OpenChatSink&) {
    OpenChatResult result;
    result.refused = true;
    result.error   = "This model takes no tools";
    return result;
}

bool LoadedModel::speaks_tools() {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    std::string                  why;
    const common_chat_templates* templates = chat_templates(why);
    if (templates == nullptr) {
        return false;
    }
    const char* source = llama_model_chat_template(model_, nullptr);
    return template_can(templates, "supports_tools")
        && (template_can(templates, "supports_tool_calls") || (source != nullptr && detail::leaves_calls_out(source)));
}

bool LoadedModel::tools_for_work_only() {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    const char* source = llama_model_chat_template(model_, nullptr);
    return source != nullptr && detail::turns_questions_down(source);
}

OpenChatResult LoadedModel::open_chat(const OpenChat& request, const OpenChatSink& sink) {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    OpenChatResult result;
    const auto refused = [&result](std::string why) {
        result.error   = std::move(why);
        result.refused = true;
        return result;
    };
    if (!request.images.empty() && !sees_images()) {
        return refused("This model reads no pictures: no projector (an mmproj file) was found beside it");
    }
    std::string why;
    const common_chat_templates* templates = chat_templates(why);
    if (templates == nullptr) {
        result.untemplated = true;
        return refused(why.empty() ? std::string("This model's chat template could not be read")
                                   : "This model's chat template could not be read: " + why);
    }
    const llama_vocab* vocab = llama_model_get_vocab(model_);

    // What the request asks, read as llama-server reads it.
    common_chat_templates_inputs inputs;
    try {
        // Tools the model may not call are not shown it: a small model shown
        // a tool calls it, whatever it was told, and the call would come back
        // as words.
        if ((!request.tools.is_null() || !request.tools_text.empty()) && request.tool_choice != "none") {
            inputs.tools = common_chat_tools_parse_oaicompat(
                common_json::parse(request.tools_text.empty() ? request.tools.dump() : request.tools_text));
        }
        inputs.tool_choice = tool_choice_of(request.tool_choice);
        inputs.parallel_tool_calls = request.parallel_tool_calls.value_or(
            template_can(templates, "supports_parallel_tool_calls"));
    } catch (const std::exception& e) {
        return refused(e.what());
    }
    inputs.json_schema      = request.schema;
    inputs.reasoning_format = COMMON_REASONING_FORMAT_AUTO;
    const bool no_think     = tell(inputs, reasoning(), request.effort, request.thinking);
    const char*            own    = llama_model_chat_template(model_, nullptr);
    const std::string_view source = own != nullptr ? own : "";
    if (source.find(detail::kToolsInQuestion) != std::string_view::npos) {
        inputs.chat_template_kwargs[detail::kToolsInQuestion] = "false";
    }
    const bool in_words = detail::leaves_calls_out(source);

    // The pictures' bytes, and which message each came with: a picture's
    // place is its part of the message, in the order the parts come.
    std::vector<std::string> blobs;
    std::vector<std::size_t> owners;
    for (const ChatImage& image : request.images) {
        std::string bytes;
        if (!format::from_base64(image.data, bytes) || bytes.empty()) {
            return refused("A picture is not base64");
        }
        blobs.push_back(std::move(bytes));
    }
    for (std::size_t m = 0; m < request.messages.size(); ++m) {
        const auto content = request.messages[m].find("content");
        if (content == request.messages[m].end() || !content->is_array()) {
            continue;
        }
        for (const nlohmann::json& part : *content) {
            if (part.is_object() && part.value("type", std::string()) == "media_marker") {
                owners.push_back(m);
            }
        }
    }
    if (owners.size() != blobs.size()) {
        return refused("The pictures and their places in the messages do not agree");
    }
#if defined(CRUCIBLE_HAS_MTMD)
    const std::string marker = blobs.empty() ? std::string() : std::string(mtmd_default_marker());
#else
    const std::string marker;
#endif

    // The conversation, rendered: a marker where each picture from `first`
    // on goes, and a word in place of each one before it. Rendered again for
    // each `first` read_pictures tries, and the session of the last one kept
    // to read the answer with -- the parser and the grammar are the same for
    // all of them.
    std::optional<common_chat_session> session;
    std::string                        failed;
    // A thinking block the template opens at the start of the reply though
    // none was asked for, closed with its own end tag after the prompt:
    // LFM2.5's template opens one whatever enable_thinking says. Shut as a
    // template that reads the flag shuts it, so the model answers at once
    // rather than thinking where nobody asked it to. Empty when there is
    // nothing to close.
    std::string closing;
    const auto render = [&](std::size_t first) -> std::string {
        nlohmann::json messages = in_words ? detail::with_calls_in_words(request.messages) : request.messages;
        std::size_t    picture  = 0;
        for (nlohmann::json& message : messages) {
            const auto content = message.find("content");
            if (content == message.end() || !content->is_array()) {
                continue;
            }
            for (nlohmann::json& part : *content) {
                if (!part.is_object() || part.value("type", std::string()) != "media_marker") {
                    continue;
                }
                part = picture >= first ? nlohmann::json{{"type", "media_marker"}, {"text", marker}}
                                        : nlohmann::json{{"type", "text"}, {"text", kLeftOut}};
                ++picture;
            }
        }
        try {
            inputs.messages = common_chat_msgs_parse_oaicompat(
                common_json::parse(messages.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)));
            session.emplace(templates, vocab, inputs);
            const std::string written = session->prompt().str();
            if (!request.must_call.empty()) {
                common_chat_templates_inputs held = inputs;
                held.tools.erase(std::remove_if(held.tools.begin(), held.tools.end(),
                                                [&](const common_chat_tool& tool) {
                                                    return tool.name != request.must_call;
                                                }),
                                 held.tools.end());
                if (!held.tools.empty()) {
                    held.tool_choice = COMMON_CHAT_TOOL_CHOICE_REQUIRED;
                    session.emplace(templates, vocab, held);
                }
            }
            closing.clear();
            if (no_think && !session->thinking_end_tags().empty()
                && detail::inside_thinking(session->generation_prompt(), session->thinking_start_tag(),
                                           session->thinking_end_tags())) {
                closing = session->thinking_end_tags().front();
            }
            return written + closing;
        } catch (const std::exception& e) {
            bool              raised = false;
            const std::string said   = detail::template_said(e.what(), &raised);
            failed = said.empty() ? std::string(e.what())
                   : std::string("This model's chat template ") + (raised ? "refused" : "failed on")
                         + " this conversation: " + said;
            session.reset();
            return {};
        }
    };

    const detail::Aborting aborting(ctx_, sink.cancel);
    const int              context = context_size();
    if (blobs.empty()) {
        const std::string prompt = render(0);
        if (!session) {
            result.untemplated = true;
            return refused(failed);
        }
        // Measured before it is read rather than cut to fit: a model that
        // loses the start of a conversation, its instructions and its tools
        // with it, answers some other question. Tokenized once, for both.
        std::vector<llama_token> tokens = prompt_tokens(prompt);
        const int                asked  = static_cast<int>(tokens.size());
        if (asked >= context) {
            result.too_long = asked;
            result.error    = detail::does_not_fit(context, asked);
            return result;
        }
        if (sink.on_start) {
            sink.on_start();
        }
        passing_ = request.passing;
        if (!read_tokens(std::move(tokens), request.params, sink.cancel, result.stats, sink.on_reading)) {
            result.error = this->failed();   // a card that gave up, if one did
            if (result.error.empty() && !result.stats.canceled) {
                result.error = "the model could not read the prompt";
            }
            return result;
        }
    } else {
        // Rendered once before the pictures are, so that a conversation the
        // template will not take is refused as one.
        if (render(0).empty() && !session) {
            result.untemplated = true;
            return refused(failed);
        }
        if (sink.on_start) {
            sink.on_start();
        }
        const std::string error = read_pictures(blobs, owners, render, request.params, sink.cancel, result.stats);
        if (!session) {
            return refused(failed.empty() ? error : failed);
        }
        if (!error.empty()) {
            return refused(error);
        }
        if (result.stats.canceled) {
            return result;
        }
    }

    // How the answer is held and read, from the template's plan.
    Shaping                  shaping;
    std::optional<BareCalls> bare;   ///< for one whose calls have no mark
    {
        common_params_sampling sampling;
        session->apply_sampling(sampling);
        shaping.grammar = common_grammar_value(sampling.grammar);
        shaping.lazy    = sampling.grammar_lazy;
        for (const common_grammar_trigger& trigger : sampling.grammar_triggers) {
            switch (trigger.type) {
            case COMMON_GRAMMAR_TRIGGER_TYPE_WORD:
                shaping.patterns.push_back(regex_escaped(trigger.value));
                break;
            case COMMON_GRAMMAR_TRIGGER_TYPE_PATTERN:
                shaping.patterns.push_back(trigger.value);
                if (std::string field = BareCalls::field_in(trigger.value); !field.empty()) {
                    std::vector<std::string> functions;
                    for (const common_chat_tool& tool : inputs.tools) {
                        functions.push_back(tool.name);
                    }
                    bare.emplace(std::move(field), functions);
                }
                break;
            case COMMON_GRAMMAR_TRIGGER_TYPE_PATTERN_FULL:
                shaping.patterns.push_back((trigger.value.empty() || trigger.value.front() != '^' ? "^" : "")
                                           + trigger.value
                                           + (trigger.value.empty() || trigger.value.back() != '$' ? "$" : ""));
                break;
            case COMMON_GRAMMAR_TRIGGER_TYPE_TOKEN:
                shaping.triggers.push_back(trigger.token);
                break;
            }
        }
        if (bare) {
            shaping.patterns = {bare->pattern()};
        }
        shaping.shown.assign(sampling.preserved_tokens.begin(), sampling.preserved_tokens.end());
    }
    // The reply as far as the prompt wrote it: the template's opening, and
    // the end of the thinking block it opened when that was closed for it.
    const std::string opening = session->generation_prompt() + closing;
    // gpt-oss writes its reply in messages (harmony.hpp), and one dialect of
    // the format has its calls in XML and its headers another way, which is
    // left to its own parser.
    const bool harmony = turn_end().harmony && !source.empty() && source.find("rfl:parameter") == std::string_view::npos;
    if (harmony) {
        // Held to the format from the first token on. The grammar llama.cpp
        // hands out waits for a call, and none is handed out where no
        // function is offered.
        if (std::string whole = whole_reply(*session, vocab, opening); !whole.empty()) {
            shaping.grammar = std::move(whole);
            shaping.lazy    = false;
            shaping.patterns.clear();
            shaping.triggers.clear();
        }
    }
    if (!shaping.grammar.empty() && !shaping.lazy) {
        // A grammar from the first token describes the reply from its
        // opening, which the template has already written: the grammar reads
        // that first, as llama-server's sampler has it read it.
        const std::vector<llama_token> written = common_tokenize(vocab, opening, false, true);
        for (std::size_t i = 0; i < written.size(); ++i) {
            const std::string piece = piece_of(vocab, written[i], true);
            if (i == 0 && !piece.empty() && !opening.empty() && std::isspace(static_cast<unsigned char>(piece[0]))
                && !std::isspace(static_cast<unsigned char>(opening[0]))) {
                continue;   // a space some tokenizers put before a special token
            }
            shaping.prefill.push_back(written[i]);
        }
    }
    shaping.think_open  = session->thinking_start_tag();
    shaping.think_close = session->thinking_end_tags();
    // The opening may leave the model inside its thinking already.
    shaping.thinking = detail::inside_thinking(opening, shaping.think_open, shaping.think_close);

    // The answer, read as it comes. A piece is read once it ends on a whole
    // character; the template's own stops end the answer before them, and so
    // does its end of turn where the vocabulary has no token for that (see
    // turn_end.hpp). What may be the start of one waits for the next piece,
    // or half of it had been shown by the time the rest came.
    Handing                        handing(sink);
    const std::vector<std::string> stops = session->additional_stops();
    std::vector<std::string>       ends  = turn_end().texts;
    ends.insert(ends.end(), stops.begin(), stops.end());
    shaping.stops = turn_end().tokens;
    // The end of turn is text like any other in a call the model is still
    // writing, a file about chat templates say, and in an answer that must be
    // JSON. Those end where their grammar says they do.
    const auto ends_now = [&]() -> const std::vector<std::string>& {
        const std::vector<common_chat_tool_call>& calls = handing.shown().tool_calls;
        const bool writing_one = !calls.empty() && !nlohmann::json::accept(calls.back().arguments);
        return writing_one || !request.schema.empty() ? stops : ends;
    };
    // Its headers are read before the parser reads them: it takes nothing
    // after one it cannot.
    std::optional<HarmonyMessages> messages;
    if (harmony) {
        constexpr std::string_view kOpened = "<|start|>assistant";
        HarmonyReader              parser;
        parser.parser = true;
        parser.lines  = request.reads_lines;
        for (const common_chat_tool& tool : inputs.tools) {
            if (request.must_call.empty() || tool.name == request.must_call) {
                parser.functions.push_back(tool.name);
            }
        }
        messages.emplace(std::move(parser), opening.size() >= kOpened.size()
                                                && opening.compare(opening.size() - kOpened.size(), kOpened.size(), kOpened) == 0);
    }
    const auto read = [&bare](common_chat_msg now) {
        if (bare) {
            now.content           = BareCalls::put_back(std::move(now.content));
            now.reasoning_content = BareCalls::put_back(std::move(now.reasoning_content));
        }
        return now;
    };
    common_chat_input pending;   ///< what has come and not been read yet
    std::string       said;      ///< all of the answer that was read, as the model wrote it
    if (!closing.empty()) {
        // The parser reads the reply from the template's opening, which
        // leaves the block open: the end the prompt gave it is read first,
        // as though the model had written it.
        handing.thought();
        try {
            handing.update(read(session->feed(common_chat_input_tokenize(vocab, closing))), false);
        } catch (const std::exception&) {
            // Read with what the model writes next.
        }
    }
    bool ended_thinking = false;   ///< a thinking block of the model's own has closed
    shaping.on_piece = [&](std::string_view piece, llama_token token) {
        bool more = true;
        if (messages) {
            const std::string text = messages->feed(piece);
            more = !messages->over();
            if (text == piece) {
                pending.append(text, token);
            } else if (!text.empty()) {
                pending.append(common_chat_input_tokenize(vocab, text));   // a header, its markers tokens again
            }
        } else if (bare) {
            const std::string text = bare->feed(piece);
            if (text == piece) {
                pending.append(text, token);
            } else if (!text.empty()) {
                pending.append(common_chat_input(text));
            }
        } else {
            pending.append(std::string(piece), token);
        }
        if (!whole_characters(pending.text)) {
            return more;
        }
        std::size_t ready = pending.text.size();
        if (!ends.empty()) {   // for nearly every model there is nothing to watch for
            const std::vector<std::string>& watched = ends_now();
            const std::size_t               first   = detail::first_of(pending.text, watched);
            if (first == std::string::npos) {
                ready = detail::sure_of(pending.text, watched);
            } else {
                ready = first;
                more  = false;
            }
        }
        const common_chat_input now = pending.substr(0, ready);
        pending = more ? pending.substr(ready) : common_chat_input();
        if (now.empty()) {
            return more;
        }
        said += now.text;
        for (const std::string& close : shaping.think_close) {
            if (!ended_thinking && arrived(said, now.text.size(), close)) {
                ended_thinking = true;
                handing.thought();   // an empty block's end too, which leaves no reasoning
            }
        }
        try {
            handing.update(read(session->feed(now)), false);
        } catch (const std::exception&) {
            // Not readable yet: read again with what comes next.
        }
        return more;
    };
    const std::string ended = sample_shaped(request.params, shaping, sink.cancel, result.stats);
    if (messages) {
        if (const std::string left = messages->flush(); !left.empty()) {
            pending.append(common_chat_input_tokenize(vocab, left));
        }
    }
    if (bare) {
        if (const std::string left = bare->flush(); !left.empty()) {
            pending.append(common_chat_input(left));
        }
    }
    said += pending.text;
    try {
        handing.update(read(session->finish(pending)), true);
    } catch (const std::exception& finished) {
        // The end of it is in no shape the parser knows -- cut off by
        // max_tokens partway through a call, say. What was handed on stands,
        // and an answer none of which could be read is sorted the way the
        // chat sorts one, its thinking from its words, rather than lost.
        ggml_log_callback log  = nullptr;
        void*             user = nullptr;
        llama_log_get(&log, &user);
        if (log != nullptr) {
            const std::string line = std::string("crucible: a reply could not be read as this model's format: ")
                                   + finished.what() + "\n";
            log(GGML_LOG_LEVEL_WARN, line.c_str(), user);
        }
        // So is one that broke off at a call with no mark, whose words then go
        // on with what was to be the call.
        const common_chat_msg& shown = handing.shown();
        if (shown.tool_calls.empty() && (bare || (shown.content.empty() && shown.reasoning_content.empty()))) {
            ResponseFilter          filter;
            ResponseFilter::Piece   sorted = filter.feed(said);
            const ResponseFilter::Piece rest   = filter.flush();
            common_chat_msg         whole;
            whole.role              = "assistant";
            whole.reasoning_content = sorted.reasoning + rest.reasoning;
            whole.content           = sorted.answer + rest.answer;
            handing.update(read(std::move(whole)), true);
        } else {
            handing.update(shown, true);
        }
    }
    if (!blobs.empty()) {
        // What the context now holds starts with pictures, which no later
        // prompt of text can share: the next one starts over too.
        forget();
    }
    for (const common_chat_tool_call& call : handing.shown().tool_calls) {
        result.calls.push_back(ToolCall{call.id, call.name, call.arguments});
    }
    if (!ended.empty() && !result.stats.canceled) {
        result.error = ended;
    }
    return result;
}

std::string LoadedModel::sample_shaped(const ModelParams& params, const Shaping& shaping, const CancelCallback& cancel,
                                       GenerationStats& stats) {
    const llama_vocab* vocab        = llama_model_get_vocab(model_);
    const int          context_size = static_cast<int>(llama_n_ctx(ctx_));
    const int          n_vocab      = llama_vocab_n_tokens(vocab);

    struct Freed {
        llama_sampler* sampler;
        ~Freed() { llama_sampler_free(sampler); }
    };
    const Freed chain{llm::build_sampler_chain(vocab, params, {})};
    const Freed grammar{llm::build_grammar_sampler(vocab, shaping.grammar, shaping.lazy, shaping.patterns,
                                                   shaping.triggers)};
    if (!shaping.grammar.empty() && grammar.sampler == nullptr) {
        return "the grammar for this answer would not parse";
    }
    if (grammar.sampler != nullptr && !shaping.lazy) {
        try {
            for (const llama_token token : shaping.prefill) {
                llama_sampler_accept(grammar.sampler, token);
            }
        } catch (const std::exception& e) {
            return std::string("the grammar for this answer does not take the template's opening: ") + e.what();
        }
    }

    const std::set<llama_token> shown(shaping.shown.begin(), shaping.shown.end());
    bool        thinking = shaping.thinking;
    bool        thought  = false;   ///< a thinking block has closed; there is no second
    std::string recent;             ///< the end of the answer, where a block's markers are looked for

    std::vector<llama_token_data> candidates(static_cast<std::size_t>(std::max(0, n_vocab)));
    const auto  output_start = Clock::now();
    const int   limit        = params.max_tokens > 0 ? params.max_tokens : context_size;
    std::string ended;
    Batch       batch(ctx_);
    for (int produced = 0; produced < limit; ++produced) {
        if (cancel && cancel()) {
            stats.canceled = true;
            break;
        }
        const float* logits = llama_get_logits_ith(ctx_, -1);
        if (logits == nullptr) {
            ended = "the model gave nothing to sample from";
            break;
        }
        constexpr float kBarred = -std::numeric_limits<float>::infinity();
        const auto      fill    = [&] {
            for (int i = 0; i < n_vocab; ++i) {
                candidates[static_cast<std::size_t>(i)] = llama_token_data{i, logits[i], 0.0F};
            }
            return llama_token_data_array{candidates.data(), candidates.size(), -1, false};
        };
        llama_token_data_array choice = fill();
        llama_sampler_apply(chain.sampler, &choice);
        if (choice.selected < 0 || static_cast<std::size_t>(choice.selected) >= choice.size) {
            ended = "the model's sampling chose nothing";
            break;
        }
        llama_token token = choice.data[choice.selected].id;

        // Held to the grammar -- but not inside a thinking block, for a
        // grammar that waits for a call. The chain's pick is asked of the
        // grammar alone, and stands when it is allowed, as most are: the
        // grammar read over every candidate of a vocabulary of 200,000 took
        // most of the time a token takes, and JSON came at a third of the
        // speed. One it does not allow and the grammar goes first after all,
        // over every candidate before anything truncates them, so the only
        // tokens it allows are never the ones thrown away -- the order
        // build_sampler_chain puts it in -- and the chain picks again.
        const bool held = grammar.sampler != nullptr && !(shaping.lazy && thinking);
        if (held) {
            llama_token_data       alone{token, 1.0F, 0.0F};
            llama_token_data_array asked{&alone, 1, -1, false};
            llama_sampler_apply(grammar.sampler, &asked);
            if (alone.logit == kBarred) {
                choice = fill();
                llama_sampler_apply(grammar.sampler, &choice);
                if (std::none_of(choice.data, choice.data + choice.size,
                                 [](const llama_token_data& one) { return one.logit != kBarred; })) {
                    ended = "the answer's grammar left the model nothing it could say";
                    break;
                }
                llama_sampler_apply(chain.sampler, &choice);
                if (choice.selected < 0 || static_cast<std::size_t>(choice.selected) >= choice.size) {
                    ended = "the model's sampling chose nothing";
                    break;
                }
                token = choice.data[choice.selected].id;
            }
        }
        if (llama_vocab_is_eog(vocab, token)
            || std::find(shaping.stops.begin(), shaping.stops.end(), token) != shaping.stops.end()) {
            break;
        }
        llama_sampler_accept(chain.sampler, token);
        if (held) {
            try {
                llama_sampler_accept(grammar.sampler, token);
            } catch (const std::exception& e) {
                ended = std::string("the answer left its grammar: ") + e.what();
                break;
            }
        }
        const std::string piece = piece_of(vocab, token, shown.count(token) != 0);

        // A thinking block opening, and closing: once it has, whatever
        // closed it is read by the grammar, as llama-server's sampler replays
        // it, for a call may begin with it.
        if (grammar.sampler != nullptr && shaping.lazy && !shaping.think_open.empty()) {
            recent += piece;
            if (recent.size() > 512) {
                recent.erase(0, recent.size() - 256);
            }
            if (!thinking && !thought && arrived(recent, piece.size(), shaping.think_open)) {
                thinking = true;
            } else if (thinking) {
                for (const std::string& close : shaping.think_close) {
                    if (!arrived(recent, piece.size(), close)) {
                        continue;
                    }
                    thinking = false;
                    thought  = true;
                    try {
                        for (const llama_token closing : common_tokenize(vocab, close, false, true)) {
                            llama_sampler_accept(grammar.sampler, closing);
                        }
                    } catch (const std::exception&) {
                        // A grammar that cannot read it holds what follows the same.
                    }
                    break;
                }
            }
        }

        ++stats.output_tokens;
        if (shaping.on_piece && !shaping.on_piece(piece, token)) {
            break;   // a stop: the token is not read into the cache
        }
        if (produced + 1 >= limit) {
            stats.hit_limit = true;
        }
        batch.follow(&token, 1);
        if (const int went = batch.read(); went != 0) {
            ended           = failed();
            stats.canceled  = ended.empty() && cancel && cancel();
            stats.hit_limit = stats.hit_limit || went == kContextFull;
            keep_what_was_read();
            break;
        }
        cached_.push_back(token);
    }
    stats.output_ms = ms_since(output_start);
    return ended;
}

Embedded LoadedModel::embed(const std::vector<std::string>& texts, const CancelCallback& cancel) {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    Embedded           out;
    const llama_vocab* vocab = llama_model_get_vocab(model_);

    // Each text with the tokens the model's tokenizer puts around one -- an
    // embedding model's [CLS] and [SEP], or the end of text a model that
    // pools its last token reads from.
    std::vector<std::vector<llama_token>> tokens;
    std::size_t                           longest = 0;
    for (const std::string& text : texts) {
        std::vector<llama_token> read = common_tokenize(vocab, text, true, true);
        if (read.empty()) {
            out.error = "An input is empty";
            return out;
        }
        longest = std::max(longest, read.size());
        out.tokens += static_cast<int>(read.size());
        tokens.push_back(std::move(read));
    }
    // About what OpenAI's own embedding models read, however long a chat
    // model was trained to read: a text is read whole in one batch, and a
    // batch of a hundred thousand tokens is gigabytes of buffers on the card
    // for one embedding.
    const int trained = llama_model_n_ctx_train(model_);
    const int most    = std::min(trained > 0 ? trained : kEmbedLongest, kEmbedLongest);
    if (static_cast<int>(longest) > most) {
        out.too_long = static_cast<int>(longest);
        out.error    = "This model reads " + std::to_string(most) + " tokens at once, and an input is "
                     + std::to_string(longest);
        return out;
    }

    // A context of its own, as long as the longest text asks, made again
    // only for a longer one. A whole text in one batch: a model that reads
    // both ways reads all of it at once or not at all.
    if (embedder_ == nullptr || embedder_ctx_ < static_cast<int>(longest)) {
        free_context(std::exchange(embedder_, nullptr));
        int n_ctx = 512;
        while (n_ctx < static_cast<int>(longest)) {
            n_ctx *= 2;
        }
        n_ctx = std::max(static_cast<int>(longest), std::min(n_ctx, most));
        llama_context_params made = llama_context_default_params();
        made.n_ctx           = static_cast<std::uint32_t>(n_ctx);
        made.n_batch         = made.n_ctx;
        made.n_ubatch        = made.n_ctx;
        made.n_seq_max       = static_cast<std::uint32_t>(
            std::min<std::size_t>(kEmbedAtOnce, llama_max_parallel_sequences()));
        made.kv_unified      = true;
        made.embeddings      = true;
        made.pooling_type    = LLAMA_POOLING_TYPE_UNSPECIFIED;
        made.n_threads       = llama_n_threads(ctx_);
        made.n_threads_batch = llama_n_threads_batch(ctx_);
        embedder_ = llama_init_from_model(model_, made);
        if (embedder_ != nullptr && llama_pooling_type(embedder_) == LLAMA_POOLING_TYPE_NONE) {
            // A model that names no pooling -- a chat model, not an
            // embedding model -- has its hidden states averaged over the text.
            free_context(embedder_);
            made.pooling_type = LLAMA_POOLING_TYPE_MEAN;
            embedder_         = llama_init_from_model(model_, made);
        }
        if (embedder_ == nullptr) {
            out.error = "There is no room for a context to make embeddings in";
            return out;
        }
        embedder_ctx_ = n_ctx;
    }
    if (llama_pooling_type(embedder_) == LLAMA_POOLING_TYPE_RANK) {
        out.error = "This model ranks texts rather than embedding them";
        return out;
    }

    const int n_embd = llama_model_n_embd_out(model_) > 0 ? llama_model_n_embd_out(model_) : llama_model_n_embd(model_);
    const std::size_t at_once = std::max<std::size_t>(1, llama_n_seq_max(embedder_));
    Batch                  batch(embedder_, embedder_ctx_);   // every token of every text is an output
    const detail::Aborting aborting(embedder_, cancel);

    out.vectors.resize(texts.size());
    std::size_t next = 0;
    while (next < tokens.size()) {
        if (cancel && cancel()) {
            out.vectors.clear();
            out.error = "stopped";
            return out;
        }
        // As many texts as fit in one batch, each a sequence of its own.
        batch.clear();
        const std::size_t first = next;
        while (next < tokens.size() && next - first < at_once
               && batch.size() + static_cast<int>(tokens[next].size()) <= embedder_ctx_) {
            const auto sequence = static_cast<llama_seq_id>(next - first);
            for (std::size_t t = 0; t < tokens[next].size(); ++t) {
                batch.add(tokens[next][t], t, sequence, true);
            }
            ++next;
        }
        if (llama_memory_t memory = llama_get_memory(embedder_); memory != nullptr) {
            llama_memory_clear(memory, true);
        }
        if (batch.read() != 0) {
            out.vectors.clear();
            const std::string why = failed();
            out.error = !why.empty() ? why : cancel && cancel() ? "stopped" : "The model could not read the input";
            return out;
        }
        for (std::size_t i = first; i < next; ++i) {
            const float* values = llama_get_embeddings_seq(embedder_, static_cast<llama_seq_id>(i - first));
            if (values == nullptr) {
                out.vectors.clear();
                out.error = "The model gave no embedding";
                return out;
            }
            // Unit length, as OpenAI's are: a dot product is then the cosine
            // every client takes it for.
            double sum = 0.0;
            for (int d = 0; d < n_embd; ++d) {
                sum += static_cast<double>(values[d]) * static_cast<double>(values[d]);
            }
            const double scale = sum > 0.0 ? 1.0 / std::sqrt(sum) : 0.0;
            std::vector<float>& vector = out.vectors[i];
            vector.resize(static_cast<std::size_t>(n_embd));
            for (int d = 0; d < n_embd; ++d) {
                vector[static_cast<std::size_t>(d)] = static_cast<float>(static_cast<double>(values[d]) * scale);
            }
        }
    }
    return out;
}

}  // namespace crucible
