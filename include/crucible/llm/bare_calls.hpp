// SPDX-License-Identifier: MIT
//
// Llama 3's calls, which have no mark to tell them from its words.
//
//   {"name": "read_file", "parameters": {"path": "a.py"}}
//
// Most models put a tag round a call, and what reads a reply takes everything
// up to the tag as words. For these llama.cpp takes everything up to the first
// { as words, and at the end finds that what came after it was no call. With
// tools on offer a reply was shown as far as its first brace and no further,
// and every one with code in it has one: "Here's an example: `person =". The
// servers made of llama.cpp do the same and then give up on the reply. Others
// take a call for one only where the reply starts with it.
//
// So the calls are told from the words here. For the built-in runtime the
// braces that open none are put away before llama.cpp's parser is given the
// reply (BareCalls), which leaves it the grammar that puts a call right as it
// is written. For any other, the server is told of no tools at all: the model
// is, in Llama's own words, and what it writes is read here (BareCallReader).
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "crucible/llm/open_chat.hpp"

namespace crucible {

/// The start of such a call, up to where its arguments are, or of one written
/// the way the functions are described to a model, which Llama does now and
/// then: {"type": "function", "function": {"name": ..., "parameters": ...}}.
struct BareCall {
    std::string_view name;              ///< the function's, or empty where no call starts
    std::size_t      arguments = 0;     ///< where the { of them is
    bool             cut       = false; ///< no call yet, and it may be one when more of it has come
};

/// The one that `text`, which begins with a brace, starts with.
BareCall bare_call(std::string_view text);

class BareCalls {
public:
    /// `field` is what a call has its function's name in, "name", and
    /// `functions` are the ones on offer.
    BareCalls(std::string field, const std::vector<std::string>& functions);

    /// The field, out of the pattern llama.cpp waits for such a call with,
    /// `\{\s*"name"\s*:`. Empty for any other pattern: of a model whose calls
    /// have a mark, or for a reply that has to be a call.
    static std::string field_in(std::string_view pattern);

    /// How a call starts, as a regular expression, for the grammar to wait
    /// for in place of llama.cpp's. That one holds the reply to the form of a
    /// call from `{"name":` on, which made one of a cat described in JSON.
    /// This does from the first letters of a function's name on: enough to
    /// put right a name the model gets wrong, "readfile".
    std::string pattern() const;

    /// The next of the reply, as the parser is to have it. What may be the
    /// start of a call is kept until enough of it has come to tell.
    std::string feed(std::string_view text);

    /// What was kept, once nothing more is coming.
    std::string flush();

    /// `text` as the model wrote it.
    static std::string put_back(std::string text);

private:
    enum class Opens { No, Perhaps, Yes };

    /// Whether a call starts at the brace `text` begins with.
    Opens opens(std::string_view text) const;

    std::string              field_;
    std::vector<std::string> starts_;           ///< how the functions' names begin
    std::string              held_;
    bool                     called_ = false;   ///< a call has started, and the braces are its own
};

class BareCallReader {
public:
    explicit BareCallReader(const std::vector<std::string>& functions);

    /// What goes ahead of a model's instructions to tell it of `tools`, the
    /// text of a list of them in OpenAI's shape: the words it was trained on.
    static std::string told(const std::string& tools);

    /// The next of the reply: its words, and the calls as they are written.
    /// What is said after a call is left out. It is what the model makes up
    /// for an answer to it.
    std::vector<OpenChatDelta> feed(std::string_view text);

    /// What was kept because it might have been the start of a call.
    std::vector<OpenChatDelta> flush();

private:
    void read(std::vector<OpenChatDelta>& out, bool last);

    std::vector<std::string> starts_;
    std::string              held_;
    int                      calls_   = 0;       ///< how many there have been
    int                      depth_   = 0;       ///< how many braces of the last one's arguments are open
    bool                     quoted_  = false;   ///< in a string in them
    bool                     escaped_ = false;   ///< after a backslash in one
    bool                     over_    = false;   ///< something was said after a call
};

}  // namespace crucible
