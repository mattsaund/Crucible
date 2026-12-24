// SPDX-License-Identifier: MIT
//
// A conversation as another program sends one to the API server, in OpenAI's
// shape: tools offered, calls made and their results sent back, pictures, an
// answer held to a schema.
//
// A model on this machine answers one through its own chat template (see
// LoadedModel::open_chat), which is what makes tools work at all: the
// template writes them into the prompt the way the model was trained to read
// them -- gpt-oss as a TypeScript namespace, Qwen as JSON between tags, LFM
// as a list in the system message -- and every family writes its calls back
// in a shape of its own, which the parser that goes with the template reads.
// Both are llama.cpp's, from the copy of its `common` compiled in for this.
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "crucible/config/config.hpp"
#include "crucible/llm/chat_model.hpp"

namespace crucible {

/// A call the model made to one of the tools it was offered.
struct ToolCall {
    std::string id;          ///< "call_" and 24 letters, unless the model named the call itself
    std::string name;
    std::string arguments;   ///< JSON, as the model wrote it
};

/// A conversation in OpenAI's shape.
struct OpenChat {
    /// The messages as the request had them -- roles, text, the calls an
    /// assistant made and the results sent back -- each picture's part
    /// {"type": "media_marker"} where the picture was, its bytes in `images`
    /// in the same order.
    nlohmann::json         messages = nlohmann::json::array();
    std::vector<ChatImage> images;

    /// The tools offered, as OpenAI's list has them, or null for none.
    nlohmann::json tools;

    /// The same list as text, in the order its parameters were written, when
    /// that is known. nlohmann::json sorts an object's keys, and llama.cpp's
    /// parsers hold a model to the order of the schema: flint, whose calls
    /// were read with `content` ahead of `path`, could not write a file.
    std::string tools_text;

    /// "auto", "none" or "required". One function named by the request is
    /// that function alone, offered as required.
    std::string tool_choice = "auto";
    /// The one tool the reply has to be a call of, when it has to be one. The
    /// others are still shown it, so that the prompt is the one every other
    /// round read and only what is new is read again.
    std::string must_call;

    /// Whether the answer may make more than one call. Unset leaves it to
    /// what the template says the model can do.
    std::optional<bool> parallel_tool_calls;

    /// What the answer must be, as JSON Schema text: {"type": "object"} for
    /// OpenAI's JSON mode. Empty for anything.
    std::string schema;

    /// How hard a reasoning model thinks: a word on reasoning::scale(), which
    /// the template is given as the nearest level it takes, "none" for not at
    /// all where the template can be told so, or empty to leave it to the
    /// model.
    std::string effort;

    /// Whether to think: "on", "off" (as "none" above), or empty for the
    /// model's own default. Only where the template can switch it.
    std::string thinking;

    /// Asked in passing: see ChatRequest::passing.
    bool passing = false;

    /// Whoever asks also reads the lines of Crucible's own protocol, so a call
    /// to a tool the model was never offered may come as the line that means
    /// the same. See harmony.hpp. Not for a client, who offered the tools.
    bool reads_lines = false;

    ModelParams params;
};

/// A piece of the answer, as it comes: more of the reasoning, more of the
/// content, or a tool call begun or grown. llama-server's deltas.
struct OpenChatDelta {
    std::string reasoning;
    std::string content;

    /// Which call of the answer `tool` is, counting from 0, or -1 when this
    /// is no call. The call's id and name come with its first piece; the
    /// arguments come a piece at a time.
    int      call = -1;
    ToolCall tool;
};

struct OpenChatSink {
    std::function<void(const OpenChatDelta&)> on_delta;
    CancelCallback                             cancel;

    /// The request is one the model takes, and its prompt is about to be
    /// read: anything said after this comes from the model, not from what
    /// was asked.
    std::function<void()> on_start;

    /// How far through reading the prompt it is, 0..1: see ChatSink.
    ProgressCallback on_reading;
};

struct OpenChatResult {
    GenerationStats       stats;
    std::vector<ToolCall> calls;   ///< every call the answer made, whole

    /// Why there is no answer. Empty when there is one.
    std::string error;

    /// The request is one this model cannot take as it is -- a picture for
    /// a model that reads none, tools its template has no way to write, a
    /// schema that is not one -- rather than a failure of the model's.
    bool refused = false;

    /// Of those, the template could not render the conversation at all: one
    /// the Jinja here cannot read, or one that refuses this conversation.
    /// Nothing was read into the model. A conversation of plain turns can
    /// still be put to it the way the chat puts one (LoadedModel::chat).
    bool untemplated = false;

    /// The server could not read what the model wrote as its format, a call it
    /// got wrong or only what looked like one, and gave up on it: what was
    /// handed on is the start of an answer that nobody has. The next may be
    /// one it can read.
    bool unread = false;

    /// The prompt, as this model reads it, is this many tokens and does not
    /// fit its context. Zero when it fits.
    int too_long = 0;
};

/// What LoadedModel::embed made of a list of texts.
struct Embedded {
    std::vector<std::vector<float>> vectors;   ///< one per text, in order, each of unit length
    int                             tokens = 0;

    /// Why there are none. Empty when there are.
    std::string error;

    /// A text is longer than the model reads at once: this many tokens.
    int too_long = 0;
};

namespace detail {

/// What is said of a prompt of `asked` tokens that a context of `context`
/// does not hold.
std::string does_not_fit(int context, int asked);

/// An error from a chat template in the template's own words. The Jinja
/// engine quotes the template around the place it stopped, which means
/// nothing to whoever sent the request, since they did not write it. Empty
/// when `what` is not a template's error. `raised` says whether the template
/// refused on purpose (raise_exception) rather than failing.
std::string template_said(std::string_view what, bool* raised = nullptr);

/// Why a chat template cannot be read, found by reading it. Empty when it
/// can be, and when what stops it says nothing.
std::string why_unreadable(const std::string& source);

/// Whether `opening`, the start of a reply as the prompt writes it, leaves
/// the model inside a thinking block: the block's start tag `open` in it,
/// and none of the tags in `closes` after it.
bool inside_thinking(const std::string& opening, const std::string& open, const std::vector<std::string>& closes);

/// Whether a model with the chat template `source` is asked for everything
/// through it: see LoadedModel::by_its_template. False for a template that
/// cannot be read.
bool goes_by_its_template(const std::string& source);

/// Whether a model with the chat template `source` can be offered tools in its
/// own format: the template writes them into the prompt, and the calls made to
/// them. False for a template that cannot be read.
bool speaks_tools(const std::string& source);

/// Whether the calls a model with the chat template `source` makes have no
/// mark, as Llama 3's have none: see bare_calls.hpp.
bool calls_are_bare(std::string_view source);

/// Whether a model with the chat template `source` turns down what none of
/// its tools is for. LFM2.5's do, with either of the templates they come with.
/// Offered functions, the 1.2B answered 46 of 120 everyday questions, "I can't
/// tell jokes, my functions are about files" being the rest. Told the lines
/// to write it answered 119.
bool turns_questions_down(std::string_view source);

/// Whether the chat template `source` tells the model of its tools and leaves
/// the calls it made out of the conversation, so that all it sees of them is
/// the answers. The one in LiquidAI's own files of LFM2.5 1.2B and 350M does,
/// and the one they put beside the weights since does not. Not said of LFM2's,
/// which has its list of tools between marks: offered them that way LFM2 8B
/// said it had made a file and called nothing, where told the lines it did.
bool leaves_calls_out(std::string_view source);

/// `messages` for such a template: the calls in each written into its words,
/// as that model writes them and as the newer template does.
nlohmann::json with_calls_in_words(nlohmann::json messages);

/// A tool call's id as OpenAI writes them: "call_" and 24 letters.
std::string new_call_id();

/// The setting of Llama 3's chat templates that, when it is false, has the
/// tools described in the system message. Left alone they stand in the first
/// question, under a request for "a JSON for a function call ... that best
/// answers the given prompt", and the model calls one to say hello.
inline constexpr const char* kToolsInQuestion = "tools_in_user_message";

/// `messages` as the chat template `source` writes them when it is told how
/// hard to think, by an effort and by thinking switched on or off as
/// ChatRequest has them. `opened`, when given, is the start tag of a thinking
/// block that leaves the reply inside of. Empty when the template will not
/// render them.
std::string told_prompt(const std::string& source, const std::vector<ChatMessage>& messages, std::string_view effort,
                        std::string_view thinking, std::string* opened = nullptr);

}  // namespace detail

/// `message` as OpenChat::messages has one: each picture's place ahead of the
/// words it came with, and its bytes added to `images`.
nlohmann::json open_message(const ChatMessage& message, std::vector<ChatImage>& images);

}  // namespace crucible
