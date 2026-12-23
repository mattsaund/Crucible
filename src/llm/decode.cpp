// SPDX-License-Identifier: MIT
//
// See decode.hpp.
#include "crucible/llm/decode.hpp"

#include "crucible/runtime/trial.hpp"

namespace crucible {

Batch::Batch(llama_context* ctx) : ctx_(ctx), batch_(llama_batch_ext_init(ctx)) {}

Batch::~Batch() { llama_batch_ext_free(batch_); }

void Batch::clear() {
    llama_batch_ext_clear(batch_);
    size_ = 0;
}

int Batch::add(llama_token token, std::size_t position, llama_seq_id seq, bool output) {
    const std::int32_t at = llama_batch_ext_add_token(batch_, seq, token);
    if (at < 0) {
        return -1;
    }
    const auto place = static_cast<llama_pos>(position);
    llama_batch_ext_set_pos(batch_, at, &place);
    llama_batch_ext_set_output_logits(batch_, at, output);
    ++size_;
    return at;
}

void Batch::follow(const llama_token* tokens, std::size_t count) {
    clear();
    const auto next = static_cast<std::size_t>(llama_memory_seq_pos_max(llama_get_memory(ctx_), 0) + 1);
    for (std::size_t i = 0; i < count; ++i) {
        add(tokens[i], next + i, 0, i + 1 == count);
    }
}

std::int32_t Batch::read() {
    if (trial::settled()) {
        return llama_process(ctx_, LLAMA_PROCESS_TYPE_DECODE, batch_);
    }
    const trial::Step  step("answering");
    const std::int32_t status = llama_process(ctx_, LLAMA_PROCESS_TYPE_DECODE, batch_);
    llama_synchronize(ctx_);
    if (status == 0) {
        trial::worked();
    }
    return status;
}

}  // namespace crucible
