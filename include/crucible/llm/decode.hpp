// SPDX-License-Identifier: MIT
//
// One pass of a model: the tokens it reads, and reading them.
//
// The one place that makes a llama.cpp batch and has it processed. A released
// Crucible is built again with every newer llama.cpp (runtime/llama_versions.hpp),
// so what llama.cpp means to take away -- llama_batch and llama_decode, marked
// so since before b12721 -- is not used, and what it changes is changed here.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <llama.h>

namespace crucible {

/// The most outputs one pass asks for on a context with `sequences` of them,
/// and what such a context is made with room for.
///
/// An output is a score for every word the model knows. llama.cpp sets room
/// aside for each one a pass may ask for, on the card that holds the output,
/// and unless told otherwise that is one for every token of the micro-batch:
/// 393 MiB for gpt-oss-20b, where a chat asks for the last token's and no
/// other. A context with several sequences writes a reply on each of them, or
/// scores a roster's labels side by side, a few tokens a label.
int outputs_at_once(int sequences);

/// The errors llama.cpp has reported on this thread since the list was last
/// cleared, a few at most: why a load or a pass failed, which what it returns
/// does not say.
std::vector<std::string>& reported_errors();

/// Runs `work`, something the cards compute for `ctx`, and hands back what it
/// returned, or -1 when a card gave up in the middle of it.
///
/// A card out of memory is one. What a model holds is there from its load,
/// but its kernels take scratch space as they run, and by then another
/// program, a game that was started, may have taken what was free. llama.cpp
/// ends the program over that (GGML_ABORT), and Vulkan throws. Here the pass
/// ends instead, `ctx` is not computed on again, and gave_up says why. What
/// the model holds is in no state anybody knows, so it is to be let go: see
/// LoadedModel::failed.
std::int32_t on_card(llama_context* ctx, const std::function<std::int32_t()>& work);

/// Why a card gave up on `ctx`, in words for whoever asked, or nothing when
/// none has.
std::string gave_up(const llama_context* ctx);

/// llama_free, and nothing remembered of `ctx`: the next may have its address.
void free_context(llama_context* ctx);

/// Have on_card hear what ggml says as it gives up. What it says anywhere else
/// goes to whoever was listening before, and ends the program as it did.
void listen_for_aborts();

/// What Batch::read comes back with when the context has no room left for what
/// is in it: llama_decode's own number for that.
inline constexpr std::int32_t kContextFull = 1;

/// The tokens of one pass, each with its place in a sequence. Holds as many
/// as the context's batch does.
class Batch {
public:
    /// `outputs` is the most a pass may ask for, and zero is what a context
    /// with its sequences is made for. More of them than it has room for ends
    /// the program inside llama.cpp, so a pass that asks for more is not read.
    explicit Batch(llama_context* ctx, int outputs = 0);
    ~Batch();
    Batch(const Batch&)            = delete;
    Batch& operator=(const Batch&) = delete;

    void clear();
    int  size() const { return size_; }

    /// `token`, at `position` of sequence `seq`, and whether its output is
    /// wanted. Its place in the batch, for llama_get_logits_ith; -1 when the
    /// batch is full or the context has no such sequence.
    int add(llama_token token, std::size_t position, llama_seq_id seq, bool output);

    /// In place of what is here, `count` tokens of the first sequence, read on
    /// from where its cache ends. The last one's output is wanted.
    void follow(const llama_token* tokens, std::size_t count);

    /// Read it. 0 when that went well: see llama_process for the rest, and -1
    /// as well for a pass that asks for more outputs than there is room for,
    /// and for one a card gave up on (see on_card).
    ///
    /// The first on a runtime fetched for this Crucible is written down as
    /// something that may take the program with it, and waited for, since a
    /// card does its work after the call has returned: see runtime/trial.hpp.
    std::int32_t read();

private:
    llama_context*   ctx_;
    llama_batch_ext* batch_;
    int              size_    = 0;
    int              outputs_ = 0;   // asked for in this pass
    int              most_;          // and the most one may ask for
};

}  // namespace crucible
