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

#include <llama.h>

namespace crucible {

/// The tokens of one pass, each with its place in a sequence. Holds as many
/// as the context's batch does.
class Batch {
public:
    explicit Batch(llama_context* ctx);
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

    /// Read it. 0 when that went well: see llama_process for the rest.
    ///
    /// The first on a runtime fetched for this Crucible is written down as
    /// something that may take the program with it, and waited for, since a
    /// card does its work after the call has returned: see runtime/trial.hpp.
    std::int32_t read();

private:
    llama_context*   ctx_;
    llama_batch_ext* batch_;
    int              size_ = 0;
};

}  // namespace crucible
