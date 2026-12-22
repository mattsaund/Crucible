// SPDX-License-Identifier: MIT
// Small text helpers that are worth testing on their own.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace crucible::detail {

/// Step one codepoint left through `text` from byte offset `index`.
/// Moving by bytes would drop a cursor into the middle of a character.
std::size_t utf8_prev(const std::string& text, std::size_t index);

/// Step one codepoint right through `text` from byte offset `index`.
std::size_t utf8_next(const std::string& text, std::size_t index);

/// Number of bytes in the UTF-8 sequence that starts with `lead`.
/// A stray continuation byte reports 1 so callers make progress instead of
/// stalling on malformed input.
int utf8_length(unsigned char lead);

/// Split `buffer` into a prefix of complete UTF-8 sequences and a remainder.
///
/// A single model token can end in the middle of a codepoint, so emitting raw
/// pieces would print replacement characters mid-word. The incomplete tail is
/// left in `buffer` until the bytes that finish it arrive.
///
/// Returns the complete prefix and erases it from `buffer`.
std::string take_complete_utf8(std::string& buffer);

/// Whether every byte of `text` is part of a well-formed UTF-8 sequence.
bool is_utf8(std::string_view text);

/// `text`, with each byte that is not part of a well-formed UTF-8 sequence
/// replaced by U+FFFD.
///
/// Everything Crucible keeps -- a session, a Bench result, the config -- is
/// JSON, and JSON is UTF-8: a string that is not refuses to be written, and
/// refusing threw from whichever thread was saving. Text from outside -- a
/// file read into a turn, what a command printed, the end of a reply cut off
/// mid-character -- is made UTF-8 where it comes in.
std::string scrub_utf8(std::string_view text);

/// What a command printed, as UTF-8. On Windows a console program writes in
/// the console's code page -- an English `dir` puts 0xFF between thousands --
/// so output that is not already UTF-8 is read in that code page. Elsewhere it
/// is scrubbed.
std::string console_to_utf8(std::string_view text);

/// `text` as a PowerShell single-quoted literal, quotes included. Nothing in
/// one is expanded -- no `$(...)`, no variables -- and the only character
/// that ends it is a quote, doubled here to be a quote. PowerShell counts the
/// curly ones as quotes too (U+2018 to U+201B), so "don’t" would have ended
/// the string and the rest been read as script; they are doubled as well.
std::string powershell_literal(std::string_view text);

/// Whether `text` has fallen into a loop: its last `span` bytes appear at
/// least `times` times in its last `window`. A model decoding greedily that
/// starts to say the same lines over has no way out, and says them until its
/// budget is spent; an answer that is going somewhere does not repeat the
/// same 160 bytes eight times. Any loop shorter than an eighth of the window
/// is caught, however short its period.
bool ends_in_loop(std::string_view text, std::size_t span = 160, int times = 8,
                  std::size_t window = 16384);

/// Where the first of `words` to come in `text` starts, or npos.
std::size_t first_of(std::string_view text, const std::vector<std::string>& words);

/// How much of `text`, from its start, no more of it can turn into one of
/// `words`: all of it but the longest end that one of them starts with. A
/// word starts on a character's first byte, so this ends on a whole one.
std::size_t sure_of(std::string_view text, const std::vector<std::string>& words);

/// Watches text for one of a few words as it streams: hands on what cannot be
/// the start of one, holds back what still might be, and says when one has
/// been met, which ends the text before it. A request's stop sequences, and
/// a model's end of turn that comes spelled out (see llm/turn_end.hpp).
class Stops {
public:
    Stops() = default;
    explicit Stops(std::vector<std::string> words) : words_(std::move(words)) {}

    /// What of `chunk`, with whatever was held back, is safe to pass on.
    std::string feed(std::string_view chunk);

    /// What was held back, once nothing more is coming.
    std::string flush() { return met_ ? std::string() : std::exchange(held_, {}); }

    bool met() const { return met_; }

private:
    std::vector<std::string> words_;
    std::string              held_;
    bool                     met_ = false;
};

}  // namespace crucible::detail
