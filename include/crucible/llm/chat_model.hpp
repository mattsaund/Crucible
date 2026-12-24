// SPDX-License-Identifier: MIT
//
// Something that can be handed a conversation and will answer it.
//
// There are two kinds and the engine should not have to care which it has: a
// GGUF loaded onto the cards in this machine, and a model at a provider on the
// far side of an HTTPS request. Both take the same messages, both stream their
// answer back a piece at a time, both can be stopped mid-word. Everything that
// differs -- what "loading" means, how tokens are counted, where the reasoning
// comes out -- is behind this interface.
//
// The split is by what the engine asks rather than by what the models are. It
// asks three things of whoever has the turn: how much room is there, how much
// of it would this conversation take, and what do you say.
#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "crucible/config/config.hpp"
#include "crucible/llm/reasoning.hpp"

namespace crucible {

/// A picture sent with a message: its type and its bytes, as base64.
struct ChatImage {
    std::string mime;   ///< "image/png", "image/jpeg", ...
    std::string data;
};

/// One turn of a conversation, as handed to a model.
struct ChatMessage {
    std::string role;     ///< "system" | "user" | "assistant"
    std::string content;

    /// Pictures attached to a user's message. Only a model that says it
    /// sees_images() is given any; the text says what they were either way.
    std::vector<ChatImage> images = {};
};

/// Reported after a generation finishes, for the status line.
struct GenerationStats {
    int    prompt_tokens = 0;

    /// How many of `prompt_tokens` the context already held, and so did not
    /// have to read again. See LoadedModel::cached_.
    int    prompt_reused = 0;
    int    output_tokens = 0;
    double prompt_ms     = 0.0;
    double output_ms     = 0.0;
    bool   canceled     = false;

    /// Stopped at max_tokens rather than at an end-of-turn token.
    bool   hit_limit     = false;

    double tokens_per_second() const;
};

/// Called for each chunk of decoded text. Chunks are always complete UTF-8, so
/// the UI can append them straight to a string without splitting a codepoint.
using TokenCallback = std::function<void(std::string_view)>;

/// Return true to abort. Polled between tokens and during model loading.
using CancelCallback = std::function<bool()>;

/// Load progress in [0, 1].
using ProgressCallback = std::function<void(float)>;

/// What to answer, and how.
struct ChatRequest {
    const std::vector<ChatMessage>& messages;
    const ModelParams&              params;

    /// How hard a reasoning model should think: a word on reasoning::scale(),
    /// or empty to leave it to the model. Each model is sent the nearest level
    /// it takes (reasoning::nearest).
    ///
    /// Here rather than in the system prompt because each kind of model wants
    /// it in a place of its own. One on this machine is told through its chat
    /// template, which writes it where the model was trained to read it (see
    /// LoadedModel::chat). A provider takes it as a field of the request. A
    /// stray "Reasoning: high" in the system prompt of either is noise.
    std::string_view effort;

    /// Whether a model that can think or not should: "on", "off", or empty
    /// for its own default. Not sent to a model that cannot be switched.
    std::string_view thinking = {};

    /// The last message ends in a question that is not part of the
    /// conversation: what the next step is, asked in passing. The next prompt
    /// parts from this one where it began, so a model whose cache cannot be cut
    /// keeps its place there.
    bool passing = false;
};

/// Where an answer goes as it arrives.
struct ChatSink {
    /// The answer. From a local model this may have the reasoning in it too,
    /// between markers -- see ChatModel::reasons_inline.
    TokenCallback on_text;

    /// Reasoning that arrived on a channel of its own, which is how a
    /// provider sends it.
    TokenCallback on_reasoning;

    CancelCallback cancel;

    /// How far through reading the prompt a model on this machine is, 0..1,
    /// when there is more than one batch of it to read. Before the first
    /// word, on a long prompt, that is the only thing happening.
    ProgressCallback on_reading;
};

/// How a round of answering went.
struct ChatResult {
    GenerationStats stats;

    /// Why there is no answer, in words fit to put in the transcript. Empty
    /// when there is one. A canceled round is not an error: `stats.canceled`
    /// says so and this stays empty.
    std::string error;

    /// Things about this round worth saying above the reply -- that a
    /// different model answered than the one that was asked, for instance.
    std::vector<std::string> notes;

    /// Set with `error` when whatever had streamed before the failure is not
    /// an answer and must not be left on screen as one. A model that declines
    /// partway through has not half-answered.
    bool discard_partial = false;

    /// Set with `error` when the model's context does not hold the prompt: how
    /// long that is, in tokens. Nothing was asked, and a shorter one can be.
    int too_long = 0;
};

struct OpenChat;         // these three are open_chat.hpp's
struct OpenChatSink;
struct OpenChatResult;

class ChatModel {
public:
    virtual ~ChatModel() = default;

    /// Answer `request`, streaming to `sink` as it goes.
    virtual ChatResult chat(const ChatRequest& request, const ChatSink& sink) = 0;

    /// How many tokens `messages` would occupy.
    ///
    /// Exact for a local model, which has its own tokenizer to ask. An
    /// estimate for a remote one, erring high: the figure decides whether old
    /// exchanges are dropped, and dropping one too early costs less than a
    /// request refused for being too long.
    virtual int prompt_tokens(const std::vector<ChatMessage>& messages) const = 0;

    /// The context this model has, in tokens.
    virtual int context_size() const = 0;

    /// Whether the text handed to `on_text` may carry the model's reasoning
    /// inline, to be split out by a ResponseFilter. True for a local model,
    /// and for an open model served by somebody else, which writes the same
    /// markers there as here. False for Claude, which sends its reasoning
    /// separately -- and whose answer may legitimately contain the very text
    /// the filter hunts for.
    virtual bool reasons_inline() const = 0;

    /// Whether a picture attached to a message reaches the model. For a model
    /// on this machine, only when a projector file was found beside it and it
    /// reads pictures (see LoadedModel::sees_images); for a provider's, until
    /// it says otherwise.
    virtual bool sees_images() const { return false; }

    /// Whether this model has a reasoning effort to set. Where it does not,
    /// the setting is left out of the request altogether rather than sent to
    /// be ignored -- or, for a model on this machine, written into its system
    /// prompt as a line it would read as an instruction about something else.
    virtual bool takes_effort() const { return false; }

    /// The levels it takes and whether its thinking can be switched, as well
    /// as it is known. See llm/reasoning.hpp.
    virtual reasoning::Profile reasoning() const { return {}; }

    /// Whether it can be offered tools in the format it was trained to call
    /// them in, through open_chat. One that cannot is told in words to write
    /// a line for each, see tools/workshop.hpp.
    virtual bool speaks_tools() { return false; }

    /// Whether it is offered them for work alone, and told in words when all
    /// it is asked is a question. See detail::turns_questions_down.
    virtual bool tools_for_work_only() { return false; }

    /// Whether an expert is better told in words all the same: with tools on
    /// offer the runtime hands a reply on only once it is whole.
    virtual bool wants_lines() const { return false; }

    /// Answer a conversation in OpenAI's shape, tools and all. Refused by a
    /// model that does not speak them.
    virtual OpenChatResult open_chat(const OpenChat& request, const OpenChatSink& sink);
};

}  // namespace crucible
