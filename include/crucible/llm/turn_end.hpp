// SPDX-License-Identifier: MIT
//
// Where a reply ends, when the model's vocabulary does not say.
//
// A model ends its turn with whatever its chat template writes after an
// assistant's message: <|im_end|>, <|eot_id|>, <end_of_turn>. Nearly always
// that is one token, one llama.cpp knows to stop at, and nothing here has
// anything to do. A fine-tune can carry one family's template over another's
// vocabulary, though. BharatGPT is a Gemma 4, whose turns end with the token
// <turn|>, trained on Gemma 2's template, which ends them with <end_of_turn>.
// Its vocabulary has no such token, so it writes the marker out in seven
// ordinary ones, nothing stops, and it goes on to ask itself the next
// question and answer it, for as long as it is let.
//
// So the end is asked of the template. What it writes right after an
// assistant's message is its end of turn, and a reply that writes that has
// ended. See turn_end.cpp for how it is found, and for what is left alone.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "crucible/llm/chat_model.hpp"
#include "crucible/llm/harmony.hpp"
#include "crucible/util/text.hpp"

struct llama_model;

namespace crucible {

/// What ends a turn of a model's, besides the tokens its vocabulary ends a
/// reply at. Empty for nearly every model.
struct TurnEnd {
    /// A marker that is one token, which the vocabulary does not say ends
    /// anything.
    std::vector<std::int32_t> tokens;

    /// A marker the vocabulary has no token for, which the model spells out.
    /// Watched for with detail::Stops, since it comes a few characters at a
    /// time and half a marker is never shown.
    std::vector<std::string> texts;

    /// Its turns are Harmony's messages, gpt-oss's, whose headers are read as
    /// they come. A turn of those is also over once it starts somebody else's
    /// message. See harmony.hpp.
    bool harmony = false;

    bool is(std::int32_t token) const;
};

/// What of a turn is shown, given the text of each of its tokens as it comes:
/// whole characters, up to its end of turn, with a broken header made whole.
class ReplyText {
public:
    ReplyText() = default;
    explicit ReplyText(const TurnEnd& end) : harmony_(end.harmony), stops_(end.texts) {}

    /// What `piece`, one token's text, adds to it. Nothing while what came may
    /// still turn into something else.
    std::string feed(std::string_view piece);

    /// What was held back, once nothing more is coming: even half a character,
    /// and the start of an end that never came. Nothing once it is over.
    std::string flush();

    /// The turn has ended, though no token of the vocabulary's said so.
    bool over() const { return stops_.met() || messages_.over(); }

private:
    bool            harmony_ = false;
    HarmonyMessages messages_;
    std::string     pending_;   ///< the bytes of a character not yet whole
    detail::Stops   stops_;
};

/// A conversation written as a prompt, with a reply opened at its end or not.
using ConversationWriter = std::function<std::string(const std::vector<ChatMessage>& messages, bool opening)>;

/// What ends the turns of `model`: what its own template writes after an
/// assistant's message, which is how it was taught to end one, and what
/// `written` does, the way the chat writes a conversation for it, which is
/// how it reads that its earlier turns ended. They are the same for most
/// models. llama.cpp has its own version of a few dozen formats and takes the
/// nearest, though, and TinyLlama, whose turns end with </s>, is shown a
/// conversation whose turns end where the next one opens. No `written` where
/// the chat goes by the template itself. See turn_end.cpp for what is left
/// alone.
TurnEnd turn_end_of(const llama_model* model, const ConversationWriter& written);

namespace detail {

/// The markers `text` opens with, blanks between them allowed and left out:
/// "<end_of_turn>\n<start_of_turn>user" opens with two, and "\nUser: " with
/// none.
std::vector<std::string> opening_marks(std::string_view text);

/// How a chat template ends an assistant's turn: the markers it writes after
/// the last message of a conversation, and after one with another to come,
/// which are not always the same. Without the ones it also writes inside a
/// turn, between the thinking and the answer or before a call, since a reply
/// goes on after those: gpt-oss's <|end|> closes each message of a turn, and
/// Inkling's <|end_message|>.
struct TemplateEnds {
    std::vector<std::vector<std::string>> runs;

    /// What the template writes inside a turn, or before one of the model's
    /// starts. No marker found in here ends a turn.
    std::string within;

    /// What it writes after a call, which ends a turn as well. A vocabulary
    /// that stops at something here knows the template, and what it does not
    /// stop at after an answer it has a reason for.
    std::string after_a_call;

    /// The template rendered, so the rest is what it says.
    bool read = false;
};

/// Found from a template's text and what its bos_token and eos_token
/// variables hold. "chatml" is the name of the one used where a model has
/// none.
TemplateEnds ends_of(const std::string& source, const std::string& bos, const std::string& eos);

/// The markers `written` puts after an assistant's message, less what is in
/// `within`.
std::vector<std::string> ends_written_by(const ConversationWriter& written, const std::string& within);

}  // namespace detail

}  // namespace crucible
