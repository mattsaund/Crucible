// SPDX-License-Identifier: MIT
//
// gpt-oss's replies, with the headers it gets wrong put right.
//
// In Harmony a reply is several messages, and the header of each says who it
// is for: the working goes to the analysis channel, a call to the function it
// names, the answer to the final channel.
//
//   <|start|>assistant<|channel|>analysis<|message|>Look first.<|end|>
//   <|start|>assistant<|channel|>commentary to=functions.read_file
//       <|constrain|>json<|message|>{"path": "a.py"}<|call|>
//
// The prompt ends with the first <|start|>assistant, so a reply begins inside
// a header, and now and then gpt-oss loses its way in one. A build ended with
//
//   to=??commentary? Let's check monthly summary page: There's no monthly page.
//
// and no <|message|> anywhere. llama.cpp's parser takes nothing after a header
// it cannot read. When that was the first of a reply, the whole of it was
// shown as the answer; when the model had thought before it, what followed was
// lost and the turn ended with no answer at all, even where the model had
// started over and given one.
//
// So the headers are read here before either of the things that read a reply
// (llama.cpp's parser, and response_filter.hpp on the path without it) is
// given them. A good one goes on as it is. What comes after one that breaks
// off is the model thinking aloud, and goes on as that, and the next message
// is read as though nothing had happened.
//
// Better still is that it writes none. Asked through llama.cpp's parser, a
// reply is held to a grammar of the whole format from its first token, and a
// header it could lose its way in is one it cannot write (harmony_grammar).
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crucible {

/// What reads a reply after its headers have been, which decides what it can
/// be given.
struct HarmonyReader {
    /// llama.cpp's parser, which takes a call to one of `functions`, a message
    /// to nobody in particular, and nothing after the answer. A ResponseFilter
    /// otherwise, which has its own way with every call.
    bool                     parser = false;
    std::vector<std::string> functions;

    /// Whoever asked also reads Crucible's own lines, `RUN: ls`, so a call to
    /// a function that was never offered can be the line that means the same.
    /// gpt-oss calls container.exec out of habit.
    bool lines = false;
};

/// The grammar of a whole reply, as llama.cpp's parser for gpt-oss writes it,
/// made to fit what the model does:
///
///   - gpt-oss writes "to=functions.read_file<|constrain|>json", or the name
///     and " code". That grammar asks for a blank before <|constrain|>, which
///     put it off its stride in nearly every call, and then takes any word of
///     letters, digits and dashes after it, however long. One slip there and
///     such a word was all it could write:
///     "write_file-please-read-1-2-2-10-1-0-OK-Continue", on until it was
///     stopped. Both of its own ways are taken here, and nothing else.
///   - An answer may end in <|end|>, as some fine-tunes do it, and not only
///     in <|return|>.
///   - With no function offered there is none to call.
///
/// Empty when `grammar` is not that parser's, which has rules of these names.
std::string harmony_grammar(std::string grammar);

/// A reply in Harmony's messages, read a token at a time.
///
/// By the token, because a marker is one: the same letters spelled out in an
/// answer about the format are words, and are left alone.
class HarmonyMessages {
public:
    /// `in_header` for a reply that begins after "<|start|>assistant", which
    /// is where a prompt leaves it.
    explicit HarmonyMessages(HarmonyReader reader = {}, bool in_header = true);

    /// The text of the next token, as whatever reads the reply should have
    /// it: the same nearly always, nothing while a header is being written,
    /// and then the header in one piece.
    std::string feed(std::string_view piece);

    /// What is left to say, once nothing more is coming.
    std::string flush();

    /// The reply has ended though the model has not: it is writing somebody
    /// else's message now, or one after the answer, which nothing would read.
    bool over() const { return over_; }

private:
    enum class State {
        Header,    ///< after "<|start|>assistant", up to "<|message|>"
        Body,      ///< in a message
        Between,   ///< after "<|end|>", where the next message starts
        Role,      ///< after "<|start|>", where whose message it is comes
    };

    void take(std::string_view piece, std::string& out);

    /// "<|message|>" has come: the header in `held_`, as the reader takes it.
    void begin(std::string& out);

    /// A message on `channel` starts, now or once what came before it is
    /// settled. See `aside_`.
    void next(std::string_view channel, std::string& out);

    /// The header of a message on `channel`, and a paragraph's space after
    /// what was thought, or said, before it.
    void start(std::string_view channel, std::string& out);

    /// Words of the message under way.
    void words(std::string_view text, std::string& out);

    /// What was said on the way goes on, as thinking or to the person, and
    /// the answer that waited for it after it.
    void settle_aside(bool thinking, std::string& out);

    /// A message of `words`, as far as they have come: for the person when it
    /// is the answer, and thinking otherwise.
    void speak(std::string_view words, bool answer, std::string& out);

    /// The message is over, and the next has not started.
    void close(std::string& out);

    /// A message starts where its "<|start|>assistant" was left out.
    void open(std::string& out);

    /// A call to a function nobody offered, once all of it is there.
    void settle(std::string& out);

    /// Which of the reader's functions `to` is, by its name without the
    /// namespace. Empty for none.
    std::string offered(std::string_view to) const;

    HarmonyReader              reader_;
    State                      state_ = State::Header;
    std::string                held_;            ///< the header, or the role, so far
    std::optional<std::string> elsewhere_;       ///< who a call nobody can take is to
    std::string                body_;            ///< and what it says

    /// A message on commentary, to nobody. Before a call it is a word to the
    /// person, "I'll read it first." Before an answer it is gpt-oss talking to
    /// itself, "Just trust. Provide final answer.", which was shown at the top
    /// of the answer. So a short one waits for what comes after it, and an
    /// answer then waits until there is more of it than of this: whichever
    /// says more is the answer.
    std::optional<std::string> aside_;
    std::optional<std::string> answer_after_;    ///< that answer, as far as it has come
    std::string                between_;         ///< the marks between the two

    bool                       first_    = true;    ///< no message of the reply has started yet
    bool                       thinking_ = false;   ///< the one under way is thinking, and not for the person
    bool                       thought_  = false;   ///< something has been thought
    bool                       said_     = false;   ///< something has been said to the person
    bool                       answer_   = false;   ///< the one under way is the answer
    bool                       over_     = false;
};

}  // namespace crucible
