// SPDX-License-Identifier: MIT
//
// Generating text from a loaded model.
//
// The loop is deliberately plain: feed the prompt, then sample a token at a
// time. What the KV cache already holds of the prompt is kept rather than fed
// again -- a conversation resends its whole history each turn, and all but the
// newest exchange of it is already there. See reuse_prefix, and
// LoadedModel::cached_ for why that bookkeeping is never a guess.
#include "crucible/llm/loaded_model.hpp"

#include <algorithm>
#include <utility>
#include <chrono>
#include <cmath>
#include <mutex>
#include <vector>

#include <llama.h>

#if defined(CRUCIBLE_HAS_MTMD)
#include <mtmd-helper.h>
#include <mtmd.h>
#endif

#include "crucible/llm/decode.hpp"
#include "crucible/llm/sampling.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/platform.hpp"

namespace crucible {
namespace {

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

std::string piece_for(const llama_vocab* vocab, llama_token token) {
    std::string piece(64, '\0');
    int written = llama_token_to_piece(vocab, token, piece.data(),
                                       static_cast<int32_t>(piece.size()), 0, false);
    if (written < 0) {
        piece.resize(static_cast<std::size_t>(-written));
        written = llama_token_to_piece(vocab, token, piece.data(),
                                       static_cast<int32_t>(piece.size()), 0, false);
    }
    piece.resize(written > 0 ? static_cast<std::size_t>(written) : 0);
    return piece;
}

std::vector<llama_token> tokenize(const llama_vocab* vocab, const std::string& text,
                                  bool add_special) {
    // A negative return is llama.cpp telling us how much room it actually needs.
    int needed = -llama_tokenize(vocab, text.data(), static_cast<int32_t>(text.size()),
                                 nullptr, 0, add_special, true);
    if (needed <= 0) {
        return {};
    }
    std::vector<llama_token> tokens(static_cast<std::size_t>(needed));
    const int written = llama_tokenize(vocab, text.data(), static_cast<int32_t>(text.size()),
                                       tokens.data(), needed, add_special, true);
    tokens.resize(written > 0 ? static_cast<std::size_t>(written) : 0);
    return tokens;
}

/// How many prompt prefixes scoring keeps. See LoadedModel::kept_.
constexpr std::size_t kKeptPrompts = 6;

/// What a logit at one position is less, to be a natural log-probability
/// there: the log of the softmax's denominator. Once per position, however
/// many labels are scored at it -- a pass over the whole vocabulary, 201,088
/// entries on gpt-oss.
float log_normalizer(const float* logits, int n_vocab) {
    const float highest = *std::max_element(logits, logits + n_vocab);
    float sum = 0.0F;
    for (int i = 0; i < n_vocab; ++i) {
        sum += std::exp(logits[i] - highest);
    }
    return highest + std::log(sum);
}

/// The cache as it stands, for putting back later: the whole of it with
/// `flags` 0, and with LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY only what a cut
/// cannot rewind -- a recurrent state, a sliding window -- which is empty of
/// everything but a header for a model with neither. Empty when llama.cpp
/// could not give it.
std::vector<std::uint8_t> state_of(llama_context* ctx, llama_state_seq_flags flags) {
    std::vector<std::uint8_t> state(llama_state_seq_get_size_ext(ctx, 0, flags));
    if (state.empty() || llama_state_seq_get_data_ext(ctx, state.data(), state.size(), 0, flags) != state.size()) {
        return {};
    }
    return state;
}

/// Put back what state_of took. False when it did not all go back, which
/// leaves the part it was putting back empty.
bool put_back(llama_context* ctx, const std::vector<std::uint8_t>& state, llama_state_seq_flags flags) {
    return !state.empty()
        && llama_state_seq_set_data_ext(ctx, state.data(), state.size(), 0, flags) == state.size();
}

}  // namespace

// ---------------------------------------------------------------------------
// GenerationStats
// ---------------------------------------------------------------------------

double GenerationStats::tokens_per_second() const {
    if (output_ms <= 0.0 || output_tokens <= 0) {
        return 0.0;
    }
    return static_cast<double>(output_tokens) * 1000.0 / output_ms;
}

// ---------------------------------------------------------------------------
// LoadedModel
// ---------------------------------------------------------------------------

LoadedModel::LoadedModel(llama_model* model, llama_context* ctx, std::string path)
    : model_(model), ctx_(ctx), path_(std::move(path)) {}

LoadedModel::~LoadedModel() {
    serving_.reset();   // its context reads these weights
    free_context(embedder_);
#if defined(CRUCIBLE_HAS_MTMD)
    if (vision_ != nullptr) {
        mtmd_free(vision_);
    }
#endif
    free_context(ctx_);
    if (model_ != nullptr && owns_model_) {
        llama_model_free(model_);
        util::give_back_memory();
    }
}

std::string LoadedModel::failed() const {
    const std::string why = gave_up(ctx_);
    return why.empty() && embedder_ != nullptr ? gave_up(embedder_) : why;
}

int LoadedModel::count_tokens(const std::string& text) const {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    const llama_vocab* vocab = llama_model_get_vocab(model_);
    if (vocab == nullptr || text.empty()) {
        return 0;
    }
    return static_cast<int>(tokenize(vocab, text, false).size());
}

bool LoadedModel::sees_images() const {
#if defined(CRUCIBLE_HAS_MTMD)
    return vision_ != nullptr && mtmd_support_vision(vision_);
#else
    return false;
#endif
}

ChatResult LoadedModel::chat(const ChatRequest& request, const ChatSink& sink) {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    const reasoning::Profile profile = reasoning();
    const std::string        level   = reasoning::nearest(profile.levels, request.effort);
    const bool               off     = request.thinking == "off" || request.effort == "none";
    if (!level.empty() || (off && profile.can_switch()) || by_its_template()) {
        if (std::optional<ChatResult> answered = chat_as_told(request, sink)) {
            return *std::move(answered);
        }
        // Its template will not write this conversation, so nothing can be
        // switched. The effort is left where gpt-oss looks for it.
        if (!level.empty()) {
            const std::vector<ChatMessage> messages = detail::with_effort(request.messages, level);
            return chat_as_listed(ChatRequest{messages, request.params, {}, {}, request.passing}, sink);
        }
    }
    return chat_as_listed(request, sink);
}

ChatResult LoadedModel::chat_as_listed(const ChatRequest& request, const ChatSink& sink) {
    if (sees_images()
        && std::any_of(request.messages.begin(), request.messages.end(),
                       [](const ChatMessage& m) { return !m.images.empty(); })) {
        return chat_with_pictures(request, sink);
    }
    ChatResult             result;
    const TurnEnd&         end = turn_end();
    const detail::Aborting aborting(ctx_, sink.cancel);
    // Measured before it is read, as open_chat does and for the same reason.
    std::vector<llama_token> tokens = prompt_tokens(format_chat(request.messages, /*add_assistant_prefix=*/true));
    if (static_cast<int>(tokens.size()) >= context_size()) {
        result.too_long = static_cast<int>(tokens.size());
        result.error    = detail::does_not_fit(context_size(), result.too_long);
        return result;
    }
    passing_ = request.passing;
    if (read_tokens(std::move(tokens), request.params, sink.cancel, result.stats, sink.on_reading)) {
        result.error = sample(request.params, sink.on_text, sink.cancel, {}, end, result.stats);
    } else if (result.error = failed(); result.error.empty() && !result.stats.canceled) {
        result.error = "the model could not read the prompt";
    }
    return result;
}

int LoadedModel::prompt_tokens(const std::vector<ChatMessage>& messages) const {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    return count_tokens(format_chat(messages, /*add_assistant_prefix=*/true));
}

int LoadedModel::context_size() const {
    return static_cast<int>(llama_n_ctx(ctx_));
}

std::uint64_t LoadedModel::params() const { return llama_model_n_params(model_); }
std::uint64_t LoadedModel::bytes()  const { return llama_model_size(model_); }

bool LoadedModel::takes_effort() const {
    return reasoning().takes_effort();
}

reasoning::Profile LoadedModel::reasoning() const {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    if (!reasoning_) {
        const char* tmpl = llama_model_chat_template(model_, nullptr);
        reasoning_       = reasoning::from_template(tmpl != nullptr ? std::string(tmpl) : std::string());
    }
    return *reasoning_;
}

const TurnEnd& LoadedModel::turn_end() const {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    if (!turn_end_) {
        const char* source = llama_model_chat_template(model_, nullptr);
        // One that is not on the list is written by its template, which is
        // asked there anyway.
        ConversationWriter written;
        if (source == nullptr || detail::listed_format(source)) {
            written = [this](const std::vector<ChatMessage>& messages, bool opening) {
                return format_chat(messages, opening);
            };
        }
        turn_end_ = turn_end_of(model_, written);
        // Its messages are told apart by their markers, so by a vocabulary
        // that has them.
        const llama_vocab* vocab = llama_model_get_vocab(model_);
        turn_end_->harmony = source != nullptr && detail::is_harmony(source)
                          && tokenize(vocab, "<|channel|>", /*add_special=*/false).size() == 1
                          && tokenize(vocab, "<|message|>", /*add_special=*/false).size() == 1;
    }
    return *turn_end_;
}

std::string LoadedModel::format_chat(const std::vector<ChatMessage>& messages,
                                     bool add_assistant_prefix) const {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    std::vector<llama_chat_message> native;
    native.reserve(messages.size());
    for (const ChatMessage& message : messages) {
        native.push_back({message.role.c_str(), message.content.c_str()});
    }

    // A GGUF without an embedded template still has to be usable, so fall back
    // to ChatML rather than refusing to run the model.
    const char* tmpl = llama_model_chat_template(model_, nullptr);
    if (tmpl == nullptr) {
        tmpl = "chatml";
    }
    // gpt-oss is written here rather than by llama.cpp, whose Harmony puts an
    // earlier answer on no channel and ends it with <|return|>, the token that
    // ends a reply being written and, as the model's own template says, never
    // one it reads. So every turn after the first showed it a conversation
    // unlike any it was trained on.
    if (detail::is_harmony(tmpl)) {
        return detail::harmony_chat(messages, add_assistant_prefix);
    }

    std::size_t capacity = 0;
    for (const ChatMessage& message : messages) {
        capacity += message.role.size() + message.content.size() + 32;
    }
    std::string buffer(std::max<std::size_t>(capacity * 2, 1024), '\0');

    int written = llama_chat_apply_template(tmpl, native.data(), native.size(),
                                            add_assistant_prefix, buffer.data(),
                                            static_cast<int32_t>(buffer.size()));
    if (written > static_cast<int>(buffer.size())) {
        buffer.resize(static_cast<std::size_t>(written));
        written = llama_chat_apply_template(tmpl, native.data(), native.size(),
                                            add_assistant_prefix, buffer.data(),
                                            static_cast<int32_t>(buffer.size()));
    }
    if (written < 0) {
        // Not on that list, so the template itself has to write it.
        if (std::string own = in_its_template(messages, add_assistant_prefix); !own.empty()) {
            return own;
        }
        // Last resort: a plain transcript. Worse quality than the real
        // template, but it still produces an answer.
        std::string plain;
        for (const ChatMessage& message : messages) {
            plain += message.role + ": " + message.content + "\n";
        }
        if (add_assistant_prefix) {
            plain += "assistant: ";
        }
        return plain;
    }

    buffer.resize(static_cast<std::size_t>(written));
    return buffer;
}

namespace detail {

bool listed_format(const char* chat_template) {
    const llama_chat_message one{"user", "Hello"};
    return llama_chat_apply_template(chat_template, &one, 1, /*add_ass=*/true, nullptr, 0) >= 0;
}

bool is_harmony(std::string_view chat_template) {
    return chat_template.find("<|start|>") != std::string_view::npos
        && chat_template.find("<|channel|>") != std::string_view::npos;
}

std::string harmony_chat(const std::vector<ChatMessage>& messages, bool add_assistant_prefix) {
    std::string out;
    for (const ChatMessage& message : messages) {
        // The answer alone: the working that led to it is never shown again,
        // as the model's template drops it from every earlier turn.
        out += message.role == "assistant" ? "<|start|>assistant<|channel|>final<|message|>"
                                           : "<|start|>" + message.role + "<|message|>";
        out += message.content;
        out += "<|end|>";
    }
    if (add_assistant_prefix) {
        out += "<|start|>assistant";
    }
    return out;
}

std::vector<ChatMessage> with_effort(std::vector<ChatMessage> messages, const std::string& level) {
    const std::string line = "Reasoning: " + level;
    for (ChatMessage& message : messages) {
        if (message.role == "system") {
            message.content += "\n" + line;
            return messages;
        }
    }
    messages.insert(messages.begin(), ChatMessage{"system", line});
    return messages;
}

std::size_t reusable_prefix(const std::vector<llama_token>& cached,
                            const std::vector<llama_token>& wanted) {
    std::size_t common = 0;
    while (common < cached.size() && common < wanted.size() &&
           cached[common] == wanted[common]) {
        ++common;
    }
    if (common == wanted.size() && common > 0) {
        --common;  // see the header: never the whole prompt
    }
    return common;
}

bool holds_window(std::int32_t oldest, std::size_t position, std::int32_t window, bool chunked) {
    if (window <= 0) {
        return true;
    }
    const auto at   = static_cast<std::int64_t>(position);
    const auto from = chunked ? at / window * window : std::max<std::int64_t>(0, at - window);
    return oldest >= 0 && oldest <= from;
}

bool chunked_window(const llama_model* model) {
    char      architecture[32] = {};
    const int length = llama_model_meta_val_str(model, "general.architecture", architecture, sizeof(architecture));
    return length > 0 && std::string_view(architecture) == "llama4";
}

// Stop asked inside a decode as well as between them. A batch of prompt is
// one call, and on the processor one call of a large model's prompt is
// seconds -- long enough that a Stop which only looks between batches reads
// as a window that has stopped listening. The backends that run on the
// processor poll this between the operations of a graph; on a card it is the
// check between batches that does the work.
Aborting::Aborting(llama_context* ctx, const CancelCallback& cancel) : ctx_(ctx) {
    if (cancel) {
        llama_set_abort_callback(
            ctx_, [](void* data) { return (*static_cast<const CancelCallback*>(data))(); },
            const_cast<CancelCallback*>(&cancel));
    }
}

Aborting::~Aborting() { llama_set_abort_callback(ctx_, nullptr, nullptr); }

}  // namespace detail

std::size_t LoadedModel::reuse_prefix(const std::vector<llama_token>& tokens) {
    llama_memory_t memory = llama_get_memory(ctx_);

    const std::size_t common = detail::reusable_prefix(cached_, tokens);
    // After a decode that did not finish, only a checkpoint is the truth: the
    // state is put back as it was there, whatever else would do.
    if (std::exchange(rewind_, false)) {
        if (const std::size_t held = back_to_checkpoint(common); held > 0) {
            return held;
        }
        llama_memory_clear(memory, true);
        forget();
        return 0;
    }
    if (common > 0 && common == cached_.size() && reads_on_from(common)) {
        // Nothing to remove when the new prompt simply continues the old one,
        // which is what a conversation growing by a turn looks like. Even a
        // window cache can go on from its own end: it always keeps the window
        // before it. Asked all the same, since the next token goes wherever
        // the cache ends, whatever left it there.
        return common;
    }
    if (common > 0) {
        // Otherwise the tail has to go, and that can fail. A recurrent model
        // keeps a state rather than a per-token cache, and a state cannot be
        // rewound to an arbitrary point: llama.cpp says so by returning false.
        // A window cache fails without saying so -- the cut succeeds, and the
        // first token read again looks back at positions that are gone -- so
        // it is asked first whether it still holds them.
        const auto at = static_cast<llama_pos>(common);
        if (holds_window_before(common) && llama_memory_seq_rm(memory, 0, at, -1) && reads_on_from(common)) {
            cached_.resize(common);
            while (!checkpoints_.empty() && checkpoints_.back().tokens > common) {
                checkpoints_.pop_back();
            }
            return common;
        }
        // Where a cut alone cannot do it, a checkpoint puts back what the cut
        // cannot, as it stood when it was taken, and only what came after
        // that is read again.
        if (const std::size_t held = back_to_checkpoint(common); held > 0) {
            return held;
        }
    }

    // And the honest answer to a cache that cannot go back is to start again
    // from cold.
    llama_memory_clear(memory, true);
    forget();
    return 0;
}

bool LoadedModel::holds_window_before(std::size_t position) const {
    const llama_pos window = llama_model_n_swa(model_);
    return window <= 0
        || detail::holds_window(llama_memory_seq_pos_min(llama_get_memory(ctx_), 0), position, window,
                                detail::chunked_window(model_));
}

bool LoadedModel::reads_on_from(std::size_t position) const {
    // The newest position a window cache holds is its window half's, and
    // -1 when that half is empty: the next token was numbered 0 after a cut
    // that left it nothing, with the whole conversation in the other half.
    const llama_pos next = llama_memory_seq_pos_max(llama_get_memory(ctx_), 0) + 1;
    return next == static_cast<llama_pos>(position) && (position == 0 || holds_window_before(position));
}

bool LoadedModel::needs_checkpoints() const {
    return window_cache_ || llama_model_is_recurrent(model_) || llama_model_is_hybrid(model_);
}

namespace {
/// How many checkpoints are kept, and how much of the machine's memory they
/// may take before there are only two of them. A recurrent state is a few
/// megabytes on a small model and a hundred or so on a large one, and a large
/// model's window more than that.
constexpr std::size_t kCheckpoints     = 4;
constexpr std::size_t kCheckpointBytes = std::size_t{768} << 20U;
}  // namespace

void LoadedModel::keep_checkpoint() {
    if (!needs_checkpoints() || cached_.empty()
        || (!checkpoints_.empty() && checkpoints_.back().tokens == cached_.size())) {
        return;   // a cut rewinds it to anywhere, or it is kept here already
    }
    std::vector<std::uint8_t> state = state_of(ctx_, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY);
    if (state.empty()) {
        return;
    }
    checkpoints_.push_back({cached_.size(), std::move(state)});
    std::size_t held = 0;
    for (const Checkpoint& one : checkpoints_) {
        held += one.state.size();
    }
    while (checkpoints_.size() > kCheckpoints || (checkpoints_.size() > 2 && held > kCheckpointBytes)) {
        held -= checkpoints_[1].state.size();
        checkpoints_.erase(checkpoints_.begin() + 1);
    }
}

std::size_t LoadedModel::back_to_checkpoint(std::size_t position) {
    while (!checkpoints_.empty() && checkpoints_.back().tokens > position) {
        checkpoints_.pop_back();
    }
    if (checkpoints_.empty()) {
        return 0;
    }
    const Checkpoint& last = checkpoints_.back();
    if (!put_back(ctx_, last.state, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY)
        || !llama_memory_seq_rm(llama_get_memory(ctx_), 0, static_cast<llama_pos>(last.tokens), -1)) {
        return 0;
    }
    cached_.resize(last.tokens);
    return last.tokens;
}

void LoadedModel::forget() {
    cached_.clear();
    checkpoints_.clear();
    rewind_ = false;
}

void LoadedModel::keep_what_was_read() {
    if (!failed().empty()) {
        forget();   // nothing on the card is to be trusted, nor touched
        return;
    }
    if (!llama_model_is_recurrent(model_) && !llama_model_is_hybrid(model_)) {
        // llama.cpp takes the positions of a micro-batch it did not finish
        // back out of the cache itself; this cut makes sure of it, and of the
        // rest of a decode of several. That leaves the cache ending where
        // cached_ does, unless it is a window cache: llama.cpp puts each
        // micro-batch of a decode in before it works it out, over cells the
        // window before it no longer looks at, and takes back only the one
        // it stopped in. One stopped after others of the same decode leaves
        // the window before where this cuts to written over, or the window
        // half of the cache empty, and the next token read at position 0.
        if (llama_memory_seq_rm(llama_get_memory(ctx_), 0, static_cast<llama_pos>(cached_.size()), -1)
            && reads_on_from(cached_.size())) {
            return;
        }
    }
    // A recurrent state cannot be cut back, and may have been half changed;
    // a window written over cannot be read again. Either goes back to the
    // checkpoint taken near the end of the prompt, and the next round reads
    // on from there; with none, the model starts over.
    if (!checkpoints_.empty() && checkpoints_.back().tokens <= cached_.size()) {
        cached_.resize(checkpoints_.back().tokens);
        rewind_ = true;
    } else {
        forget();
    }
}

bool LoadedModel::read(const std::vector<llama_token>& tokens, std::size_t from, std::size_t to,
                       const CancelCallback& cancel) {
    const std::size_t batch_size = std::max<std::size_t>(1, llama_n_batch(ctx_));
    Batch             batch(ctx_);
    for (std::size_t offset = from; offset < to; offset += batch_size) {
        if (cancel && cancel()) {
            return false;
        }
        batch.follow(tokens.data() + offset, std::min(batch_size, to - offset));
        if (batch.read() != 0) {
            return false;
        }
    }
    return true;
}

bool LoadedModel::recall(const std::vector<llama_token>& tokens, std::size_t count,
                         const CancelCallback& cancel) {
    const auto same = [&](const KeptPrompt& kept) {
        return kept.tokens.size() == count && std::equal(kept.tokens.begin(), kept.tokens.end(), tokens.begin());
    };
    if (const auto found = std::find_if(kept_.begin(), kept_.end(), same); found != kept_.end()) {
        if (put_back(ctx_, found->state, 0)) {
            found->used = ++kept_clock_;
            return true;
        }
        kept_.erase(found);   // it no longer fits this context, so it is read again
    }

    llama_memory_clear(llama_get_memory(ctx_), true);
    if (!read(tokens, 0, count, cancel)) {
        return false;
    }
    std::vector<std::uint8_t> state = state_of(ctx_, 0);
    if (!state.empty()) {
        if (kept_.size() >= kKeptPrompts) {
            kept_.erase(std::min_element(kept_.begin(), kept_.end(), [](const KeptPrompt& a, const KeptPrompt& b) {
                return a.used < b.used;
            }));
        }
        kept_.push_back(KeptPrompt{std::vector<llama_token>(tokens.begin(), tokens.begin() + static_cast<long>(count)),
                                   std::move(state), ++kept_clock_});
    }
    return true;
}

std::vector<float> LoadedModel::score_labels(const std::string& prompt,
                                             const std::vector<std::string>& labels,
                                             const CancelCallback& cancel,
                                             const std::string& prefix) {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    std::vector<float> scores(labels.size(), kUnscored);
    if (labels.empty()) {
        return scores;
    }
    // Inside a decode as well: a roster read on the processor is one of a
    // second or more, and whoever stopped it is waiting on it.
    const detail::Aborting aborting(ctx_, cancel);

    const llama_vocab* vocab = llama_model_get_vocab(model_);
    llama_memory_t     memory = llama_get_memory(ctx_);
    // Scoring leaves the cache holding labels rather than a conversation, so
    // the prefix bookkeeping is not valid across it either way.
    forget();

    std::vector<llama_token> tokens = tokenize(vocab, prompt, true);
    if (tokens.empty()) {
        llama_memory_clear(memory, true);
        return scores;
    }
    const int   context_size = static_cast<int>(llama_n_ctx(ctx_));
    std::size_t recurs       = 0;
    if (static_cast<int>(tokens.size()) >= context_size) {
        // Its head goes, and the prefix with it.
        tokens.erase(tokens.begin(),
                     tokens.end() - (context_size - std::min(256, context_size / 4)));
    } else if (!prefix.empty() && prompt.compare(0, prefix.size(), prefix) == 0) {
        // The prefix as it tokenizes inside the whole prompt: a token can
        // straddle where it ends, and only what the two agree on is the same
        // from one call to the next. Never all of the prompt, which leaves a
        // token to read for the logits to come from.
        recurs = detail::reusable_prefix(tokenize(vocab, prefix, true), tokens);
    }

    // What recurs, from where it was kept; the rest, read now.
    if (recurs == 0) {
        llama_memory_clear(memory, true);
    } else if (!recall(tokens, recurs, cancel)) {
        return scores;
    }
    if (!read(tokens, recurs, tokens.size(), cancel)) {
        return scores;
    }

    const int n_vocab = llama_vocab_n_tokens(vocab);
    const float* raw  = llama_get_logits_ith(ctx_, -1);
    if (raw == nullptr || n_vocab <= 0) {
        return scores;
    }

    // Every label's first token, from what the prompt left; the rest of each
    // label is read after the prompt and scored where it was read. A label
    // that cannot be read leaves no score worth having for the others, and a
    // route on some of its labels is a route on a guess: none, then.
    const float normalizer = log_normalizer(raw, n_vocab);
    std::vector<std::vector<llama_token>> tokenized(labels.size());
    for (std::size_t i = 0; i < labels.size(); ++i) {
        tokenized[i] = tokenize(vocab, labels[i], false);
        if (!tokenized[i].empty()) {
            scores[i] = raw[tokenized[i][0]] - normalizer;
        }
    }
    if (!score_rest(tokenized, tokens.size(), scores, cancel)) {
        return std::vector<float>(labels.size(), kUnscored);
    }
    return scores;
}

bool LoadedModel::score_rest(const std::vector<std::vector<llama_token>>& labels, std::size_t n_prompt,
                             std::vector<float>& scores, const CancelCallback& cancel) {
    llama_memory_t memory  = llama_get_memory(ctx_);
    const int      n_vocab = llama_vocab_n_tokens(llama_model_get_vocab(model_));
    const auto     end     = static_cast<llama_pos>(n_prompt);

    std::vector<std::size_t> longer;   // the labels of more than one token
    for (std::size_t i = 0; i < labels.size(); ++i) {
        if (labels[i].size() > 1) {
            longer.push_back(i);
        }
    }

    const auto branches = static_cast<std::size_t>(std::max(1U, llama_n_seq_max(ctx_)) - 1);
    if (branches > 0) {
        // Side by side, each label on a sequence of its own branched from the
        // prompt's, as many at once as the context has sequences for: one
        // decode for a roster, where one label after another took one per
        // token -- eight an order on gpt-oss, which was most of a route once
        // the prompt was kept. The prompt's own sequence is never touched, so
        // nothing has to be put back after.
        // Every token of them asks for an output, so a pass takes no more of
        // them than it has room for: a roster of longer names takes two. A
        // name longer than all of that room is scored on what fits in it.
        const auto most = static_cast<std::size_t>(
            std::max(1, std::min(static_cast<int>(llama_n_batch(ctx_)),
                                 outputs_at_once(static_cast<int>(llama_n_seq_max(ctx_))))));
        const auto rest = [&](std::size_t label) { return std::min(labels[label].size() - 1, most); };
        Batch       batch(ctx_);
        std::size_t next = 0;
        while (next < longer.size()) {
            if (cancel && cancel()) {
                return false;   // nothing half scored is handed back
            }
            std::vector<std::size_t> group;
            std::size_t              count = 0;
            while (next < longer.size() && group.size() < branches && count + rest(longer[next]) <= most) {
                count += rest(longer[next]);
                group.push_back(longer[next++]);
            }

            batch.clear();
            for (std::size_t g = 0; g < group.size(); ++g) {
                const auto branch = static_cast<llama_seq_id>(g + 1);
                llama_memory_seq_cp(memory, 0, branch, -1, -1);
                const std::vector<llama_token>& label = labels[group[g]];
                for (std::size_t t = 0; t < rest(group[g]); ++t) {
                    batch.add(label[t], static_cast<std::size_t>(end) + t, branch, true);
                }
            }
            bool read = batch.read() == 0;
            int  at   = 0;
            for (std::size_t g = 0; g < group.size(); ++g) {
                const std::vector<llama_token>& label = labels[group[g]];
                for (std::size_t t = 0; read && t < rest(group[g]); ++t, ++at) {
                    const float* logits = llama_get_logits_ith(ctx_, at);
                    read = logits != nullptr;
                    if (read) {
                        scores[group[g]] += logits[label[t + 1]] - log_normalizer(logits, n_vocab);
                    }
                }
                // A whole sequence always goes, recurrent state and all.
                llama_memory_seq_rm(memory, static_cast<llama_seq_id>(g + 1), -1, -1);
            }
            if (!read) {
                return false;
            }
        }
        return true;
    }

    // A context with the one sequence reads a label at a time on it, and cuts
    // it off again before the next. A cut is all an ordinary cache needs. A
    // recurrent state and a window cache hold what a cut cannot put back --
    // on LFM2 the cut fails outright, and each label's tokens used to stay in
    // the cache for the labels after it to be scored behind -- so those take
    // it from a copy of how the cache stood at the end of the prompt.
    const bool partial =
        window_cache_ || llama_model_is_recurrent(model_) || llama_model_is_hybrid(model_);
    const std::vector<std::uint8_t> at_prompt =
        partial && !longer.empty() ? state_of(ctx_, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY) : std::vector<std::uint8_t>();
    if (partial && !longer.empty() && at_prompt.empty()) {
        return false;
    }
    Batch batch(ctx_);
    for (const std::size_t i : longer) {
        if (cancel && cancel()) {
            return false;
        }
        const std::vector<llama_token>& label = labels[i];
        for (std::size_t t = 0; t + 1 < label.size(); ++t) {
            batch.follow(&label[t], 1);
            const float* logits = batch.read() == 0 ? llama_get_logits_ith(ctx_, -1) : nullptr;
            if (logits == nullptr) {
                return false;
            }
            scores[i] += logits[label[t + 1]] - log_normalizer(logits, n_vocab);
        }
        if (!((at_prompt.empty() || put_back(ctx_, at_prompt, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY))
              && llama_memory_seq_rm(memory, 0, end, -1))) {
            return false;
        }
    }
    return true;
}

GenerationStats LoadedModel::generate(const std::string& prompt,
                                      const ModelParams& params,
                                      const TokenCallback& on_token,
                                      const CancelCallback& cancel,
                                      const std::string& grammar,
                                      const ProgressCallback& on_reading) {
    const std::lock_guard<std::recursive_mutex> lock(use_);
    GenerationStats stats;
    const detail::Aborting aborting(ctx_, cancel);
    if (read_prompt(prompt, params, cancel, stats, on_reading)) {
        sample(params, on_token, cancel, grammar, {}, stats);
    }
    return stats;
}

namespace {
/// How far before the end of a prompt the checkpoint of a cache that cannot be
/// cut is taken: more than any template's opening of a reply.
constexpr std::size_t kCheckpointBack = 32;

/// How much two prompts have to open with alike for where they part to be
/// worth a checkpoint of its own.
constexpr std::size_t kSharedOpening = 256;
}  // namespace

std::vector<llama_token> LoadedModel::prompt_tokens(const std::string& prompt) const {
    return tokenize(llama_model_get_vocab(model_), prompt, true);
}

bool LoadedModel::read_prompt(const std::string& prompt, const ModelParams& params, const CancelCallback& cancel,
                              GenerationStats& stats, const ProgressCallback& on_reading) {
    return read_tokens(prompt_tokens(prompt), params, cancel, stats, on_reading);
}

bool LoadedModel::read_tokens(std::vector<llama_token> tokens, [[maybe_unused]] const ModelParams& params,
                              const CancelCallback& cancel, GenerationStats& stats,
                              const ProgressCallback& on_reading) {
    if (tokens.empty()) {
        llama_memory_clear(llama_get_memory(ctx_), true);
        forget();
        return false;
    }

    const int context_size = static_cast<int>(llama_n_ctx(ctx_));
    if (static_cast<int>(tokens.size()) >= context_size) {
        // Keep the tail: the newest turn matters more than the oldest.
        tokens.erase(tokens.begin(),
                     tokens.end() - (context_size - std::min(256, context_size / 4)));
    }
    stats.prompt_tokens = static_cast<int>(tokens.size());

    // Everything the context already holds of this prompt is kept. A
    // conversation resends its whole history each turn and all but the newest
    // exchange of it is identical, so on a large expert this is most of the
    // wait before the first token. See LoadedModel::cached_.
    const std::size_t shared  = detail::reusable_prefix(cached_, tokens);
    const std::size_t reused  = reuse_prefix(tokens);
    const bool        passing = std::exchange(passing_, false);
    stats.prompt_reused = static_cast<int>(reused);

    // --- prompt ingestion --------------------------------------------------
    const auto prompt_start = Clock::now();
    // As much as the context was made to take in one decode, and no more: a
    // larger chunk than that is an assert in llama_decode that ends the
    // program. That is several micro-batches (see context_params_for).
    const int batch_size = std::max(1, static_cast<int>(llama_n_batch(ctx_)));
    // A cache that cannot be cut goes back only as far as its checkpoint, and
    // the next prompt has to reach that far. The opening of the reply is not
    // written the same way in the history as at the end of a prompt (LFM2.5's
    // template ends a prompt inside a <think> that an earlier answer does not
    // have), so a checkpoint at the very end was one token past what the next
    // prompt shared, and every round read the whole conversation again. It is
    // taken a little before the end instead.
    //
    // With less than that to read, or a question asked in passing at the end
    // of it, which the next prompt will not have, it is taken before any of
    // that is read. And where this prompt parted from the last one with
    // nothing nearer to go back to, as a new chat does after what they all
    // open with, the next is likely to part as well.
    std::vector<std::size_t> marks;
    if (needs_checkpoints()) {
        const std::size_t last   = !passing && tokens.size() > reused + kCheckpointBack
                                       ? tokens.size() - kCheckpointBack
                                       : reused;
        const std::size_t parted = shared >= kSharedOpening ? shared - kCheckpointBack : 0;
        if (last == reused) {
            keep_checkpoint();
        }
        if (parted > reused && parted < last) {
            marks.push_back(parted);
        }
        if (last > reused) {
            marks.push_back(last);
        }
    }
    std::size_t next_mark = 0;
    Batch batch(ctx_);
    for (std::size_t offset = reused; offset < tokens.size();) {
        if (cancel && cancel()) {
            // Between two passes, nothing is half read: the cache holds what
            // cached_ says, and the next round reads on from its end. A
            // recurrent state put back to its checkpoint here threw away all
            // that had been read since.
            stats.canceled = true;
            stats.prompt_ms = ms_since(prompt_start);
            return false;
        }
        const std::size_t until = next_mark < marks.size() ? marks[next_mark] : tokens.size();
        const int count = static_cast<int>(
            std::min<std::size_t>(static_cast<std::size_t>(batch_size), until - offset));
        batch.follow(tokens.data() + offset, static_cast<std::size_t>(count));
        if (batch.read() != 0) {
            stats.canceled  = cancel && cancel();   // aborted from inside, by Stop
            stats.prompt_ms = ms_since(prompt_start);
            keep_what_was_read();
            return false;
        }
        cached_.insert(cached_.end(), tokens.begin() + static_cast<long>(offset),
                       tokens.begin() + static_cast<long>(offset) + count);
        offset += static_cast<std::size_t>(count);
        // Said only of a prompt that takes more than one batch: one that is
        // read in one goes too quickly for a figure to mean anything.
        if (on_reading && tokens.size() - reused > static_cast<std::size_t>(batch_size)) {
            on_reading(static_cast<float>(offset - reused) / static_cast<float>(tokens.size() - reused));
        }
        if (next_mark < marks.size() && offset == marks[next_mark]) {
            keep_checkpoint();
            ++next_mark;
        }
    }
    stats.prompt_ms = ms_since(prompt_start);
    return true;
}

std::string LoadedModel::sample(const ModelParams& params, const TokenCallback& on_token,
                                const CancelCallback& cancel, const std::string& grammar, const TurnEnd& end,
                                GenerationStats& stats) {
    const llama_vocab* vocab = llama_model_get_vocab(model_);
    const int context_size = static_cast<int>(llama_n_ctx(ctx_));
    llama_sampler* chain = llm::build_sampler_chain(vocab, params, grammar);
    struct ChainGuard {
        llama_sampler* chain;
        ~ChainGuard() { llama_sampler_free(chain); }
    } guard{chain};

    // --- token generation --------------------------------------------------
    const auto output_start = Clock::now();
    const int limit = params.max_tokens > 0 ? params.max_tokens : context_size;
    ReplyText   text(end);
    Batch       batch(ctx_);
    std::string why;

    for (int produced = 0; produced < limit; ++produced) {
        if (cancel && cancel()) {
            stats.canceled = true;
            break;
        }

        // llama_sampler_sample() accepts the token into the chain itself, so
        // there is no llama_sampler_accept() call here on purpose: a second
        // accept advances the grammar twice and empties its stack, which
        // surfaces as "Unexpected empty grammar stack after accepting piece".
        const llama_token token = llama_sampler_sample(chain, ctx_, -1);
        if (llama_vocab_is_eog(vocab, token) || end.is(token)) {
            break;
        }

        if (const std::string ready = text.feed(piece_for(vocab, token)); !ready.empty() && on_token) {
            on_token(ready);
        }

        ++stats.output_tokens;
        if (text.over()) {
            break;   // it wrote its end of turn out: see turn_end.hpp
        }
        if (produced + 1 >= limit) {
            stats.hit_limit = true;
        }

        batch.follow(&token, 1);
        if (const int went = batch.read(); went != 0) {
            why             = failed();
            stats.canceled  = why.empty() && cancel && cancel();
            stats.hit_limit = stats.hit_limit || went == kContextFull;
            keep_what_was_read();
            break;
        }
        cached_.push_back(token);
    }

    // Whatever was held back, even an incomplete character: the model is
    // finished, so no more bytes are coming.
    if (const std::string left = text.flush(); !left.empty() && on_token) {
        on_token(left);
    }
    stats.output_ms = ms_since(output_start);
    return why;
}

ChatResult LoadedModel::chat_with_pictures(const ChatRequest& request, const ChatSink& sink) {
    ChatResult result;
    // The pictures' bytes, in the order the conversation has them, and the
    // message each came with.
    std::vector<std::string> blobs;
    std::vector<std::size_t> owners;
    for (std::size_t m = 0; m < request.messages.size(); ++m) {
        for (const ChatImage& image : request.messages[m].images) {
            std::string bytes;
            if (format::from_base64(image.data, bytes) && !bytes.empty()) {
                blobs.push_back(std::move(bytes));
                owners.push_back(m);
            }
        }
    }
    // The conversation with a marker where each picture from `first` on
    // goes, ahead of the words it came with -- the order every vision model
    // reads best -- and the ones before it named and left out.
#if defined(CRUCIBLE_HAS_MTMD)
    const std::string marker = mtmd_default_marker();
#else
    const std::string marker;
#endif
    const auto render = [&](std::size_t first) {
        std::vector<ChatMessage> marked = request.messages;
        std::vector<std::string> markers(marked.size());
        for (std::size_t i = 0; i < owners.size(); ++i) {
            markers[owners[i]] += i >= first ? marker + "\n" : std::string("[a picture from earlier, left out]\n");
        }
        for (std::size_t m = 0; m < marked.size(); ++m) {
            marked[m].content = markers[m] + marked[m].content;
            marked[m].images.clear();
        }
        return format_chat(marked, /*add_assistant_prefix=*/true);
    };
    const detail::Aborting aborting(ctx_, sink.cancel);
    result.error = read_pictures(blobs, owners, render, request.params, sink.cancel, result.stats);
    if (!result.error.empty() || result.stats.canceled) {
        return result;
    }
    result.error = sample(request.params, sink.on_text, sink.cancel, {}, turn_end(), result.stats);
    // What the context now holds starts with pictures, which no later prompt
    // of text can share: the next turn starts over too.
    forget();
    return result;
}

std::string LoadedModel::read_pictures(const std::vector<std::string>& blobs, const std::vector<std::size_t>& owners,
                                       const std::function<std::string(std::size_t first)>& render,
                                       const ModelParams& params, const CancelCallback& cancel,
                                       GenerationStats& stats) {
#if defined(CRUCIBLE_HAS_MTMD)
    std::vector<mtmd::bitmap_ptr> bitmaps;
    const mtmd_helper_init_opt options = mtmd_helper_init_opt_default();
    for (const std::string& blob : blobs) {
        mtmd_helper_bitmap_wrapper made = mtmd_helper_bitmap_init_from_buf(
            vision_, reinterpret_cast<const unsigned char*>(blob.data()), blob.size(), false, options);
        if (made.video_ctx != nullptr) {
            // A video sent as a picture. mtmd would read it frame by frame
            // through an ffmpeg of its own, kept running by a reader that is
            // the caller's to free -- and it was never freed.
            if (made.bitmap != nullptr) {
                mtmd_bitmap_free(made.bitmap);
                made.bitmap = nullptr;
            }
            mtmd_helper_video_free(made.video_ctx);
        }
        if (made.bitmap == nullptr) {
            return "a picture could not be read: it is not a PNG, a JPEG or a GIF";
        }
        bitmaps.emplace_back(made.bitmap);
    }

    const std::string marker = mtmd_default_marker();
    const auto tokenize_from = [&](std::size_t first, mtmd_input_chunks* into) {
        const std::string prompt = render(first);
        const mtmd_input_text text{prompt.c_str(), prompt.size(), /*add_special=*/true, /*parse_special=*/true};
        std::vector<const mtmd_bitmap*> given;
        for (std::size_t i = first; i < bitmaps.size(); ++i) {
            given.push_back(bitmaps[i].get());
        }
        return mtmd_tokenize(vision_, into, &text, given.data(), given.size()) == 0;
    };
    mtmd::input_chunks_ptr chunks(mtmd_input_chunks_init());
    if (!tokenize_from(0, chunks.get())) {
        return "the pictures could not be read into the prompt";
    }

    // Room for the reply as a text prompt leaves it (see generate). Each
    // picture is hundreds of tokens, sometimes thousands; every turn sends
    // all of the conversation's pictures again, and trimming the history to
    // fit counts none of them. A few pictures in, the prompt outgrew the
    // context and every turn after failed. So the oldest pictures are left
    // out until it fits: never those of the newest message that has any.
    const int         context = static_cast<int>(llama_n_ctx(ctx_));
    const std::size_t budget  = static_cast<std::size_t>(context - std::min(256, context / 4));
    if (mtmd_helper_get_n_tokens(chunks.get()) > budget && !owners.empty()) {
        const std::size_t newest =
            static_cast<std::size_t>(std::find(owners.begin(), owners.end(), owners.back()) - owners.begin());
        std::size_t first = 0;
        std::size_t total = mtmd_helper_get_n_tokens(chunks.get());
        while (first < newest && total > budget) {
            // What leaving it out saves: the picture's tokens, measured alone.
            mtmd::input_chunks_ptr alone(mtmd_input_chunks_init());
            const mtmd_input_text one{marker.c_str(), marker.size(), /*add_special=*/false, /*parse_special=*/true};
            const mtmd_bitmap*    picture = bitmaps[first].get();
            if (mtmd_tokenize(vision_, alone.get(), &one, &picture, 1) == 0) {
                total -= std::min(total, mtmd_helper_get_n_tokens(alone.get()));
            }
            ++first;
        }
        if (first > 0) {
            chunks.reset(mtmd_input_chunks_init());
            if (!tokenize_from(first, chunks.get())) {
                return "the pictures could not be read into the prompt";
            }
        }
    }
    if (mtmd_helper_get_n_tokens(chunks.get()) >= static_cast<std::size_t>(context)) {
        return "the pictures do not fit in this model's context of " + std::to_string(context) + " tokens";
    }

    // Some models read a picture with attention both ways, Gemma 3 and 4
    // among them. llama.cpp decodes such a picture with the causal mask off
    // and asserts that no batch read that way is larger than its micro-batch,
    // ending the program when one is (llama-context.cpp, decode). Nor can a
    // picture be read in parts: mtmd decodes it a batch at a time, and a part
    // read before the rest never sees it. So those pictures go in batches of
    // the micro-batch, llama.cpp's 512 unless Batch is lower, and each has to
    // fit in one. ModelHost holds a projector that takes pictures of any size
    // to that. One of a fixed size larger than it, Gemma 3's 256 tokens at a
    // Batch below that, is refused rather than misread.
    int       batch_size = std::max(1, std::min(params.n_batch, static_cast<int>(llama_n_batch(ctx_))));
    const int micro      = std::max(1, static_cast<int>(llama_n_ubatch(ctx_)));
    for (std::size_t i = 0; i < mtmd_input_chunks_size(chunks.get()); ++i) {
        const mtmd_input_chunk* chunk = mtmd_input_chunks_get(chunks.get(), i);
        if (mtmd_input_chunk_get_type(chunk) == MTMD_INPUT_CHUNK_TYPE_TEXT
            || !mtmd_decode_use_non_causal(vision_, chunk)) {
            continue;
        }
        const std::size_t tokens = mtmd_input_chunk_get_n_tokens(chunk);
        if (tokens > static_cast<std::size_t>(micro)) {
            std::string why = "this model reads a picture whole, and this one is " + std::to_string(tokens)
                            + " tokens where it reads " + std::to_string(micro) + " at once";
            if (tokens <= llama_context_default_params().n_ubatch) {
                why += ". Raise \"Batch\" to " + std::to_string(tokens) + " or more";
            }
            return why;
        }
        batch_size = micro;
    }

    // Started over: what the context held was text, and is no prefix of this.
    llama_memory_clear(llama_get_memory(ctx_), true);
    forget();

    const auto prompt_start = Clock::now();
    stats.prompt_tokens = static_cast<int>(mtmd_helper_get_n_tokens(chunks.get()));
    llama_pos past = 0;
    const std::int32_t read = on_card(ctx_, [&] {
        return mtmd_helper_eval_chunks(vision_, ctx_, chunks.get(), 0, 0, batch_size, /*logits_last=*/true, &past);
    });
    if (read != 0) {
        const std::string why = failed();
        stats.canceled        = why.empty() && cancel && cancel();
        return !why.empty() ? why : stats.canceled ? std::string() : std::string("the model could not read the pictures");
    }
    stats.prompt_ms = ms_since(prompt_start);
    return {};
#else
    (void)blobs;
    (void)owners;
    (void)render;
    (void)params;
    (void)cancel;
    (void)stats;
    return "this build of Crucible cannot read pictures with a local model";
#endif
}

}  // namespace crucible
