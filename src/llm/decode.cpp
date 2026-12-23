// SPDX-License-Identifier: MIT
//
// See decode.hpp.
#include "crucible/llm/decode.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <exception>
#include <iterator>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <ggml.h>

#include "crucible/runtime/trial.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/log.hpp"

namespace crucible {
namespace {

/// The contexts a card gave up on, and why. Read before every pass, so what
/// says there are none is not behind the lock.
std::mutex                                  g_failures_lock;
std::map<const llama_context*, std::string> g_failures;
std::atomic<bool>                           g_any_failed{false};

/// This thread is inside on_card.
thread_local bool t_on_card = false;

/// Whoever was told of ggml's aborts before.
std::atomic<ggml_abort_callback_t> g_before{nullptr};

struct CardGaveUp : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Whether what gave up, "file:line: what it said", can be left by throwing:
/// a card's backend, and llama.cpp itself on the way there, all of which work
/// on the thread that called them. The processor's do not. They share the
/// work with threads that would wait for this one for ever.
///
/// Not on Windows, where the compiler is told that no function of a C
/// interface throws, and what is on the way out may not be put away.
bool can_be_left([[maybe_unused]] std::string_view message) {
#if defined(_WIN32)
    return false;
#else
    static constexpr std::string_view kFiles[] = {
        "ggml-cuda", "ggml-hip", "ggml-vulkan", "ggml-metal", "ggml-sycl", "ggml-opencl",
        "ggml-backend", "ggml-alloc", "llama-", "clip", "mtmd",
    };
    // The file's own name and its folder's: the path before them can be any.
    std::size_t end = 0;   // of "path/to/ggml-cuda/ggml-cuda.cu", before the line
    for (std::size_t at = message.find(':'); at != std::string_view::npos; at = message.find(':', at + 1)) {
        if (at + 1 < message.size() && message[at + 1] >= '0' && message[at + 1] <= '9') {
            end = at;
            break;
        }
    }
    const std::string_view path  = message.substr(0, end);
    const std::size_t      name  = path.find_last_of("/\\");
    const std::size_t      above = name == std::string_view::npos || name == 0 ? name : path.find_last_of("/\\", name - 1);
    const std::string_view file  = above == std::string_view::npos ? path : path.substr(above + 1);
    return std::any_of(std::begin(kFiles), std::end(kFiles),
                       [file](std::string_view one) { return file.find(one) != std::string_view::npos; });
#endif
}

void on_abort(const char* message) {
    const std::string said = message != nullptr ? message : "";
    if (t_on_card && can_be_left(said)) {
        throw CardGaveUp(said);
    }
    if (const ggml_abort_callback_t before = g_before.load(); before != nullptr) {
        before(message);
        return;
    }
    std::fprintf(stderr, "%s\n", said.c_str());
}

/// `what` gave up, and the errors that went before, for whoever asked.
std::string in_words(const std::string& what) {
    const auto full = [](const std::string& line) {
        const std::string lower = format::to_lower(line);
        return lower.find("out of memory") != std::string::npos || lower.find("outofdevicememory") != std::string::npos;
    };
    const std::vector<std::string>& errors = reported_errors();
    if (full(what) || std::any_of(errors.begin(), errors.end(), full)) {
        return "the graphics card ran out of memory";
    }
    std::string first = errors.empty() ? what : errors.front();
    while (!first.empty() && (first.back() == '\n' || first.back() == ' ')) {
        first.pop_back();
    }
    return "the graphics card gave up: " + first;
}

}  // namespace

int outputs_at_once(int sequences) {
    // Sixteen labels of up to five tokens in one pass, which is most rosters.
    return sequences > 1 ? std::max(64, sequences) : 1;
}

std::vector<std::string>& reported_errors() {
    thread_local std::vector<std::string> errors;
    return errors;
}

void listen_for_aborts() {
    const ggml_abort_callback_t before = ggml_set_abort_callback(on_abort);
    if (before != on_abort) {
        g_before.store(before);
    }
}

std::int32_t on_card(llama_context* ctx, const std::function<std::int32_t()>& work) {
    if (!gave_up(ctx).empty()) {
        return -1;
    }
    struct Inside {
        bool before = std::exchange(t_on_card, true);
        ~Inside() { t_on_card = before; }
    } const inside;
    reported_errors().clear();
    std::string what;
    try {
        return work();
    } catch (const std::exception& e) {
        what = e.what();
    }
    const std::string why = in_words(what);
    log::note(why + " (" + what + ")");
    const std::lock_guard<std::mutex> lock(g_failures_lock);
    g_failures[ctx] = why;
    g_any_failed.store(true);
    return -1;
}

std::string gave_up(const llama_context* ctx) {
    if (!g_any_failed.load()) {
        return {};
    }
    const std::lock_guard<std::mutex> lock(g_failures_lock);
    const auto found = g_failures.find(ctx);
    return found == g_failures.end() ? std::string() : found->second;
}

void free_context(llama_context* ctx) {
    if (ctx == nullptr) {
        return;
    }
    llama_free(ctx);
    if (g_any_failed.load()) {
        const std::lock_guard<std::mutex> lock(g_failures_lock);
        g_failures.erase(ctx);
        g_any_failed.store(!g_failures.empty());
    }
}

Batch::Batch(llama_context* ctx, int outputs)
    : ctx_(ctx),
      batch_(llama_batch_ext_init(ctx)),
      most_(outputs > 0 ? outputs : outputs_at_once(static_cast<int>(llama_n_seq_max(ctx)))) {}

Batch::~Batch() { llama_batch_ext_free(batch_); }

void Batch::clear() {
    llama_batch_ext_clear(batch_);
    size_    = 0;
    outputs_ = 0;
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
    outputs_ += output ? 1 : 0;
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
    if (outputs_ > most_) {
        return -1;
    }
    if (trial::settled()) {
        return on_card(ctx_, [this] { return llama_process(ctx_, LLAMA_PROCESS_TYPE_DECODE, batch_); });
    }
    const trial::Step  step("answering");
    const std::int32_t status = on_card(ctx_, [this] {
        const std::int32_t read = llama_process(ctx_, LLAMA_PROCESS_TYPE_DECODE, batch_);
        llama_synchronize(ctx_);
        return read;
    });
    if (status == 0) {
        trial::worked();
    }
    return status;
}

}  // namespace crucible
