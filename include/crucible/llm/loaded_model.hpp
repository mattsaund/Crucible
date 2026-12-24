// SPDX-License-Identifier: MIT
//
// One model file, loaded and ready to generate from.
//
// Freeing a LoadedModel releases the weights, which is precisely what an expert
// swap does -- so the lifetime of this object *is* the JIT loading strategy.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "crucible/config/config.hpp"
#include "crucible/llm/chat_model.hpp"
#include "crucible/llm/open_chat.hpp"
#include "crucible/llm/response_filter.hpp"
#include "crucible/llm/turn_end.hpp"

// llama.cpp's token type, spelled out so this header does not drag llama.h in.
using llama_token = std::int32_t;

struct llama_model;
struct llama_context;
struct mtmd_context;
struct common_chat_templates;

namespace crucible {

namespace detail {

/// How much of `wanted` a context holding `cached` does not have to read again.
///
/// The common prefix, with one exception: never all of it. llama_decode has to
/// be given something, and the logits it leaves behind are what the first token
/// is sampled from -- so reusing an entire prompt would leave the model with
/// nothing to say. Resending the same prompt twice is not a strange thing to do
/// (it is what pressing enter on an unchanged line does), so the rule is
/// enforced here rather than left to the caller to remember.
std::size_t reusable_prefix(const std::vector<llama_token>& cached,
                            const std::vector<llama_token>& wanted);

/// Whether a cache whose oldest position is `oldest` still holds what a token
/// read at `position` looks back at, through a sliding window of `window`
/// tokens. Always with no window; never with nothing held (-1).
///
/// A window cache keeps only the last window of a long sequence, so rewinding
/// one into the middle and reading on from there is only right while the
/// window before that point is still in it. Asked one position further back
/// than the window reaches.
///
/// A `chunked` window is Llama 4's: a token looks back to where its own chunk
/// of `window` tokens began, and never further. Asked as the other kind is, a
/// conversation of 12,000 tokens whose last 700 had changed was read again
/// from the start, with everything it needed still there.
bool holds_window(std::int32_t oldest, std::size_t position, std::int32_t window, bool chunked = false);

/// Whether `model`'s window is a chunked one. llama.cpp says how wide a
/// window is and not which kind, so this goes by the one architecture that
/// has it.
bool chunked_window(const llama_model* model);

/// Whether a chat template is OpenAI's Harmony, gpt-oss's: the test llama.cpp
/// recognizes it by.
bool is_harmony(std::string_view chat_template);

/// Whether llama.cpp's own list of chat formats, a few dozen it writes with no
/// Jinja, has the one a chat template writes. Gemma 4's is not on it, nor are
/// Muse's, Inkling's, MiniMax's and many other new ones.
bool listed_format(const char* chat_template);

/// A conversation in the Harmony format, as gpt-oss's own template writes one
/// for a reply: an earlier answer on the final channel, ended with <|end|>.
/// See LoadedModel::format_chat.
std::string harmony_chat(const std::vector<ChatMessage>& messages, bool add_assistant_prefix);

/// `messages` with the line gpt-oss reads its effort from at the end of the
/// system message, for a prompt the model's own template does not write.
std::vector<ChatMessage> with_effort(std::vector<ChatMessage> messages, const std::string& level);

/// `cancel` asked inside a decode of `ctx` as well as between them, for as
/// long as this lives. See loaded_model.cpp.
class Aborting {
public:
    Aborting(llama_context* ctx, const CancelCallback& cancel);
    ~Aborting();
    Aborting(const Aborting&)            = delete;
    Aborting& operator=(const Aborting&) = delete;

private:
    llama_context* ctx_;
};

}  // namespace detail

/// What LoadedModel::score_labels reports for a label it could not evaluate --
/// a decode that failed, or a canceled call. Far below any real
/// log-probability, so it never wins a comparison by accident.
inline constexpr float kUnscored = -1e30F;

class LoadedModel : public ChatModel {
public:
    ~LoadedModel() override;
    LoadedModel(const LoadedModel&)            = delete;
    LoadedModel& operator=(const LoadedModel&) = delete;

    // --- ChatModel --------------------------------------------------------

    /// Render the conversation through the model's own template and generate
    /// from it. The whole of what answering means for a model that is here.
    ///
    /// An effort, or thinking switched off, is asked for through open_chat,
    /// since only the template itself can be told either and only its parser
    /// knows how the reply it asks for is laid out. So is anything of a model
    /// that goes by_its_template. The thinking then comes on `on_reasoning`,
    /// already apart from the answer.
    ChatResult chat(const ChatRequest& request, const ChatSink& sink) override;

    /// Measured through this model's tokenizer and its chat template, which is
    /// the only figure that means anything: the template adds role markers and
    /// turn separators, and on a long conversation those are hundreds of
    /// tokens.
    int prompt_tokens(const std::vector<ChatMessage>& messages) const override;

    bool reasons_inline() const override { return true; }

    /// A template that takes `reasoning_effort` as a variable (gpt-oss, Qwen
    /// 3.8, Inkling 2 Mini). See Config::reasoning_effort.
    bool takes_effort() const override;

    /// What this model's chat template takes, found by rendering it the
    /// first time it is asked (reasoning::from_template) and kept.
    reasoning::Profile reasoning() const override;

    /// When a projector was found beside the model and it reads pictures --
    /// a vision model, Qwen2.5-VL or Gemma 3 with its mmproj file. See
    /// chat_with_pictures.
    bool sees_images() const override;

    /// The projector this model reads pictures through, or empty.
    const std::string& projector() const { return projector_; }

    // --- and what only a local model can do --------------------------------

    /// Why a card gave up in the middle of what this model was doing, or
    /// nothing. Such a model answers nothing more, with this as the reason,
    /// and ModelHost reads its file again for the next one who asks. See
    /// on_card in llm/decode.hpp.
    std::string failed() const;

    /// `messages` in the model's own chat format, or ChatML for GGUFs that
    /// ship without a template. Written by llama.cpp's list of formats where
    /// that has this one (detail::listed_format), and by the template itself
    /// where it does not, with a reply opened so that the next word is the
    /// answer's and not the start of a thought.
    std::string format_chat(const std::vector<ChatMessage>& messages,
                            bool add_assistant_prefix) const;

    /// Whether everything asked of this model is asked through its own chat
    /// template and read back by the template's own reader, as a chat with
    /// tools is and the API server's. Any model could be. Most are asked for
    /// a reply that is only words the way llama.cpp's list of formats writes
    /// it, and a ResponseFilter tells their thinking from their answer, as
    /// they always were. These are the ones that way does not serve: a format
    /// that is not on the list, which was asked as "user: Hello", and
    /// thinking between markers no filter knows, which was shown as part of
    /// the answer.
    bool by_its_template() const;

    /// Generate from `prompt`, streaming complete UTF-8 chunks to `on_token`.
    /// The prompt is text and no turn of anybody's, so what ends the reply is
    /// what the vocabulary says does and nothing else: a turn is asked for
    /// with chat(), which also stops where the model's template ends one.
    ///
    /// `grammar` (GBNF) is optional; when given, the sampler cannot leave it.
    /// That is what makes the delegator incapable of naming a subject that does
    /// not exist -- an invalid route is unrepresentable, not merely unlikely.
    GenerationStats generate(const std::string& prompt,
                             const ModelParams& params,
                             const TokenCallback& on_token,
                             const CancelCallback& cancel,
                             const std::string& grammar = {},
                             const ProgressCallback& on_reading = {});

    /// How likely the model finds each of `labels` as the continuation of
    /// `prompt`, as a natural log-probability.
    ///
    /// This is classification rather than generation, and the difference
    /// matters. Generating under a grammar picks whichever allowed token scores
    /// highest at each step and never compares the choices as wholes -- so a
    /// label the model was only marginally keenest on wins outright, and there
    /// is no number afterwards to say how close it was. Scoring evaluates the
    /// prompt once and then measures every label against that same state, which
    /// costs one forward pass for the prompt and one for the labels' later
    /// tokens together, and returns something a confidence threshold can
    /// actually be applied to.
    ///
    /// The score is the sum over the label's tokens, which is the probability
    /// of the sequence. A label that tokenizes longer is very slightly
    /// penalised; with labels of two or three tokens the effect is far smaller
    /// than the differences being measured.
    ///
    /// `prefix` is the part of `prompt` that recurs from call to call -- a
    /// delegator's instructions and worked examples, the same for every
    /// question. Its cache is kept, and the next prompt starting with it reads
    /// only what follows: one question rather than the whole roster again.
    std::vector<float> score_labels(const std::string& prompt,
                                    const std::vector<std::string>& labels,
                                    const CancelCallback& cancel,
                                    const std::string& prefix = {});

    /// Whether any such prefix is kept: just loaded, what a delegator let go
    /// before it had read (see ModelHost::release_router).
    bool has_read() const { return !kept_.empty(); }

    /// Answer a conversation in OpenAI's shape, for the API server: rendered
    /// through the model's own chat template, tools and all, and its answer
    /// read back as it comes into reasoning, content and tool calls, which
    /// go to `sink` as llama-server streams them. A schema, or a tool call
    /// the request requires, holds the answer to a grammar from the first
    /// token; tools the model may call or not, from where a call starts.
    /// See open_chat.hpp.
    OpenChatResult open_chat(const OpenChat& request, const OpenChatSink& sink) override;

    /// Whether this model's chat template can write tools and the calls made
    /// to them, so that open_chat can offer it tools in its own format.
    bool speaks_tools() override;
    bool tools_for_work_only() override;

    /// Each of `texts` as an embedding: the model's hidden state pooled over
    /// the text the way the model says to -- an embedding model's file names
    /// its pooling -- or averaged for a model that names none, and scaled to
    /// unit length, as OpenAI's are. Read in a context of its own, made the
    /// first time and kept with the model, so the conversation in the one it
    /// answers with is not disturbed.
    Embedded embed(const std::vector<std::string>& texts, const CancelCallback& cancel);

    /// How many tokens `text` becomes for this model.
    ///
    /// The only honest way to ask "will this conversation fit". A character
    /// count is out by a factor of three or four depending on the tokenizer and
    /// the language, and the answer decides whether the oldest exchange gets
    /// thrown away -- which is not a thing to get wrong by a factor of three.
    int count_tokens(const std::string& text) const;

    /// The context this model was loaded with, in tokens.
    int context_size() const override;

    const std::string& path() const { return path_; }
    std::uint64_t      params() const;       ///< parameter count, for the UI
    std::uint64_t      bytes() const;        ///< in-memory size

    /// What it holds on each card, by ggml device index. See on_cards_.
    const std::vector<std::uint64_t>& on_cards() const { return on_cards_; }

    /// The same weights in a context of their own, for the API server: see
    /// ModelHost::router_for_serving. Null when none has been made.
    LoadedModel* serving() const { return serving_.get(); }

private:
    friend class ModelHost;
    friend class BatchChat;   // decodes many sequences of this context at once
    LoadedModel(llama_model* model, llama_context* ctx, std::string path);

    /// A turn with pictures in it, for a model with a projector: the
    /// conversation rendered with a marker where each picture goes, the
    /// pictures decoded and read through the projector into the context, and
    /// the answer sampled from there. The context starts over for it --
    /// what it held was text, and a picture's tokens are not text tokens to
    /// compare against.
    ChatResult chat_with_pictures(const ChatRequest& request, const ChatSink& sink);

    /// `request`, which says something only the model's own template can be
    /// told, answered through it. None when the template will not write this
    /// conversation, or writes it longer than the context: nothing has been
    /// said then, and the chat's own way of asking is left.
    std::optional<ChatResult> chat_as_told(const ChatRequest& request, const ChatSink& sink);

    /// That way: the conversation as format_chat writes it, with nothing said
    /// of an effort, and the reply handed on as it comes for a ResponseFilter
    /// to sort.
    ChatResult chat_as_listed(const ChatRequest& request, const ChatSink& sink);

    /// A question as BatchChat puts it, which reads many replies at once and
    /// so none of them through open_chat.
    struct Question {
        std::string prompt;

        /// The start tag of a thinking block the prompt leaves the reply
        /// inside of, and empty when there is none.
        std::string opened;

        /// Of a model that goes by_its_template: its reader, given the whole
        /// of the reply, and the special tokens that reader goes by, written
        /// out in the reply where any other model's are left out. The rest
        /// have none, and what they write is for whoever asked to sort.
        std::function<ResponseFilter::Piece(const std::string& reply)> read;
        std::vector<llama_token>                                       shown;
    };
    Question question(const std::vector<ChatMessage>& messages, const std::string& effort);

    /// `messages` as this model's own template writes them with no thinking
    /// asked for, a reply opened at the end or not. Empty when it cannot.
    std::string in_its_template(const std::vector<ChatMessage>& messages, bool opening) const;

    /// chat_with_pictures' first half, which open_chat shares: the pictures'
    /// bytes, `blobs`, decoded and read through the projector into a context
    /// started over, after the prompt `render(first)` gives -- a marker where
    /// each picture from `first` on goes, a word about each one before it.
    /// The oldest are left out until the prompt fits, never those of the
    /// newest message that has any; `owners` says which message each came
    /// with. Empty, or why they could not be read; `stats.canceled` when
    /// `cancel` stopped it.
    std::string read_pictures(const std::vector<std::string>& blobs, const std::vector<std::size_t>& owners,
                              const std::function<std::string(std::size_t first)>& render,
                              const ModelParams& params, const CancelCallback& cancel, GenerationStats& stats);

    /// What ends this model's turns besides the tokens its vocabulary ends a
    /// reply at, found the first time a turn is asked for and kept. See
    /// turn_end.hpp.
    const TurnEnd& turn_end() const;

    /// The answer, sampled from whatever the context holds now, up to `end`:
    /// the second half of generate(), shared with the chats. Why a card gave
    /// up in the middle of it, or nothing.
    std::string sample(const ModelParams& params, const TokenCallback& on_token, const CancelCallback& cancel,
                       const std::string& grammar, const TurnEnd& end, GenerationStats& stats);

    /// generate()'s first half: `prompt` read into the cache from where the
    /// cache already holds it. False when there is nothing to sample from --
    /// an empty prompt, a decode that failed, or `cancel` -- with `stats`
    /// saying which. `on_reading` hears how far along it is after each batch,
    /// when there is more than one to read.
    bool read_prompt(const std::string& prompt, const ModelParams& params, const CancelCallback& cancel,
                     GenerationStats& stats, const ProgressCallback& on_reading = {});

    /// The same for a prompt tokenized already, by prompt_tokens. open_chat
    /// measures a prompt against the context before it reads it, and a long
    /// conversation tokenized twice a round was a cost of its own.
    bool read_tokens(std::vector<llama_token> tokens, const ModelParams& params, const CancelCallback& cancel,
                     GenerationStats& stats, const ProgressCallback& on_reading = {});

    /// `prompt` as read_prompt reads it: its special tokens, a BOS among them.
    std::vector<llama_token> prompt_tokens(const std::string& prompt) const;

    /// What open_chat holds an answer to, and how its pieces are handed on:
    /// the parts of a chat template's plan that are about sampling.
    struct Shaping {
        /// GBNF, or empty for none. A lazy grammar holds the answer only from
        /// a trigger on -- a pattern the answer so far matches, or a token --
        /// for a model that may call a tool or may answer in words.
        std::string              grammar;
        bool                     lazy = false;
        std::vector<std::string> patterns;
        std::vector<llama_token> triggers;

        /// What the prompt already wrote of what the grammar describes, the
        /// template's opening of the reply: read by the grammar before the
        /// first token is sampled.
        std::vector<llama_token> prefill;

        /// Where a thinking block opens and closes. A lazy grammar is set
        /// aside inside one: a model weighing a call in its reasoning has not
        /// made one. `thinking` when the prompt leaves the model inside one.
        std::string              think_open;
        std::vector<std::string> think_close;
        bool                     thinking = false;

        /// Special tokens written out as their text, the markers the parser
        /// reads, where every other special token is written as nothing.
        std::vector<llama_token> shown;

        /// Tokens the answer ends at besides the vocabulary's own. See
        /// turn_end.hpp; what ends it as text is on_piece's to see.
        std::vector<llama_token> stops;

        /// Each token's text as it comes, which may end partway through a
        /// character. False ends the answer there.
        std::function<bool(std::string_view piece, llama_token token)> on_piece;
    };

    /// sample(), for open_chat: held to the grammar as `shaping` says, each
    /// piece handed on with its token. The grammar is kept outside the chain,
    /// so that a lazy one can be set aside in a thinking block, and asked of
    /// the chain's pick; when it does not allow it, it goes first, before any
    /// truncation, as build_sampler_chain puts it, and the chain picks again.
    /// Empty, or why the answer ended early: the grammar left the model
    /// nothing to say.
    std::string sample_shaped(const ModelParams& params, const Shaping& shaping, const CancelCallback& cancel,
                              GenerationStats& stats);

    /// The model's chat templates, Jinja, parsed once and kept: see
    /// open_chat. Null, with why, when the model's will not parse.
    const common_chat_templates* chat_templates(std::string& error) const;

    /// Reuse whatever of `tokens` the context already holds, and return how
    /// many tokens that turned out to be. Leaves the cache holding exactly that
    /// prefix, so the caller decodes from there.
    std::size_t reuse_prefix(const std::vector<llama_token>& tokens);

    /// Whether the cache still holds what a token read again at `position`
    /// looks back at. Always, unless the model has sliding-window layers: a
    /// window cache keeps only the last window of a long sequence, and the
    /// positions before it are gone.
    bool holds_window_before(std::size_t position) const;

    /// Whether the next token read goes at `position`, with what it looks
    /// back at there: the newest position the cache holds is the one before
    /// it, which llama_batch_get_one numbers the next token from, and the
    /// window before it is held. What going on from the end of cached_ takes.
    bool reads_on_from(std::size_t position) const;

    /// Whether a cut cannot rewind this model's cache to anywhere: a window
    /// cache, or a recurrent model's state.
    bool needs_checkpoints() const;

    /// Take a checkpoint where the cache stands now, when it needs them.
    void keep_checkpoint();

    /// Put the cache back as it was at the newest checkpoint no further than
    /// `position`, letting go of those that are. How much of cached_ it holds
    /// then, or 0 with nothing done when there is none to go back to.
    std::size_t back_to_checkpoint(std::size_t position);

    /// Read `tokens` from `from` to `to` into the cache, a batch at a time.
    /// False when a decode failed or `cancel` said stop.
    bool read(const std::vector<llama_token>& tokens, std::size_t from, std::size_t to,
              const CancelCallback& cancel);

    /// Put the first `count` of `tokens` in the cache: from a kept prompt
    /// when one matches, read and kept for next time when none does. False
    /// when the reading failed or was stopped.
    bool recall(const std::vector<llama_token>& tokens, std::size_t count, const CancelCallback& cancel);

    /// Add to `scores` what every label's tokens after its first score, read
    /// after the `n_prompt` tokens of prompt the cache holds. False when a
    /// label could not be read, or `cancel` said stop.
    bool score_rest(const std::vector<std::vector<llama_token>>& labels, std::size_t n_prompt,
                    std::vector<float>& scores, const CancelCallback& cancel);

    /// The cache's bookkeeping is no longer the truth: cached_ and
    /// checkpoints_ go, and the next prompt starts from cold.
    void forget();

    /// After a decode that did not finish, Stop or a round cut short among the
    /// reasons: the cache still holds what cached_ says it does, everything
    /// read before it, and the next round reads on from there rather than from
    /// the start. A long conversation was read again whole after every cut.
    /// Where the cache cannot be cut back to that, it goes back to the last
    /// checkpoint, or starts over.
    void keep_what_was_read();

    llama_model*   model_ = nullptr;
    llama_context* ctx_   = nullptr;
    std::string    path_;

    /// Loaded with the window cache. See ModelParams::window_cache.
    bool window_cache_ = false;

    /// Some of its layers are on the processor, so reading a prompt is the
    /// processor's work: a conversation read again after a reload takes it
    /// as long as a load over a slow link. See ModelHost::routes_off_cards.
    bool part_on_processor_ = false;

    /// What it holds on each card, by ggml device index, as llama.cpp said
    /// when it was loaded: weights, cache and compute buffers. What the
    /// cards would have back were it let go. See ModelHost::could_hold.
    std::vector<std::uint64_t> on_cards_;

    /// A prompt prefix scoring has read, kept so the next prompt starting
    /// with it does not read it again. See score_labels.
    struct KeptPrompt {
        std::vector<llama_token>  tokens;
        std::vector<std::uint8_t> state;     ///< the cache holding exactly `tokens`
        std::uint64_t             used = 0;  ///< when it was last asked for
    };

    /// Six at most, the least recently used going first: the delegator
    /// shows its roster in three orders, and each is a prefix of its own,
    /// and routes the next step of a prompt on the seats' descriptions alone
    /// in three more (the orchestrator's routing.py). Six taking turns in
    /// fewer places would each be gone by the time it came round again.
    /// Each is no larger than the cache it came from.
    std::vector<KeptPrompt> kept_;
    std::uint64_t           kept_clock_ = 0;

    /// The projector, when the model has one: what turns a picture into
    /// tokens the model reads. Null for a model that reads text only.
    mtmd_context*  vision_ = nullptr;
    std::string    projector_;

    /// The chat templates open_chat renders with, parsed the first time it
    /// is asked: the template's Jinja and the parser worked out from it. A
    /// shared_ptr for the deleter it carries, which only open_chat.cpp,
    /// where the type is whole, can name.
    mutable std::shared_ptr<common_chat_templates> templates_;
    mutable std::string                            templates_error_;
    mutable bool                                   templates_tried_ = false;

    /// The same read from the template's text alone, which only writes: what
    /// in_its_template goes by. A model's own hand every special token of its
    /// vocabulary round with each conversation they write, a third of a
    /// second of it for a vocabulary with 150,000 of them.
    mutable std::shared_ptr<common_chat_templates> writer_;
    mutable bool                                   writer_tried_ = false;

    /// What by_its_template() found, once it has been asked. Under use_.
    mutable std::optional<bool> by_its_template_;

    /// What reasoning() found, once it has been asked. Under use_.
    mutable std::optional<reasoning::Profile> reasoning_;

    /// What turn_end() found, once it has been asked. Under use_.
    mutable std::optional<TurnEnd> turn_end_;

    /// The context embed() reads in, made the first time it is asked, and
    /// how many tokens it reads at once.
    llama_context* embedder_     = nullptr;
    int            embedder_ctx_ = 0;

    /// A second context on these weights, for the API server's
    /// conversations, and the context it was asked to have. Freed before
    /// the weights it shares. See ModelHost::router_for_serving.
    std::unique_ptr<LoadedModel> serving_;
    int                          serving_asked_ = 0;

    /// False for a serving_ context, whose weights are its holder's.
    bool owns_model_ = true;

    /// One caller at a time. A context is one conversation's worth of state
    /// on the card, and the API server and the chat may both be answered by
    /// this model: the second waits for the first's round rather than the
    /// two decoding into one cache. Recursive because chat() measures the
    /// prompt through prompt_tokens(), and that renders it through
    /// format_chat(), each of which also stands alone.
    mutable std::recursive_mutex use_;

    /// The tokens currently in the context's KV cache, in order.
    ///
    /// A conversation re-sends its whole history every turn, and all but the
    /// last exchange of it is identical to what the cache already holds. On a
    /// 32 GB expert, re-reading four thousand tokens of that costs about five
    /// seconds before the first new token appears -- every turn, growing with
    /// the conversation. Keeping the token ids is what makes it possible to
    /// find the common prefix and skip it.
    ///
    /// Only ever the truth: every path that leaves the cache in an unknown
    /// state clears this, and the next turn starts from cold rather than from a
    /// guess about what survived.
    std::vector<llama_token> cached_;

    /// The part of the cache a cut cannot rewind -- a recurrent state, a
    /// sliding window -- as it stood after the first `tokens` of cached_: the
    /// end of a prompt, which is where a conversation's next turn usually
    /// parts from the last one. A reasoning model's history drops the
    /// thinking it did there, and a window cache has long since let go of
    /// those positions by the time the reply is done.
    struct Checkpoint {
        std::size_t               tokens = 0;
        std::vector<std::uint8_t> state;
    };

    /// The places the cache can be put back to, each further on than the one
    /// before. None when there is nothing a cut cannot put back.
    ///
    /// More than the last prompt's: with only that one, a question asked in
    /// passing (ChatRequest::passing) left the next prompt nowhere to go back
    /// to, and it was read again from its start, every time a next step was
    /// chosen. The first of them is where one conversation parted from
    /// another, the end of what every chat with this expert opens with, and
    /// is let go last. See keep_checkpoint.
    std::vector<Checkpoint> checkpoints_;

    /// The prompt about to be read ends in a question asked in passing.
    bool passing_ = false;

    /// What the memory holds past the last checkpoint is not to be trusted: a
    /// decode that did not finish may have half changed a recurrent state, or
    /// written over a window. cached_ ends at the checkpoint, and the next
    /// prompt is read on from it once it is put back. See keep_what_was_read.
    bool rewind_ = false;
};

}  // namespace crucible
