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

    /// The header of a message on `channel`.
    void start(std::string_view channel, std::string& out);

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
    bool                       first_   = true;    ///< no message of the reply has started yet
    bool                       thought_ = false;   ///< one that has was thinking
    bool                       answer_  = false;   ///< the one under way is the answer
    bool                       over_    = false;
};

}  // namespace crucible
